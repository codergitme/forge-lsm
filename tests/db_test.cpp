#include "test_harness.h"

#include <atomic>
#include <cstdint>
#include <iomanip>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "forge/db.h"
#include "forge/iterator.h"
#include "forge/options.h"
#include "forge/snapshot.h"
#include "forge/write_batch.h"

using namespace forge;

namespace {

std::unique_ptr<DB> OpenDB(const std::string& path, Options opts = {}) {
  opts.create_if_missing = true;
  std::unique_ptr<DB> db;
  ASSERT_OK(DB::Open(opts, path, &db));
  return db;
}

std::string KeyOf(int i) {
  std::ostringstream oss;
  oss << "k" << std::setw(5) << std::setfill('0') << i;
  return oss.str();
}

std::map<std::string, std::string> DumpAll(DB* db, const ReadOptions& ro = {}) {
  std::map<std::string, std::string> out;
  std::unique_ptr<Iterator> it(db->NewIterator(ro));
  it->SeekToFirst();
  while (it->Valid()) {
    out.emplace(std::string(it->key()), std::string(it->value()));
    it->Next();
  }
  ASSERT_OK(it->status());
  return out;
}

}  // namespace

// -----------------------------------------------------------------------------
// Basic CRUD & Large values
// -----------------------------------------------------------------------------
TEST(DB, BasicCrudAndLargeValues) {
  test::TempDir dir("forge_db_crud");
  auto db = OpenDB(dir.path());
  WriteOptions wo;
  ReadOptions ro;
  std::string val;

  // Missing key.
  ASSERT_NOT_FOUND(db->Get(ro, "missing", &val));

  // Put & Get.
  ASSERT_OK(db->Put(wo, "foo", "bar"));
  ASSERT_OK(db->Get(ro, "foo", &val));
  ASSERT_EQ(val, "bar");

  // Overwrite.
  ASSERT_OK(db->Put(wo, "foo", "baz"));
  ASSERT_OK(db->Get(ro, "foo", &val));
  ASSERT_EQ(val, "baz");

  // Empty value.
  ASSERT_OK(db->Put(wo, "empty", ""));
  ASSERT_OK(db->Get(ro, "empty", &val));
  ASSERT_EQ(val, "");

  // Delete.
  ASSERT_OK(db->Delete(wo, "foo"));
  ASSERT_NOT_FOUND(db->Get(ro, "foo", &val));

  // Delete non-existent key succeeds cleanly.
  ASSERT_OK(db->Delete(wo, "never_existed"));

  // Large value > 100 KB (exercises WAL fragmentation across 32KB blocks).
  std::string large(150 * 1024, '\0');
  for (size_t i = 0; i < large.size(); ++i) {
    large[i] = static_cast<char>('A' + (i % 26));
  }
  ASSERT_OK(db->Put(wo, "large", large));
  ASSERT_OK(db->Get(ro, "large", &val));
  ASSERT_EQ(val.size(), large.size());
  ASSERT_EQ(val, large);

  // Flush and re-read large value from SSTable.
  ASSERT_OK(db->Flush());
  val.clear();
  ASSERT_OK(db->Get(ro, "large", &val));
  ASSERT_EQ(val, large);
}

// -----------------------------------------------------------------------------
// WriteBatch atomicity
// -----------------------------------------------------------------------------
TEST(DB, WriteBatchMixedPutsAndDeletes) {
  test::TempDir dir("forge_db_batch");
  auto db = OpenDB(dir.path());
  WriteOptions wo;
  ReadOptions ro;
  std::string val;

  ASSERT_OK(db->Put(wo, "a", "1"));
  ASSERT_OK(db->Put(wo, "b", "2"));

  WriteBatch batch;
  batch.Put("a", "10");
  batch.Delete("b");
  batch.Put("c", "30");
  batch.Put("d", "40");
  batch.Delete("c");  // Put then Delete in the same batch.
  ASSERT_OK(db->Write(wo, &batch));

  ASSERT_OK(db->Get(ro, "a", &val));
  ASSERT_EQ(val, "10");
  ASSERT_NOT_FOUND(db->Get(ro, "b", &val));
  ASSERT_NOT_FOUND(db->Get(ro, "c", &val));
  ASSERT_OK(db->Get(ro, "d", &val));
  ASSERT_EQ(val, "40");
}

// -----------------------------------------------------------------------------
// Iteration across MemTable + Immutable + SSTables
// -----------------------------------------------------------------------------
TEST(DB, FullAndRangeBidirectionalIteration) {
  test::TempDir dir("forge_db_iter");
  auto db = OpenDB(dir.path());
  WriteOptions wo;

  std::map<std::string, std::string> expected;
  for (int i = 0; i < 100; ++i) {
    std::string k = KeyOf(i);
    std::string v = "v_sst_" + std::to_string(i);
    ASSERT_OK(db->Put(wo, k, v));
    expected[k] = v;
  }
  ASSERT_OK(db->Flush());

  // Overwrite some, delete some, add new keys in MemTable.
  for (int i = 0; i < 100; i += 5) {
    std::string k = KeyOf(i);
    std::string v = "v_mem_" + std::to_string(i);
    ASSERT_OK(db->Put(wo, k, v));
    expected[k] = v;
  }
  for (int i = 2; i < 100; i += 7) {
    std::string k = KeyOf(i);
    ASSERT_OK(db->Delete(wo, k));
    expected.erase(k);
  }
  for (int i = 100; i < 120; ++i) {
    std::string k = KeyOf(i);
    std::string v = "v_new_" + std::to_string(i);
    ASSERT_OK(db->Put(wo, k, v));
    expected[k] = v;
  }

  // Forward scan.
  auto actual = DumpAll(db.get());
  ASSERT_EQ(actual.size(), expected.size());
  ASSERT_TRUE(actual == expected);

  // Backward scan.
  {
    std::unique_ptr<Iterator> it(db->NewIterator(ReadOptions{}));
    it->SeekToLast();
    auto rit = expected.rbegin();
    while (it->Valid()) {
      ASSERT_TRUE(rit != expected.rend());
      ASSERT_EQ(it->key(), std::string_view(rit->first));
      ASSERT_EQ(it->value(), std::string_view(rit->second));
      ++rit;
      it->Prev();
    }
    ASSERT_TRUE(rit == expected.rend());
    ASSERT_OK(it->status());
  }

  // Range Seek.
  {
    std::unique_ptr<Iterator> it(db->NewIterator(ReadOptions{}));
    it->Seek(KeyOf(42));
    auto exp = expected.lower_bound(KeyOf(42));
    ASSERT_TRUE(it->Valid());
    ASSERT_EQ(it->key(), std::string_view(exp->first));
    ASSERT_EQ(it->value(), std::string_view(exp->second));
  }
}

// -----------------------------------------------------------------------------
// MVCC Snapshots across flushes and compactions
// -----------------------------------------------------------------------------
TEST(DB, SnapshotIsolationAcrossFlushAndCompaction) {
  test::TempDir dir("forge_db_snap");
  auto db = OpenDB(dir.path());
  WriteOptions wo;

  ASSERT_OK(db->Put(wo, "k1", "v1"));
  ASSERT_OK(db->Put(wo, "k2", "v2"));
  const Snapshot* s1 = db->GetSnapshot();

  ASSERT_OK(db->Put(wo, "k1", "v1_updated"));
  ASSERT_OK(db->Delete(wo, "k2"));
  ASSERT_OK(db->Put(wo, "k3", "v3"));
  ASSERT_OK(db->Flush());
  const Snapshot* s2 = db->GetSnapshot();

  ASSERT_OK(db->Put(wo, "k1", "v1_final"));
  ASSERT_OK(db->Delete(wo, "k3"));
  ASSERT_OK(db->Flush());
  db->CompactRange(nullptr, nullptr);

  ReadOptions ro1, ro2, ro_live;
  ro1.snapshot = s1;
  ro2.snapshot = s2;

  std::string val;
  // Snapshot 1 sees original state.
  ASSERT_OK(db->Get(ro1, "k1", &val));
  ASSERT_EQ(val, "v1");
  ASSERT_OK(db->Get(ro1, "k2", &val));
  ASSERT_EQ(val, "v2");
  ASSERT_NOT_FOUND(db->Get(ro1, "k3", &val));

  // Snapshot 2 sees intermediate state.
  ASSERT_OK(db->Get(ro2, "k1", &val));
  ASSERT_EQ(val, "v1_updated");
  ASSERT_NOT_FOUND(db->Get(ro2, "k2", &val));
  ASSERT_OK(db->Get(ro2, "k3", &val));
  ASSERT_EQ(val, "v3");

  // Live view sees final state.
  ASSERT_OK(db->Get(ro_live, "k1", &val));
  ASSERT_EQ(val, "v1_final");
  ASSERT_NOT_FOUND(db->Get(ro_live, "k2", &val));
  ASSERT_NOT_FOUND(db->Get(ro_live, "k3", &val));

  // Iterator view at Snapshot 1.
  auto dump1 = DumpAll(db.get(), ro1);
  ASSERT_EQ(dump1.size(), 2U);
  ASSERT_EQ(dump1["k1"], "v1");
  ASSERT_EQ(dump1["k2"], "v2");

  // Iterator view at Snapshot 2.
  auto dump2 = DumpAll(db.get(), ro2);
  ASSERT_EQ(dump2.size(), 2U);
  ASSERT_EQ(dump2["k1"], "v1_updated");
  ASSERT_EQ(dump2["k3"], "v3");

  db->ReleaseSnapshot(s1);
  db->ReleaseSnapshot(s2);
}

// -----------------------------------------------------------------------------
// Persistence, WAL recovery, CompactRange, DestroyDB
// -----------------------------------------------------------------------------
TEST(DB, PersistenceRecoveryAndDestroy) {
  test::TempDir dir("forge_db_recover");
  WriteOptions wo;
  ReadOptions ro;

  {
    auto db = OpenDB(dir.path());
    for (int i = 0; i < 50; ++i) {
      ASSERT_OK(db->Put(wo, KeyOf(i), "flushed_" + std::to_string(i)));
    }
    ASSERT_OK(db->Flush());
    // Leave un-flushed writes and tombstones in WAL only.
    ASSERT_OK(db->Put(wo, KeyOf(10), "wal_override_10"));
    ASSERT_OK(db->Delete(wo, KeyOf(20)));
    ASSERT_OK(db->Put(wo, KeyOf(100), "wal_only_100"));
  }

  // Reopen & verify WAL + SSTable recovery.
  {
    Options opts;
    opts.error_if_exists = true;
    std::unique_ptr<DB> err_db;
    ASSERT_FALSE(DB::Open(opts, dir.path(), &err_db).ok());

    auto db = OpenDB(dir.path());
    std::string val;
    ASSERT_OK(db->Get(ro, KeyOf(0), &val));
    ASSERT_EQ(val, "flushed_0");
    ASSERT_OK(db->Get(ro, KeyOf(10), &val));
    ASSERT_EQ(val, "wal_override_10");
    ASSERT_NOT_FOUND(db->Get(ro, KeyOf(20), &val));
    ASSERT_OK(db->Get(ro, KeyOf(100), &val));
    ASSERT_EQ(val, "wal_only_100");

    ASSERT_OK(db->Flush());
    db->CompactRange(nullptr, nullptr);
  }

  // Reopen after Flush + CompactRange.
  {
    auto db = OpenDB(dir.path());
    std::string val;
    ASSERT_OK(db->Get(ro, KeyOf(10), &val));
    ASSERT_EQ(val, "wal_override_10");
    ASSERT_NOT_FOUND(db->Get(ro, KeyOf(20), &val));
    ASSERT_OK(db->Get(ro, KeyOf(100), &val));
    ASSERT_EQ(val, "wal_only_100");
  }

  ASSERT_OK(DestroyDB(dir.path(), Options{}));
}

// -----------------------------------------------------------------------------
// Multi-level compaction
// -----------------------------------------------------------------------------
TEST(DB, ForcedMultiLevelCompaction) {
  test::TempDir dir("forge_db_compact");
  Options opts;
  opts.create_if_missing = true;
  opts.write_buffer_size = 64 * 1024;  // Small buffer -> many L0 files.
  opts.l0_compaction_trigger = 4;
  opts.target_file_size_base = 64 * 1024;
  opts.max_bytes_for_level_base = 256 * 1024;

  auto db = OpenDB(dir.path(), opts);
  WriteOptions wo;
  ReadOptions ro;

  const std::string payload(512, 'x');
  std::map<std::string, std::string> expected;
  constexpr int kEntries = 2000;
  for (int i = 0; i < kEntries; ++i) {
    std::string k = KeyOf((i * 73) % kEntries);
    std::string v = payload + "_" + std::to_string(i);
    ASSERT_OK(db->Put(wo, k, v));
    expected[k] = v;
  }
  ASSERT_OK(db->Flush());
  db->CompactRange(nullptr, nullptr);

  // Check level properties show files stored across SSTable levels.
  int total_files = 0;
  for (int lvl = 0; lvl < 7; ++lvl) {
    std::string prop_val;
    ASSERT_TRUE(db->GetProperty(
        "forge.num-files-at-level" + std::to_string(lvl), &prop_val));
    total_files += std::stoi(prop_val);
  }
  ASSERT_GT(total_files, 0);

  std::string stats;
  ASSERT_TRUE(db->GetProperty("forge.stats", &stats));
  ASSERT_FALSE(stats.empty());

  // Verify every single key survived compaction intact.
  auto actual = DumpAll(db.get(), ro);
  ASSERT_EQ(actual.size(), expected.size());
  ASSERT_TRUE(actual == expected);
}

// -----------------------------------------------------------------------------
// Multi-threaded stress test
// -----------------------------------------------------------------------------
TEST(DB, ConcurrentWritersReadersAndSnapshots) {
  test::TempDir dir("forge_db_mt");
  Options opts;
  opts.create_if_missing = true;
  opts.write_buffer_size = 128 * 1024;
  auto db = OpenDB(dir.path(), opts);

  std::atomic<bool> done{false};
  std::atomic<int> read_errors{0};

  constexpr int kWriters = 3;
  constexpr int kOpsPerWriter = 300;
  std::vector<std::thread> writers;
  for (int w = 0; w < kWriters; ++w) {
    writers.emplace_back([&, w]() {
      WriteOptions wo;
      for (int i = 0; i < kOpsPerWriter; ++i) {
        std::string k = "w" + std::to_string(w) + "_" + KeyOf(i);
        std::string v = "val_" + std::to_string(w) + "_" + std::to_string(i);
        Status s = db->Put(wo, k, v);
        if (!s.ok()) read_errors.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  std::vector<std::thread> readers;
  for (int r = 0; r < 2; ++r) {
    readers.emplace_back([&]() {
      while (!done.load(std::memory_order_acquire)) {
        const Snapshot* snap = db->GetSnapshot();
        ReadOptions ro;
        ro.snapshot = snap;
        std::unique_ptr<Iterator> it(db->NewIterator(ro));
        std::string prev;
        bool first = true;
        for (it->SeekToFirst(); it->Valid(); it->Next()) {
          if (!first && std::string(it->key()) <= prev) {
            read_errors.fetch_add(1, std::memory_order_relaxed);
          }
          prev.assign(it->key());
          first = false;
        }
        if (!it->status().ok()) {
          read_errors.fetch_add(1, std::memory_order_relaxed);
        }
        it.reset();
        db->ReleaseSnapshot(snap);
      }
    });
  }

  for (auto& th : writers) th.join();
  done.store(true, std::memory_order_release);
  for (auto& th : readers) th.join();

  ASSERT_EQ(read_errors.load(), 0);
  auto all = DumpAll(db.get());
  ASSERT_EQ(all.size(), static_cast<size_t>(kWriters * kOpsPerWriter));
}

// -----------------------------------------------------------------------------
// Randomized differential fuzz test against std::map oracle
// -----------------------------------------------------------------------------
TEST(DB, DifferentialFuzzAgainstStdMap) {
  test::TempDir dir("forge_db_fuzz");
  Options opts;
  opts.create_if_missing = true;
  opts.write_buffer_size = 64 * 1024;
  opts.block_size = 1024;
  opts.l0_compaction_trigger = 4;

  auto db = OpenDB(dir.path(), opts);
  std::map<std::string, std::string> oracle;

  std::mt19937 rng(0xC0FFEE42U);
  constexpr int kKeySpace = 250;
  constexpr int kTotalOps = 5000;

  std::uniform_int_distribution<int> op_dist(0, 99);
  std::uniform_int_distribution<int> key_dist(0, kKeySpace - 1);
  std::uniform_int_distribution<int> vlen_dist(0, 128);

  auto rand_val = [&]() {
    int len = vlen_dist(rng);
    std::string s(static_cast<size_t>(len), '\0');
    for (int i = 0; i < len; ++i) {
      s[static_cast<size_t>(i)] = static_cast<char>('a' + (rng() % 26));
    }
    return s;
  };

  WriteOptions wo;
  ReadOptions ro;
  std::string actual_val;

  // Also keep one historical snapshot periodically verified.
  const Snapshot* held_snap = nullptr;
  std::map<std::string, std::string> snap_oracle;

  for (int step = 0; step < kTotalOps; ++step) {
    int roll = op_dist(rng);
    if (roll < 40) {
      // Put
      std::string k = KeyOf(key_dist(rng));
      std::string v = rand_val();
      ASSERT_OK(db->Put(wo, k, v));
      oracle[k] = v;
    } else if (roll < 55) {
      // Delete
      std::string k = KeyOf(key_dist(rng));
      ASSERT_OK(db->Delete(wo, k));
      oracle.erase(k);
    } else if (roll < 70) {
      // WriteBatch (2-5 mixed ops)
      WriteBatch wb;
      int n = 2 + static_cast<int>(rng() % 4);
      for (int i = 0; i < n; ++i) {
        std::string k = KeyOf(key_dist(rng));
        if (rng() % 3 == 0) {
          wb.Delete(k);
          oracle.erase(k);
        } else {
          std::string v = rand_val();
          wb.Put(k, v);
          oracle[k] = v;
        }
      }
      ASSERT_OK(db->Write(wo, &wb));
    } else if (roll < 92) {
      // Get & compare against oracle
      std::string k = KeyOf(key_dist(rng));
      Status s = db->Get(ro, k, &actual_val);
      auto it = oracle.find(k);
      if (it == oracle.end()) {
        ASSERT_NOT_FOUND(s);
      } else {
        ASSERT_OK(s);
        ASSERT_EQ(actual_val, it->second);
      }
    } else if (roll < 95) {
      // Snapshot rotate & verify old snapshot
      if (held_snap != nullptr) {
        ReadOptions sro;
        sro.snapshot = held_snap;
        auto snap_dump = DumpAll(db.get(), sro);
        ASSERT_EQ(snap_dump.size(), snap_oracle.size());
        ASSERT_TRUE(snap_dump == snap_oracle);
        db->ReleaseSnapshot(held_snap);
      }
      held_snap = db->GetSnapshot();
      snap_oracle = oracle;
    } else if (roll < 97) {
      // Flush
      ASSERT_OK(db->Flush());
    } else if (roll < 98) {
      // CompactRange
      db->CompactRange(nullptr, nullptr);
    } else {
      // Reopen DB (must release snapshot first)
      if (held_snap != nullptr) {
        db->ReleaseSnapshot(held_snap);
        held_snap = nullptr;
      }
      db.reset();
      db = OpenDB(dir.path(), opts);
    }

    // Periodic full forward scan comparison.
    if ((step + 1) % 500 == 0) {
      auto dump = DumpAll(db.get(), ro);
      ASSERT_EQ(dump.size(), oracle.size());
      ASSERT_TRUE(dump == oracle);
    }
  }

  if (held_snap != nullptr) {
    ReadOptions sro;
    sro.snapshot = held_snap;
    auto snap_dump = DumpAll(db.get(), sro);
    ASSERT_EQ(snap_dump.size(), snap_oracle.size());
    ASSERT_TRUE(snap_dump == snap_oracle);
    db->ReleaseSnapshot(held_snap);
  }

  // Final full comparison.
  auto final_dump = DumpAll(db.get(), ro);
  ASSERT_EQ(final_dump.size(), oracle.size());
  ASSERT_TRUE(final_dump == oracle);
}

FORGE_TEST_MAIN()
