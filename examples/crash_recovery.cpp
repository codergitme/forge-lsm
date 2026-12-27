#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include "forge/db.h"
#include "forge/iterator.h"
#include "forge/options.h"
#include "forge/status.h"
#include "forge/write_batch.h"

namespace {

void Check(const forge::Status& s, std::string_view context) {
  if (!s.ok()) {
    std::cerr << "[FAIL] " << context << ": " << s.ToString() << "\n";
    std::exit(1);
  }
}

void ExpectValue(forge::DB* db, std::string_view key, std::string_view expected) {
  std::string actual;
  forge::Status s = db->Get(forge::ReadOptions{}, key, &actual);
  if (!s.ok() || actual != expected) {
    std::cerr << "[FAIL] Recovery mismatch for '" << key << "': expected '" << expected
              << "', status=" << s.ToString() << ", actual='" << actual << "'\n";
    std::exit(1);
  }
}

void ExpectNotFound(forge::DB* db, std::string_view key) {
  std::string actual;
  forge::Status s = db->Get(forge::ReadOptions{}, key, &actual);
  if (!s.IsNotFound()) {
    std::cerr << "[FAIL] Expected '" << key << "' to be deleted after recovery, got status="
              << s.ToString() << ", actual='" << actual << "'\n";
    std::exit(1);
  }
}

}  // namespace

int main() {
  const std::string db_path =
      (std::filesystem::temp_directory_path() / "forge_example_crash_recovery").string();

  forge::Options opts;
  opts.create_if_missing = true;
  forge::DestroyDB(db_path, opts);

  std::cout << "=== forge-lsm Crash Recovery & Durability Example ===\n";

  // Phase 1: Write durable SSTable data and unflushed WAL/MemTable data.
  {
    std::unique_ptr<forge::DB> db;
    Check(forge::DB::Open(opts, db_path, &db), "DB::Open (phase 1)");

    forge::WriteOptions wo_sync;
    wo_sync.sync = true;

    // These keys will be flushed to an L0 SSTable.
    for (int i = 0; i < 10; ++i) {
      Check(db->Put(wo_sync, "sstable:" + std::to_string(i), "persisted_v" + std::to_string(i)),
            "Put sstable key");
    }
    Check(db->Flush(), "Flush phase 1");
    std::cout << "Phase 1a: Flushed 10 keys to SSTable.\n";

    // These updates stay in the active MemTable and WAL only (no Flush).
    forge::WriteBatch wal_batch;
    for (int i = 0; i < 10; ++i) {
      wal_batch.Put("wal:" + std::to_string(i), "recovered_v" + std::to_string(i));
    }
    // Overwrite and delete entries that already exist in the SSTable.
    wal_batch.Put("sstable:3", "overwritten_in_wal");
    wal_batch.Delete("sstable:7");
    wal_batch.Delete("sstable:8");
    Check(db->Write(wo_sync, &wal_batch), "WriteBatch WAL-only updates");
    std::cout << "Phase 1b: Wrote 10 WAL-only keys, 1 overwrite, and 2 tombstones (no Flush).\n";

    // Cleanly close DB handle without flushing the active MemTable.
    db.reset();
    std::cout << "Phase 1c: Closed DB handle.\n";
  }

  // Phase 2: Reopen from disk and verify 100% recovery of SSTables, WAL, and tombstones.
  {
    forge::Options reopen_opts;
    reopen_opts.create_if_missing = false;
    std::unique_ptr<forge::DB> db;
    Check(forge::DB::Open(reopen_opts, db_path, &db), "DB::Open (recovery)");
    std::cout << "\nPhase 2: Reopened database from disk.\n";

    for (int i = 0; i < 10; ++i) {
      std::string key = "sstable:" + std::to_string(i);
      if (i == 3) {
        ExpectValue(db.get(), key, "overwritten_in_wal");
      } else if (i == 7 || i == 8) {
        ExpectNotFound(db.get(), key);
      } else {
        ExpectValue(db.get(), key, "persisted_v" + std::to_string(i));
      }
    }

    for (int i = 0; i < 10; ++i) {
      ExpectValue(db.get(), "wal:" + std::to_string(i), "recovered_v" + std::to_string(i));
    }

    std::cout << "[OK] All 10 SSTable keys, 10 WAL keys, 1 overwrite, and 2 tombstones verified.\n";

    std::cout << "\n--- Recovered keys ---\n";
    size_t count = 0;
    std::unique_ptr<forge::Iterator> it(db->NewIterator(forge::ReadOptions{}));
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      std::cout << "  " << it->key() << " = " << it->value() << "\n";
      ++count;
    }
    Check(it->status(), "recovery iteration");
    it.reset();
    std::cout << "Total live keys recovered: " << count << "\n";

    std::string stats;
    if (db->GetProperty("forge.stats", &stats)) {
      std::cout << "\n--- Recovery DB Stats ---\n" << stats;
      if (stats.empty() || stats.back() != '\n') {
        std::cout << "\n";
      }
    }

    db.reset();
  }

  forge::DestroyDB(db_path, opts);
  std::cout << "\nDone.\n";
  return 0;
}
