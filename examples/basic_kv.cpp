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

void PrintAll(forge::DB* db, std::string_view label) {
  std::cout << "\n--- " << label << " ---\n";
  std::unique_ptr<forge::Iterator> it(db->NewIterator(forge::ReadOptions{}));
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    std::cout << "  " << it->key() << " = " << it->value() << "\n";
  }
  Check(it->status(), "full iteration");
}

void PrintPrefix(forge::DB* db, std::string_view prefix) {
  std::cout << "\n--- Prefix scan: \"" << prefix << "*\" ---\n";
  std::unique_ptr<forge::Iterator> it(db->NewIterator(forge::ReadOptions{}));
  for (it->Seek(prefix); it->Valid() && it->key().starts_with(prefix); it->Next()) {
    std::cout << "  " << it->key() << " = " << it->value() << "\n";
  }
  Check(it->status(), "prefix iteration");
}

void PrintRange(forge::DB* db, std::string_view start, std::string_view end) {
  std::cout << "\n--- Range scan: [\"" << start << "\", \"" << end << "\") ---\n";
  std::unique_ptr<forge::Iterator> it(db->NewIterator(forge::ReadOptions{}));
  for (it->Seek(start); it->Valid() && it->key() < end; it->Next()) {
    std::cout << "  " << it->key() << " = " << it->value() << "\n";
  }
  Check(it->status(), "range iteration");
}

}  // namespace

int main() {
  const std::string db_path =
      (std::filesystem::temp_directory_path() / "forge_example_basic_kv").string();

  forge::Options opts;
  opts.create_if_missing = true;
  forge::DestroyDB(db_path, opts);

  std::unique_ptr<forge::DB> db;
  Check(forge::DB::Open(opts, db_path, &db), "DB::Open");

  std::cout << "=== forge-lsm Basic KV Example ===\n";

  // 1. Single Put / Get / Delete operations.
  forge::WriteOptions wo;
  forge::ReadOptions ro;

  Check(db->Put(wo, "user:1001", "Alice"), "Put user:1001");
  Check(db->Put(wo, "user:1002", "Bob"), "Put user:1002");
  Check(db->Put(wo, "user:1003", "Charlie"), "Put user:1003");
  Check(db->Put(wo, "config:theme", "dark"), "Put config:theme");
  Check(db->Put(wo, "config:region", "us-east-1"), "Put config:region");

  std::string val;
  Check(db->Get(ro, "user:1002", &val), "Get user:1002");
  std::cout << "Get user:1002 => " << val << "\n";

  Check(db->Delete(wo, "user:1002"), "Delete user:1002");
  forge::Status deleted = db->Get(ro, "user:1002", &val);
  std::cout << "Get user:1002 after Delete => " << deleted.ToString() << "\n";

  // 2. Atomic WriteBatch.
  forge::WriteBatch batch;
  batch.Put("user:1004", "Diana");
  batch.Put("user:1005", "Eve");
  batch.Put("order:2001", "pending");
  batch.Put("order:2002", "shipped");
  batch.Delete("config:theme");
  Check(db->Write(wo, &batch), "WriteBatch commit");
  std::cout << "Committed WriteBatch with " << batch.Count() << " operations.\n";

  // 3. Full, prefix, and range iterations.
  PrintAll(db.get(), "Full database scan");
  PrintPrefix(db.get(), "user:");
  PrintRange(db.get(), "order:", "user:1004");

  // 4. Explicit Flush and CompactRange.
  Check(db->Flush(), "Flush");
  std::cout << "\nFlushed memtable to L0 SSTable.\n";

  db->CompactRange(nullptr, nullptr);
  std::cout << "Compacted full key range.\n";

  // 5. Inspect DB stats and properties.
  std::string prop;
  if (db->GetProperty("forge.stats", &prop)) {
    std::cout << "\n--- DB Stats ---\n" << prop;
    if (prop.empty() || prop.back() != '\n') {
      std::cout << "\n";
    }
  }
  if (db->GetProperty("forge.approximate-memory-usage", &prop)) {
    std::cout << "Approximate memory usage: " << prop << " bytes\n";
  }

  db.reset();
  forge::DestroyDB(db_path, opts);
  std::cout << "\nDone.\n";
  return 0;
}
