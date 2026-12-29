# forge-lsm Architecture

`forge-lsm` is an embedded, transactional, Log-Structured Merge-Tree (LSM-Tree) key-value storage engine written in modern C++20 with zero external dependencies beyond the C++20 standard library, POSIX I/O, and pthreads.

This document describes the complete internal architecture, on-disk binary formats, concurrency model, read/write/compaction pipelines, recovery protocol, and module-level class design.

---

## 1. High-Level System Architecture

`forge-lsm` organizes data across an append-only Write-Ahead Log (WAL), an in-memory sorted `MemTable` (plus an optional read-only immutable `MemTable` during flushes), and seven leveled tiers of immutable Sorted String Tables (`L0`–`L6`) managed by a versioned `MANIFEST`.

```mermaid
flowchart TB
    Client["Client Application / forge_cli"]

    subgraph API["Public API (include/forge/)"]
        DB["DB::Open / Put / Delete / Write / Get / NewIterator / GetSnapshot / Flush / CompactRange"]
        WB["WriteBatch"]
        OPT["Options / ReadOptions / WriteOptions"]
    end

    subgraph Engine["Engine Core (src/engine/)"]
        DBI["DBImpl"]
        VS["VersionSet + Version (L0..L6)"]
        SL["SnapshotList (MVCC Watermark)"]
        BG["Background Compaction Thread"]
        DI["DBIterator (MVCC + Tombstone Filter)"]
    end

    subgraph Memory["In-Memory Structures"]
        MEM["Active MemTable (SkipList + Arena)"]
        IMM["Immutable MemTable (Read-Only)"]
        TC["TableCache (max_open_files)"]
        BC["Sharded LRU Block Cache (16 shards, 8 MiB default)"]
    end

    subgraph Disk["On-Disk Persistence (POSIX env)"]
        WAL["Write-Ahead Log (.log, 32 KiB blocks)"]
        MAN["MANIFEST-* + CURRENT"]
        L0["L0 SSTables (.ldb, overlapping ranges)"]
        L1["L1 SSTables (10 MiB target, disjoint)"]
        L2["L2..L6 SSTables (10x multiplier, disjoint)"]
    end

    Client --> DB
    Client --> WB
    Client --> OPT
    DB --> DBI
    DBI --> SL
    DBI --> VS
    DBI --> BG
    DBI --> DI
    DBI --> MEM
    DBI --> IMM
    DBI --> WAL
    VS --> MAN
    VS --> TC
    TC --> BC
    MEM -->|"Flush via BuildTable()"| L0
    IMM -->|"BuildTable()"| L0
    BG -->|"Compaction Merge"| L1
    BG -->|"Compaction Merge"| L2
    L0 --> L1 --> L2
    TC --> L0
    TC --> L1
    TC --> L2
```

### Layer Breakdown

| Layer | Directory | Primary Responsibilities |
|---|---|---|
| Public API | `include/forge/` | Zero-internal-leakage interfaces (`DB`, `Status`, `Options`, `Iterator`, `Snapshot`, `WriteBatch`, `Cache`, `FilterPolicy`) |
| Utilities | `src/util/` | Varint/fixed encoding, CRC32C with masking, Bloom filter, 16-shard LRU cache, bump-pointer `Arena`, `InternalKey`, `WriteBatch`, filename helpers, POSIX `env` |
| WAL | `src/wal/` | 32 KiB block-framed log writer/reader with record fragmentation (`FULL`/`FIRST`/`MIDDLE`/`LAST`) and CRC32C corruption detection |
| MemTable | `src/memtable/` | Lock-free single-writer/multiple-reader `SkipList` (`kMaxHeight = 12`, `kBranching = 4`) and reference-counted `MemTable` |
| SSTable | `src/sstable/` | Prefix-compressed data blocks, restart points, 2 KiB-granularity Bloom filter block, shortest-separator index block, 48-byte footer, two-level & merging iterators, `TableCache` |
| Engine | `src/engine/` | `SnapshotList`, `VersionEdit`, `Version`, `VersionSet`, `Compaction`, `BuildTable`, `DBIterator`, `DBImpl`, `DestroyDB` |
| CLI & Examples | `src/cli/`, `examples/` | Interactive REPL/one-shot `forge_cli` with `bench`, plus 4 standalone C++ examples |
| Tests | `tests/` | Zero-dependency test harness covering unit, corruption, compaction, concurrency, and 5,000-op differential fuzzing |

---

## 2. Class & Ownership Relationships

```mermaid
classDiagram
    class DB {
        <<interface>>
        +Open(options, dbname, dbptr) Status
        +Put(options, key, value) Status
        +Delete(options, key) Status
        +Write(options, batch) Status
        +Get(options, key, value) Status
        +NewIterator(options) Iterator*
        +GetSnapshot() Snapshot*
        +ReleaseSnapshot(snapshot) void
        +CompactRange(begin, end) void
        +Flush() Status
        +GetProperty(property, value) bool
    }

    class DBImpl {
        -mutex_ : std::mutex
        -bg_cv_ : std::condition_variable
        -mem_ : MemTable*
        -imm_ : MemTable*
        -log_ : wal::Writer*
        -versions_ : VersionSet
        -table_cache_ : TableCache
        -snapshots_ : SnapshotList
        -bg_thread_ : std::thread
        -BackgroundCompaction() void
        -DoCompactionWork(compact) Status
        -CleanupCompaction(compact) void
        -MakeRoomForWrite(force) Status
    }

    class VersionSet {
        -current_ : Version*
        -descriptor_log_ : wal::Writer*
        -compact_pointer_[7] : std::string
        +LogAndApply(edit, mu) Status
        +Recover(save_manifest) Status
        +PickCompaction() Compaction*
        +CompactRange(level, begin, end) Compaction*
        +MakeInputIterator(c) Iterator*
    }

    class Version {
        -files_[7] : vector~FileMetaData*~
        -refs_ : int
        +Get(options, key, val, stats) Status
        +AddIterators(options, iters) void
        +GetOverlappingInputs(level, begin, end, inputs) void
    }

    class MemTable {
        -arena_ : Arena
        -table_ : SkipList
        -refs_ : atomic~int~
        +Add(seq, type, key, value) void
        +Get(key, value, s) bool
        +NewIterator() Iterator*
    }

    class TableCache {
        -cache_ : shared_ptr~Cache~
        +NewIterator(options, file_num, file_size, tableptr) Iterator*
        +Get(options, file_num, file_size, k, arg, cb) Status
        +Evict(file_num) void
    }

    class Table {
        +Open(options, file, file_size, table) Status
        +InternalGet(options, key, arg, cb) Status
        +NewIterator(options) Iterator*
        +ApproximateOffsetOf(key) uint64_t
    }

    DB <|-- DBImpl
    DBImpl *-- VersionSet
    DBImpl *-- TableCache
    DBImpl o-- MemTable : mem_ / imm_
    VersionSet o-- Version : current_ + live list
    TableCache o-- Table : cached handles
```

---

## 3. Core Data Encodings & On-Disk Binary Formats

### 3.1 InternalKey & MVCC Tagging (`src/util/internal_key.h`)

Every mutation is stored as an immutable `InternalKey` rather than overwriting previous values in place:

```text
+-----------------------+-----------------------------------------------+
|  user_key (N bytes)   |  tag (8 bytes, little-endian uint64_t)        |
+-----------------------+-----------------------------------------------+
                         \______________________  ______________________/
                                                \/
                         [ 56-bit SequenceNumber | 8-bit ValueType ]
                           ValueType: kDeletion = 0, kValue = 1
```

**Sort Order (`InternalKeyComparator`):**
1. `user_key` **ascending** (bytewise lexicographical order).
2. `sequence` **descending** (newest version appears first).
3. `value_type` **descending** (`kValue = 1` before `kDeletion = 0` at identical sequence).

Because newer sequence numbers sort *before* older ones, a point lookup for `(user_key, target_seq)` simply seeks to `LookupKey(user_key, target_seq)` and inspects the very first matching entry.

### 3.2 WriteBatch Wire Format (`src/util/write_batch.cpp`)

`WriteBatch` encodes a group of atomic `Put` and `Delete` operations with a fixed 12-byte header:

```text
+---------------------------+-----------------------+-----------------------------+
| sequence (8B LE uint64_t) | count (4B LE uint32_t)| record[0] ... record[count-1]|
+---------------------------+-----------------------+-----------------------------+

Each record:
  kValue (0x01):    [type: 1B] [varint32(klen)] [key bytes] [varint32(vlen)] [value bytes]
  kDeletion (0x00): [type: 1B] [varint32(klen)] [key bytes]
```

### 3.3 Write-Ahead Log (WAL) Format (`src/wal/log_format.h`)

The WAL (and `MANIFEST-*`, which reuses the exact same `wal::Writer` / `wal::Reader`) partitions the file into fixed **32 KiB (`32,768` byte) blocks**. No record header ever straddles a block boundary; if fewer than `kHeaderSize = 7` bytes remain at the end of a block, the trailer is zero-padded (`kZeroType = 0`).

```text
Block (32,768 bytes):
+-------------------------------------------------------------------------+-------+
| Record 1 | Record 2 | ... | Record K (possibly fragmented)              | 0 pad |
+-------------------------------------------------------------------------+-------+

Physical Record Layout:
+-----------------------+------------------------+------------------+--------------+
| masked CRC32C (4B LE) | length (2B LE uint16)  | type (1B uint8)  | payload (N B)|
+-----------------------+------------------------+------------------+--------------+
```

| `RecordType` | Value | Meaning |
|---|---|---|
| `kZeroType` | `0` | Reserved for preallocated / zero-padded trailer bytes |
| `kFullType` | `1` | Complete logical record fits inside one block |
| `kFirstType` | `2` | First fragment of a multi-block logical record |
| `kMiddleType` | `3` | Intermediate fragment of a multi-block logical record |
| `kLastType` | `4` | Final fragment of a multi-block logical record |

CRC32C is computed over `type || payload` (using precomputed per-type CRCs for speed) and masked with `((crc >> 15) | (crc << 17)) + 0xa282ead8` to prevent self-similar CRC collisions when checksums are embedded inside other checksummed structures.

### 3.4 MemTable & Lock-Free SkipList (`src/memtable/`)

Each `MemTable` entry is allocated monotonically from an `Arena` (never individually freed until the entire `MemTable` refcount hits `0`):

```text
+--------------------------+----------+------------------+--------------------------+-------+
| varint32(ikey_size)      | user_key | tag (8B LE u64)  | varint32(value_size)     | value |
+--------------------------+----------+------------------+--------------------------+-------+
```

`SkipList<Key, Comparator>` parameters:
- `kMaxHeight = 12`
- `kBranching = 4` (probability `1/4` of promoting each level)
- Local deterministic LCG PRNG (`SimpleRng`, no global mutable state)
- Atomic `release` stores on `Insert` and `acquire` loads on traversal allow concurrent readers without holding a mutex.

### 3.5 SSTable Binary Layout (`.ldb`) (`src/sstable/`)

SSTables are immutable sorted files written once by `TableBuilder` and closed with a fixed **48-byte `Footer`** carrying the magic number `0x666f7267656c736dULL` (ASCII `"forgelsm"`).

```text
+--------------------------------------------------+
| Data Block 0   | trailer (1B type + 4B CRC32C)   |  ~4 KiB default (block_size)
| Data Block 1   | trailer (1B type + 4B CRC32C)   |
| ...                                              |
| Data Block N-1 | trailer (1B type + 4B CRC32C)   |
+--------------------------------------------------+
| Filter Block   | trailer (1B type + 4B CRC32C)   |  1 Bloom filter per 2 KiB range
+--------------------------------------------------+
| Metaindex Block| trailer (1B type + 4B CRC32C)   |  "filter.<policy>" -> BlockHandle
+--------------------------------------------------+
| Index Block    | trailer (1B type + 4B CRC32C)   |  shortest separator -> BlockHandle
+--------------------------------------------------+
| Footer (48 bytes fixed)                          |
|   metaindex_handle (up to 20B, zero-padded)      |
|   index_handle     (up to 20B, zero-padded)      |
|   magic (8B LE = 0x666f7267656c736dULL)          |
+--------------------------------------------------+
```

**Data Block Internal Layout (Prefix Compression + Restart Points):**

```text
Entry format:
  [varint32(shared_bytes)] [varint32(unshared_bytes)] [varint32(value_len)]
  [key_delta (unshared_bytes)] [value (value_len bytes)]

Block tail:
  [restart[0] (4B LE)] ... [restart[R-1] (4B LE)] [num_restarts (4B LE)]
```

Every `block_restart_interval` (default `16`) keys, `shared_bytes` is reset to `0`, storing the full key so `Block::Iterator::Seek()` can perform `O(log R)` binary search over the restart array followed by a short linear scan inside one restart group.

**Filter Block Wire Format (`src/sstable/filter_block.h`):**

```text
[filter[0]] [filter[1]] ... [filter[N-1]]
[offset[0] (4B LE)] ... [offset[N-1] (4B LE)]
[array_offset (4B LE)] [base_lg (1B = 11, i.e., 2 KiB base)]
```

Filters are keyed on `ExtractUserKey(internal_key)` — not the full `InternalKey` — so any MVCC `LookupKey` can short-circuit an entire SSTable data block before touching disk.

### 3.6 Sharded LRU Block Cache (`src/util/cache.cpp`)

To minimize mutex contention under concurrent reads, `NewLRUCache(capacity)` splits capacity across **`16` independent shards** (`kNumShardBits = 4`, `kNumShards = 1 << 4`). Each shard maintains its own hash table, mutex, `in_use_` doubly-linked list (pinned by active handles), and `lru_` doubly-linked list (eligible for eviction), selected via the upper 4 bits of the 32-bit key hash.

---

## 4. Write Path

```mermaid
sequenceDiagram
    participant C as Client
    participant D as DBImpl
    participant M as mutex_
    participant W as wal::Writer
    participant MT as MemTable (SkipList)
    participant BG as Background Thread

    C->>D: Put(opts, k, v) / Write(opts, batch)
    D->>M: Acquire mutex_
    D->>D: Enqueue Writer in writers_ deque
    Note over D: Group commit: front writer merges<br/>adjacent compatible batches
    D->>D: MakeRoomForWrite(force)
    alt L0 files >= l0_slowdown_writes_trigger (8)
        D-->>D: Unlock, sleep 1 ms (soft throttle)
    else L0 files >= l0_stop_writes_trigger (12)
        D-->>D: Wait on bg_cv_ until compaction catches up
    else mem_->ApproximateMemoryUsage() > write_buffer_size (4 MiB)
        D->>D: Rotate WAL log file, move mem_ -> imm_, allocate new mem_
        D->>BG: Signal bg_cv_.notify_one()
    end
    D->>M: Assign contiguous SequenceNumber range
    D->>M: Release mutex_ during I/O
    D->>W: AddRecord(batch.Contents())
    opt opts.sync == true
        W->>W: fsync()
    end
    D->>MT: Insert entries into SkipList (lock-free w/ single writer)
    D->>M: Acquire mutex_, update LastSequence, pop writers_, wake waiters
    D-->>C: Return Status::OK()
```

**Backpressure thresholds (defaults in `include/forge/options.h` & `src/engine/version_set.h`):**
- `write_buffer_size = 4 MiB` — rotates `mem_` to `imm_` and triggers an L0 flush.
- `l0_compaction_trigger = 4` — schedules background L0 → L1 compaction.
- `l0_slowdown_writes_trigger = 8` — inserts a 1 ms pacing delay so background compaction can drain L0.
- `l0_stop_writes_trigger = 12` — hard-stalls writers until L0 drops below the threshold.

---

## 5. Read Path & MVCC Snapshots

```mermaid
flowchart TD
    Start["Get(ReadOptions, user_key)"] --> Snap["Resolve snapshot sequence<br/>(opts.snapshot or LastSequence)"]
    Snap --> LK["Construct LookupKey(user_key, seq)"]
    LK --> Mem{"Check active mem_<br/>(SkipList lookup)"}
    Mem -->|"kValue"| RetOK["Return Status::OK(value)"]
    Mem -->|"kDeletion tombstone"| RetNF["Return Status::NotFound"]
    Mem -->|"Not present"| Imm{"imm_ != nullptr?"}
    Imm -->|"Yes: check imm_"| ImmRes{"Found in imm_?"}
    ImmRes -->|"kValue"| RetOK
    ImmRes -->|"kDeletion"| RetNF
    ImmRes -->|"No"| L0["Search overlapping L0 files<br/>(newest file_number first)"]
    Imm -->|"No"| L0
    L0 --> L0Hit{"Found?"}
    L0Hit -->|"kValue"| RetOK
    L0Hit -->|"kDeletion"| RetNF
    L0Hit -->|"No"| LN["Binary search L1..L6<br/>(disjoint sorted key ranges)"]
    LN --> Bloom{"FilterBlockReader<br/>KeyMayMatch(offset, user_key)?"}
    Bloom -->|"false (definite miss)"| NextLevel["Skip block -> next level"]
    Bloom -->|"true (possible hit)"| Cache{"Sharded LRU Block Cache hit?"}
    Cache -->|"Hit"| BlockSearch["Block::Iterator::Seek (restart binary search)"]
    Cache -->|"Miss"| DiskRead["ReadBlock + CRC32C check -> insert cache"] --> BlockSearch
    BlockSearch --> Match{"Matching user_key?"}
    Match -->|"kValue"| RetOK
    Match -->|"kDeletion"| RetNF
    Match -->|"No / EOF"| NextLevel
    NextLevel --> More{"More levels?"}
    More -->|"Yes"| LN
    More -->|"No"| RetNF
```

### Snapshot Isolation (`SnapshotList`)
Active snapshots are stored in an intrusive doubly-linked list (`SnapshotImpl` in `src/engine/snapshot_impl.h`) ordered by ascending `SequenceNumber`. During compaction, `smallest_snapshot` is set to:
- `snapshots_.oldest()->sequence_number()` if any snapshot is open, or
- `versions_->LastSequence()` otherwise.

Compaction preserves every historical version and tombstone visible to `smallest_snapshot`, guaranteeing that open snapshots observe an immutable point-in-time view across concurrent writes, flushes, and compactions.

---

## 6. Leveled Compaction State Machine

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> FlushMemTable: imm_ != nullptr
    FlushMemTable --> BuildSST: BuildTable(imm_) -> L0 (or up to L2 if non-overlapping)
    BuildSST --> ApplyManifest: VersionEdit + LogAndApply
    ApplyManifest --> DeleteObsolete: Remove stale WAL / SSTables
    DeleteObsolete --> Idle

    Idle --> PickCompaction: Manual CompactRange or NeedsCompaction
    PickCompaction --> TrivialMove: 1 input file, 0 overlapping in L+1, low grandparent overlap
    TrivialMove --> ApplyManifest: Metadata-only move L -> L+1 (no rewrite)

    PickCompaction --> MergeCompaction: Overlapping inputs in L and L+1
    MergeCompaction --> DoWork: MergingIterator over inputs
    DoWork --> DropObsolete: Drop overwritten keys & tombstones <= smallest_snapshot
    DropObsolete --> FinishSST: Rotate SSTable at target_file_size_base (2 MiB)
    FinishSST --> ApplyManifest
```

### Key Compaction Rules
1. **Level Capacity Targets:** `L1` targets `max_bytes_for_level_base = 10 MiB`; each subsequent level multiplies by `level_size_multiplier = 10` (`L2 = 100 MiB`, `L3 = 1 GiB`, …).
2. **Compaction Scoring:**
   - For `L0`: `score = num_files / l0_compaction_trigger` (file-count driven because L0 files overlap).
   - For `L1..L5`: `score = level_bytes / max_bytes_for_level(level)`.
   - Bottom level `L6` (`kNumLevels - 1`) is never selected as a compaction source (defensively guarded in both `DBImpl::CompactRange` and `VersionSet::SetupOtherInputs` / `VersionSet::CompactRange`).
3. **Trivial Move:** When a compaction has 1 input file in level `L`, 0 overlapping files in `L+1`, and bounded overlap in `L+2`, `VersionSet` simply deletes the file metadata from `L` and adds it to `L+1` in `MANIFEST` — zero data copying.
4. **Clean Shutdown:** If `shutting_down_` becomes true mid-compaction, `DBImpl::CleanupCompaction()` explicitly invokes `compact->builder->Abandon()` before destroying the `TableBuilder` to prevent unfinished-file assertions and resource leaks.

---

## 7. Crash Recovery Protocol

```mermaid
sequenceDiagram
    participant D as DB::Open()
    participant E as POSIX env
    participant V as VersionSet
    participant M as MANIFEST-*
    participant W as WAL (.log)
    participant T as TableBuilder

    D->>E: Acquire exclusive file lock (LOCK)
    D->>V: Recover(&save_manifest)
    V->>E: Read CURRENT -> active MANIFEST filename
    V->>M: Replay VersionEdit records via wal::Reader
    Note over V: Reconstruct live SSTable set per level,<br/>last_sequence, next_file_number, log_number
    V-->>D: Recovered Version
    D->>E: Scan directory for *.log with file_num >= log_number
    loop For each WAL file in ascending file_number order
        D->>W: Stream records via wal::Reader (CRC32C checked)
        Note over W: Truncated tail or corrupt record skipped<br/>when !paranoid_checks
        D->>D: Replay WriteBatch into fresh MemTable
        alt MemTable exceeds write_buffer_size
            D->>T: Flush intermediate SSTable to L0
        end
    end
    D->>V: LogAndApply final VersionEdit (new log_number + last_sequence)
    D->>D: DeleteObsoleteFiles()
    D->>D: Start background compaction thread
```

---

## 8. Directory & File Layout

```text
<dbname>/
├── LOCK                 # Exclusive flock() preventing dual-process corruption
├── CURRENT              # Single line naming the active MANIFEST-NNNNNN file
├── MANIFEST-000001      # WAL-framed stream of VersionEdit metadata deltas
├── 000003.log           # Active Write-Ahead Log (32 KiB blocks + CRC32C)
├── 000004.ldb           # Immutable SSTable (data + Bloom + metaindex + index + footer)
└── 000005.ldb           # Immutable SSTable
```

---

## 9. Concurrency & Locking Summary

| Primitive / Mechanism | Protected State | Notes |
|---|---|---|
| `DBImpl::mutex_` | `writers_` queue, `mem_`, `imm_`, `versions_`, `snapshots_`, `bg_compaction_scheduled_`, `bg_error_` | Released during WAL I/O, `fsync()`, SSTable building, and compaction merges |
| `DBImpl::bg_cv_` | Writer stall wakeup & background compaction thread signaling | Prevents busy-waiting on both L0 stalls and idle compaction |
| `SkipList` atomic pointers | Active & immutable `MemTable` nodes | Release/acquire ordering for lock-free concurrent reads with single writer |
| `Version` / `MemTable` refcounts | Lifetime of immutable snapshots & SSTable metadata | Guarantees readers never see freed memory or unlinked files mid-operation |
| `ShardedLRUCache` (16 shards) | Decoded SSTable blocks | Independent per-shard mutexes eliminate global cache lock contention |
| `LOCK` file | Entire database directory | POSIX `fcntl` file lock rejects concurrent `DB::Open()` from another process |
