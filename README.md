# forge-lsm

A high-performance, embedded **LSM-Tree** key-value storage engine written in modern **C++20** with zero external dependencies beyond the C++20 standard library, POSIX, and pthreads.

`forge-lsm` implements a complete persistent, ordered key-value store modeled after LevelDB/RocksDB: write-ahead logging with CRC32C block framing, lock-free Arena-allocated SkipList MemTables, prefix-compressed SSTables with Bloom filters and a sharded LRU block cache, MVCC snapshots, leveled background compaction, and crash recovery.

---

## Architecture

```mermaid
flowchart TB
    subgraph WritePath["Write Path"]
        WB["WriteBatch (Put / Delete)"]
        WAL["WAL (32 KiB framed blocks, CRC32C)"]
        MEM["MemTable (Arena + Lock-free SkipList)"]
        IMM["Immutable MemTable"]
        WB --> WAL
        WB --> MEM
        MEM -- "write_buffer_size reached" --> IMM
    end

    subgraph Storage["On-Disk Storage (7 Levels)"]
        L0["L0 SSTables (overlapping ranges)"]
        L1["L1 SSTables (disjoint, 10 MiB)"]
        LN["L2..L6 SSTables (10x per level)"]
        IMM -- "Flush" --> L0
        L0 -- "Compaction" --> L1
        L1 -- "Compaction" --> LN
    end

    subgraph ReadPath["Read Path (MVCC Snapshot Sequence)"]
        GET["Get() / Iterator"]
        CACHE["Sharded LRU Block Cache + Bloom Filters"]
        GET --> MEM
        GET --> IMM
        GET --> CACHE
        CACHE --> L0
        CACHE --> L1
        CACHE --> LN
    end

    MANIFEST["MANIFEST + CURRENT (VersionSet metadata)"]
    L0 -.-> MANIFEST
    L1 -.-> MANIFEST
    LN -.-> MANIFEST
```

- **Write path:** `WriteBatch` → `WAL` (32 KiB block-framed, CRC32C masked checksums) → `MemTable` (Arena-backed SkipList) → `Immutable MemTable` → flushed to `L0` SSTable → leveled background compaction through `L1..L6`.
- **Read path:** `MemTable` → `Immutable MemTable` → `L0..L6` SSTables (newest-first in L0, binary-searched in L1..L6) accelerated by per-block **Bloom filters** and a **16-shard LRU block cache**.

---

## Features

- **Zero external dependencies:** Pure C++20 + POSIX/pthreads + CMake.
- **Ordered KV store:** Arbitrary byte-string keys and values with lexicographical ordering.
- **Atomic `WriteBatch`:** Mix `Put` and `Delete` operations into a single atomic WAL record.
- **MVCC Snapshots:** Lightweight point-in-time read snapshots consistent across concurrent writes, overwrites, deletes, flushes, and compactions.
- **Write-Ahead Log (WAL) & Crash Recovery:** 32 KiB block-framed log with `FIRST`/`MIDDLE`/`LAST` fragmentation, masked CRC32C verification, and graceful handling of truncated tails.
- **SSTables:** Prefix-compressed data blocks with restart points, index & metaindex blocks, 2 KiB-granularity Bloom filter blocks, and `MANIFEST`/`CURRENT` versioning.
- **Sharded LRU Block Cache:** 16-shard thread-safe cache with ref-counted handles and charge-bounded eviction.
- **Leveled Compaction:** Background thread performing MemTable flushes, trivial moves, and multi-way merge compactions dropping obsolete versions and tombstones below the oldest active snapshot watermark.
- **CLI & Examples:** Full-featured `forge_cli` (one-shot + interactive REPL + built-in benchmark) and 4 runnable C++ examples.

---

## Repository Layout

```text
forge-lsm/
├── include/forge/          # Public C++20 API headers (DB, Options, WriteBatch, Iterator, Snapshot, Cache, FilterPolicy, Status)
├── src/
│   ├── util/               # Coding, CRC32C, Hash, Bloom filter, Sharded LRU Cache, Arena, InternalKey, WriteBatch, Filename, POSIX Env
│   ├── wal/                # 32 KiB block-framed WAL writer & CRC32C recovery reader
│   ├── memtable/           # Header-only lock-free SkipList & reference-counted MemTable
│   ├── sstable/            # BlockBuilder/Block, FilterBlock, TableBuilder/Table, MergingIterator, TwoLevelIterator, TableCache
│   ├── engine/             # VersionSet, VersionEdit, MANIFEST recovery, SnapshotList, DBIter, compaction & DBImpl
│   └── cli/                # forge_cli tool (REPL, commands, benchmark)
├── examples/               # 4 standalone C++ example programs
├── tests/                  # Zero-dependency CTest suite (unit, recovery, compaction, concurrency, differential fuzz)
├── .github/workflows/      # GitHub Actions CI (Ubuntu g++ / CMake / CTest)
├── CMakeLists.txt
└── LICENSE                 # MIT
```

---

## Build

Requires CMake >= 3.16 and a C++20 compiler (GCC 11+, Clang 14+).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

This produces:
- `build/libforge_lsm.a` — core static library
- `build/src/cli/forge_cli` — CLI tool
- `build/examples/example_*` — 4 example executables
- `build/tests/*_test` — 4 CTest test binaries

---

## Running Tests

```bash
ctest --test-dir build --output-on-failure
```

| Suite | Coverage |
| --- | --- |
| `util_test` | Varint/fixed coding, CRC32C vectors & masking, Bloom filter FPR/FNR, sharded LRU cache (pinning, eviction, concurrency), Arena alignment, InternalKey ordering, WriteBatch |
| `wal_mem_test` | WAL framing/fragmentation/seeking/corruption/truncation, SkipList ordering & seeking, MemTable CRUD/tombstones/MVCC |
| `sstable_test` | Prefix-compressed BlockBuilder/Block, multi-block FilterBlock, TableBuilder/Table round-trip + Bloom short-circuit + block cache + corruption detection, MergingIterator |
| `db_test` | CRUD & >100 KiB values, WriteBatch atomicity, bidirectional iteration, MVCC snapshots across flush/compaction, recovery & `DestroyDB`, multi-level compaction, multi-threaded stress test, and a **5,000-op deterministic differential fuzz test** against `std::map` |

---

## CLI Usage (`forge_cli`)

`forge_cli` supports both one-shot commands and an interactive REPL when invoked without a subcommand:

```bash
# Basic operations
./build/src/cli/forge_cli --db /tmp/mydb put user:1 "Alice"
./build/src/cli/forge_cli --db /tmp/mydb get user:1
./build/src/cli/forge_cli --db /tmp/mydb exists user:1
./build/src/cli/forge_cli --db /tmp/mydb batch user:2=Bob user:3=Carol
./build/src/cli/forge_cli --db /tmp/mydb scan user:1 user:9 --limit 10
./build/src/cli/forge_cli --db /tmp/mydb del user:2

# Maintenance & inspection
./build/src/cli/forge_cli --db /tmp/mydb flush
./build/src/cli/forge_cli --db /tmp/mydb compact
./build/src/cli/forge_cli --db /tmp/mydb stats

# Built-in benchmark
./build/src/cli/forge_cli --db /tmp/mydb bench 1000

# Interactive REPL
./build/src/cli/forge_cli --db /tmp/mydb

# Remove database
./build/src/cli/forge_cli --db /tmp/mydb destroy
```

### Benchmark Results (`bench 1000`, Release build)

| Workload | Throughput | Bandwidth |
| --- | ---: | ---: |
| Sequential Write | 308,502 ops/s | 43.54 MB/s |
| Random Read | 1,316,325 ops/s | 185.79 MB/s |
| Random Write | 302,373 ops/s | 42.68 MB/s |
| Full Scan | 4,152,570 ops/s | 583.84 MB/s |

---

## Examples

Run any of the 4 standalone examples after building:

| Binary | Source | Description |
| --- | --- | --- |
| `./build/examples/example_basic_kv` | `examples/basic_kv.cpp` | `Put`/`Get`/`Delete`, atomic `WriteBatch`, full/prefix/range iteration, `Flush`, `CompactRange`, and DB properties |
| `./build/examples/example_mvcc_snapshots` | `examples/mvcc_snapshots.cpp` | Point-in-time MVCC isolation across multiple snapshots, overwrites, deletes, and flushes |
| `./build/examples/example_crash_recovery` | `examples/crash_recovery.cpp` | Durability and reopen recovery combining flushed SSTables, WAL-only writes, overwrites, and tombstones |
| `./build/examples/example_mini_timeseries` | `examples/mini_timeseries.cpp` | Composite-key time-series sensor store (`sensor_id\|zero_padded_ts`) with batched ingestion (4,000 readings), range queries, min/max/avg aggregations, and compaction |

---

## C++ API Quickstart

```cpp
#include <iostream>
#include <memory>
#include <string>

#include "forge/db.h"
#include "forge/options.h"
#include "forge/write_batch.h"

int main() {
  forge::Options options;
  options.create_if_missing = true;

  std::unique_ptr<forge::DB> db;
  forge::Status s = forge::DB::Open(options, "/tmp/forge_quickstart", &db);
  if (!s.ok()) {
    std::cerr << "Open failed: " << s.ToString() << "\n";
    return 1;
  }

  forge::WriteOptions wo;
  forge::ReadOptions ro;

  db->Put(wo, "hello", "world");

  forge::WriteBatch batch;
  batch.Put("k1", "v1");
  batch.Put("k2", "v2");
  batch.Delete("hello");
  db->Write(wo, &batch);

  const forge::Snapshot* snap = db->GetSnapshot();
  db->Put(wo, "k1", "v1_new");

  std::string value;
  ro.snapshot = snap;
  db->Get(ro, "k1", &value);  // "v1"

  db->ReleaseSnapshot(snap);
  return 0;
}
```

---

## License

MIT — see [LICENSE](LICENSE).
