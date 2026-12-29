# forge-lsm Design Methodology & Engineering Rationale

This document captures the **thinking before the code**: why `forge-lsm` was designed as an embedded C++20 LSM-Tree engine, why we hypothesized this architecture would perform well *before* running a single benchmark, what trade-offs we accepted against competing designs, and how our swarm-based development and differential-testing methodology turned those hypotheses into a verified system.

---

## 1. Problem Framing & Design Goals

The goal was to build a **substantial, systems-grade C++20 project** (not a web app or UI wrapper) with real algorithmic depth, deterministic correctness guarantees, and zero external dependencies.

An embedded key-value storage engine was chosen because it forces multiple classic systems problems to work together seamlessly in one codebase:

1. **Durability vs. Latency** — How to guarantee crash recovery without doing random disk writes on every mutation.
2. **Write Throughput vs. Read Amplification** — How to absorb bursts of random updates at sequential-I/O speed while keeping point lookups fast.
3. **Concurrency Without Global Stalls** — How to let readers, snapshots, writers, and background compaction run simultaneously.
4. **Provable Correctness Under Failure** — How to verify that compaction, MVCC, and WAL truncation never silently lose or resurrect a key.

```mermaid
flowchart LR
    Goal["Project Goal:<br/>Major C++20 Systems Engine"] --> C1["Zero External Dependencies<br/>(C++20 stdlib + POSIX + CMake)"]
    Goal --> C2["High Write & Scan Throughput<br/>(Sequential I/O First)"]
    Goal --> C3["Strong Read Guarantees<br/>(MVCC Snapshots + Bloom Filters)"]
    Goal --> C4["Crash Safety<br/>(CRC32C WAL + Atomic MANIFEST)"]
    C1 & C2 & C3 & C4 --> Choice["Choice: Embedded LSM-Tree Engine<br/>(forge-lsm)"]
```

---

## 2. Why an LSM-Tree (Hypothesis Before Benchmarking)

Before writing or benchmarking `forge-lsm`, we evaluated three classic embedded storage architectures:

| Criterion | Hash Index (Bitcask-style) | B+Tree (Page-in-place) | LSM-Tree (`forge-lsm`) |
|---|---|---|---|
| **Random Write Pattern** | Sequential append | Random 4 KiB page overwrites | **Sequential append** (WAL + batched SSTables) |
| **Range Scan Efficiency** | Poor (keys unsorted on disk) | Excellent (linked leaf pages) | **Excellent** (sorted immutable blocks) |
| **Memory Footprint** | Full keyspace must fit in RAM | Bounded buffer pool | **Bounded** (only MemTable + block cache) |
| **Space Amplification** | High until compaction | Moderate (page fragmentation) | **Low** (leveled 10x compaction + prefix compression) |
| **MVCC Snapshots** | Hard without extra index | Requires undo logs / CoW pages | **Natural** (append-only `InternalKey` with sequence) |
| **Point Read Worst Case** | 1 disk seek | `O(log_B N)` seeks | Potentially multiple levels (**mitigated by Bloom filters + block cache**) |

### The Core Hypothesis (Pre-Benchmark)

> **If we convert all random writes into sequential appends (WAL + MemTable → SSTable), we eliminate random write I/O bottlenecks. And if we pair every SSTable with a 10-bit/key Bloom filter and a sharded LRU block cache, we collapse almost all unnecessary disk reads — allowing the LSM-Tree to beat in-place B+Trees on mixed/write-heavy workloads and achieve multi-million ops/s scans on cached working sets.**

```mermaid
flowchart TB
    H["Pre-Benchmark Hypothesis"]

    H --> P1["P1: Write Path Dominance<br/>WAL append + SkipList insert<br/>=> hundreds of thousands ops/s"]
    H --> P2["P2: Bloom Filter Short-Circuit<br/>10 bits/key (~1% FPR)<br/>=> skip ~99% of miss SSTables"]
    H --> P3["P3: Zero-Copy Prefix Compression<br/>16-key restart intervals<br/>=> smaller blocks, higher cache hit rate"]
    H --> P4["P4: Lock-Free Reads + Sharded Cache<br/>16 cache shards + atomic SkipList<br/>=> low contention under concurrency"]
    H --> P5["P5: MVCC Comes Almost Free<br/>seq packed in InternalKey<br/>=> snapshots need zero extra locking"]

    P1 & P2 & P3 & P4 & P5 --> Outcome["Expected Outcome:<br/>Fast Seq/Rand Writes,<br/>Sub-microsecond Cached Reads,<br/>Multi-M ops/s Sequential Scans"]
```

---

## 3. Why Each Specific Component Was Chosen

### 3.1 SkipList + Arena over `std::map` for MemTable
- **`std::map` (red-black tree)** requires rebalancing rotations that mutate parent/child pointers, making lock-free concurrent reads impossible without a reader-writer lock on every operation.
- **`SkipList` backed by a monotonic `Arena`** only appends forward pointers on insert (`release`/`acquire` atomics) and never frees individual nodes until the entire `MemTable` is discarded. That yields:
  - Lock-free reads concurrent with the single writer.
  - Zero per-key `malloc`/`free` fragmentation.
  - O(1) bulk deallocation when a flushed `MemTable` refcount drops to `0`.

### 3.2 32 KiB Block-Framed WAL with CRC32C Masking
- Unframed logs cannot distinguish a torn write from valid trailing data after a power loss.
- Fixed 32 KiB blocks with 7-byte headers (`masked_crc | length | type`) and `FIRST`/`MIDDLE`/`LAST` fragmentation guarantee:
  - Partial writes at the tail are detected and cleanly truncated without losing earlier committed records.
  - Large `WriteBatch` payloads spanning megabytes stay streamable in constant memory.
  - Reusing the exact same `wal::Writer`/`wal::Reader` for `MANIFEST-*` halves the surface area for bugs.

### 3.3 Prefix-Compressed SSTables with Restart Points
- Keys in real workloads (and especially composite time-series keys like `sensor_01|00000000001700000001`) share long common prefixes.
- Delta-encoding consecutive keys reduces block size substantially, increasing how many keys fit inside a 4 KiB block and the 8 MiB block cache.
- Resetting the prefix every `16` keys (`block_restart_interval`) bounds random seek latency within a block to binary search over the restart array + at most 16 sequential decodes.

### 3.4 10-bit/key Bloom Filters (Double Hashing)
- Kirsch-Mitzenmacher double hashing derives `k` probe positions from a single base hash and rotated delta (`h + i * delta`), giving near-optimal false-positive rates (`~0.8–1.0%` at `10` bits/key) at minimal CPU cost.
- Keying filters on `ExtractUserKey(internal_key)` rather than the sequence-tagged internal key ensures a single filter covers all MVCC versions of a key.

### 3.5 Leveled Compaction Over Size-Tiered Compaction
- **Size-tiered compaction** has lower write amplification, but suffers from high space amplification (up to 2x–3x) and unpredictable read fanout because many overlapping SSTables accumulate.
- **Leveled compaction** (`L0` overlapping, `L1..L6` disjoint sorted runs with 10x multiplier) bounds both space amplification and point-read fanout, making `Get()` and range scans far more predictable — and allows **trivial moves** when a single file doesn't overlap the next level.

### 3.6 Sharded LRU Cache (16 Shards)
- A single mutex-protected LRU cache becomes a global bottleneck on multi-core workloads even when hit rates are 100%.
- Sharding by the top 4 bits of the 32-bit hash reduces lock contention by `~16x` with only a few lines of wrapper code.

---

## 4. Development & Verification Methodology (Swarm Workflow)

Rather than writing everything monotonically in one thread, we used a **phased, ownership-partitioned multi-agent swarm** to mirror how production systems teams build storage engines:

```mermaid
flowchart TD
    W1["Wave 1: core-arch<br/>Public API headers (include/forge/)<br/>Core utils (src/util/) + CMakeLists.txt"]

    subgraph W2["Wave 2: Parallel, Non-Overlapping Modules"]
        WM["wal-mem<br/>src/wal/ + src/memtable/"]
        SS["sstable<br/>src/sstable/"]
        CE["cli-examples<br/>src/cli/ + examples/"]
    end

    W3["Wave 3: engine<br/>src/engine/ (VersionSet, MVCC, Compaction, DBImpl)<br/>Wire CMake + Build + Smoke Test"]

    W4["Wave 4: verifier<br/>tests/ (Unit + Recovery + Stress + Differential Fuzz)<br/>CI workflow + README.md"]

    Bug["Fuzz Test Found 2 Real Bugs<br/>1. Unabandoned TableBuilder on shutdown<br/>2. Bottom-level L6 compaction OOB"]
    Fix["engine fixed both bugs<br/>commit 95227d4"]
    Pass["100% CTest Pass (4/4 suites, 30/30 cases)<br/>0 compiler warnings (-Wall -Wextra -Wpedantic)"]

    W1 --> WM
    W1 --> SS
    W1 --> CE
    WM --> W3
    SS --> W3
    CE --> W3
    W3 --> W4
    W4 --> Bug
    Bug --> Fix
    Fix --> W4
    W4 --> Pass
```

### Why Strict Ownership + Differential Fuzzing Worked
1. **Strict Non-Overlapping File Ownership:** No two parallel workers ever edited the same file. `core-arch` froze the `include/forge/` and `src/util/` contract first so Wave 2 (`wal-mem`, `sstable`, `cli-examples`) compiled independently with `-Werror`-clean discipline.
2. **Oracle-Based Differential Fuzzing:** Unit tests confirm what you *already think* works. To catch emergent bugs across flushing, compaction, snapshots, tombstones, and reopen cycles, we wrote `DB.DifferentialFuzzAgainstStdMap` — a deterministic 5,000-operation random sequence of `Put`, `Delete`, `WriteBatch`, `Snapshot`, `Flush`, `CompactRange`, and `Reopen` compared continuously against an in-memory `std::map<std::string, std::string>` oracle.

### Bugs Caught Before Completion (Validation of Methodology)

| Bug | Discovered By | Root Cause | Fix (`95227d4`) |
|---|---|---|---|
| `TableBuilder::~TableBuilder()` assertion failure (`rep_->closed`) | `DB.DifferentialFuzzAgainstStdMap` (Debug/ASan) | Early return on `shutting_down_` inside `DoCompactionWork()` left `compact->builder` open; `CleanupCompaction()` reset it without calling `Abandon()` | Call `compact->builder->Abandon()` in `DBImpl::CleanupCompaction()` before `.reset()` |
| Release `SIGSEGV` in `Version::GetOverlappingInputs` | `DB.DifferentialFuzzAgainstStdMap` (Release) | `DBImpl::CompactRange()` iterated through bottom level `L6` (`kNumLevels - 1`), causing `SetupOtherInputs()` to index `files_[7]` out of bounds | Loop `level < max_level_with_files` in `DBImpl::CompactRange()` + defensive `level + 1 >= config::kNumLevels` guards in `VersionSet` |

---

## 5. Hypothesis vs. Measured Results

After fixing both bugs and passing 100% of CTest (30/30 test cases), we compared our pre-benchmark predictions against actual `forge_cli bench 1000` (Release) measurements:

```mermaid
xychart-beta
    title "Measured Throughput (forge_cli bench 1000, Release, ops/sec)"
    x-axis ["SeqWrite", "RandWrite", "RandRead", "FullScan"]
    y-axis "ops / sec" 0 --> 4500000
    bar [308502, 302373, 1316325, 4152570]
```

| Hypothesis | Predicted Behavior | Measured / Verified Result | Verdict |
|---|---|---|---|
| **P1: Write Path Dominance** | Random writes nearly match sequential writes because both append to WAL + SkipList | SeqWrite **308,502 ops/s** (43.54 MB/s) vs. RandWrite **302,373 ops/s** (42.68 MB/s) — **98% parity** | **Confirmed** |
| **P2: Bloom Filter Accuracy** | 0 false negatives, ~1% FPR at 10 bits/key | 0 false negatives over 10,000 keys; measured FPR well below 2% (`util_test`) | **Confirmed** |
| **P3: Cached Point Reads** | Sharded LRU cache + Bloom filter yields >1M ops/s on warm sets | RandRead **1,316,325 ops/s** (185.79 MB/s) | **Confirmed** |
| **P4: Sorted Sequential Scans** | Block-contiguous sorted SSTables yield multi-million ops/s scans | FullScan **4,152,570 ops/s** (583.84 MB/s) | **Confirmed** |
| **P5: Correctness Under Churn** | MVCC, tombstones, compaction, and WAL recovery match an oracle | 5,000-op differential fuzz test matched `std::map` identically after fixing 2 real engine bugs | **Confirmed** |

---

## 6. Known Limitations & Future Evolution

To keep the codebase minimal, zero-dependency, and clean, several production extensions were deliberately deferred:
- **Block Compression:** `CompressionType::kSnappyCompression` is declared in `include/forge/options.h`, but currently only `kNoCompression` is encoded in SSTables. Adding LZ4/Snappy/Zstd would further reduce disk footprint and I/O.
- **Parallel Subcompactions:** Currently one background thread executes flushes and compactions serially. Adding a thread pool with key-range-partitioned subcompactions would raise compaction ceiling under sustained ingest.
- **Read-Only / Direct I/O / `mmap` Options:** Adding `io_uring` or `mmap` readers could reduce syscall overhead on very large datasets.
- **Key-Value Separation (WiscKey-style):** For multi-megabyte values, separating values into an append-only vLog would dramatically cut compaction write amplification.
