#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "forge/db.h"
#include "forge/iterator.h"
#include "forge/options.h"
#include "forge/snapshot.h"
#include "forge/status.h"

namespace {

void Check(const forge::Status& s, std::string_view context) {
  if (!s.ok()) {
    std::cerr << "[FAIL] " << context << ": " << s.ToString() << "\n";
    std::exit(1);
  }
}

void AssertEqual(const std::map<std::string, std::string>& actual,
                 const std::map<std::string, std::string>& expected,
                 std::string_view view_name) {
  if (actual != expected) {
    std::cerr << "[FAIL] Snapshot mismatch for " << view_name << "\n";
    std::exit(1);
  }
  std::cout << "[OK] " << view_name << " matches expected state (" << actual.size()
            << " entries):\n";
  for (const auto& [k, v] : actual) {
    std::cout << "  " << k << " = " << v << "\n";
  }
}

std::map<std::string, std::string> ReadView(forge::DB* db, const forge::Snapshot* snap) {
  forge::ReadOptions ro;
  ro.snapshot = snap;
  std::map<std::string, std::string> result;
  std::unique_ptr<forge::Iterator> it(db->NewIterator(ro));
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    result.emplace(std::string(it->key()), std::string(it->value()));
  }
  Check(it->status(), "iterator read");
  return result;
}

void VerifyPointGet(forge::DB* db, const forge::Snapshot* snap, std::string_view key,
                    bool expect_found, std::string_view expected_value = {}) {
  forge::ReadOptions ro;
  ro.snapshot = snap;
  std::string val;
  forge::Status s = db->Get(ro, key, &val);
  if (expect_found) {
    Check(s, key);
    if (val != expected_value) {
      std::cerr << "[FAIL] Point Get(" << key << ") expected '" << expected_value
                << "', got '" << val << "'\n";
      std::exit(1);
    }
  } else if (!s.IsNotFound()) {
    std::cerr << "[FAIL] Point Get(" << key << ") expected NotFound, got " << s.ToString()
              << "\n";
    std::exit(1);
  }
}

}  // namespace

int main() {
  const std::string db_path =
      (std::filesystem::temp_directory_path() / "forge_example_mvcc_snapshots").string();

  forge::Options opts;
  opts.create_if_missing = true;
  forge::DestroyDB(db_path, opts);

  std::unique_ptr<forge::DB> db;
  Check(forge::DB::Open(opts, db_path, &db), "DB::Open");

  std::cout << "=== forge-lsm MVCC Snapshots Example ===\n";

  forge::WriteOptions wo;

  // Initial state before Snapshot A.
  Check(db->Put(wo, "account:alice", "100"), "Put alice");
  Check(db->Put(wo, "account:bob", "200"), "Put bob");
  Check(db->Put(wo, "account:carol", "300"), "Put carol");

  const forge::Snapshot* snap_a = db->GetSnapshot();
  std::cout << "\nCaptured Snapshot A.\n";

  // Mutations between Snapshot A and Snapshot B.
  Check(db->Put(wo, "account:alice", "150"), "Update alice");
  Check(db->Delete(wo, "account:bob"), "Delete bob");
  Check(db->Put(wo, "account:dave", "400"), "Put dave");

  const forge::Snapshot* snap_b = db->GetSnapshot();
  std::cout << "Captured Snapshot B after updating alice, deleting bob, adding dave.\n";

  // Mutations after Snapshot B (live view).
  Check(db->Put(wo, "account:alice", "999"), "Update alice again");
  Check(db->Put(wo, "account:bob", "250"), "Re-insert bob");
  Check(db->Delete(wo, "account:carol"), "Delete carol");

  // Flush to SSTable to show MVCC isolation persists across memtable flush too.
  Check(db->Flush(), "Flush");

  std::cout << "\nVerifying iterator views:\n";
  AssertEqual(ReadView(db.get(), snap_a),
              {{"account:alice", "100"}, {"account:bob", "200"}, {"account:carol", "300"}},
              "Snapshot A");
  AssertEqual(ReadView(db.get(), snap_b),
              {{"account:alice", "150"}, {"account:carol", "300"}, {"account:dave", "400"}},
              "Snapshot B");
  AssertEqual(ReadView(db.get(), nullptr),
              {{"account:alice", "999"}, {"account:bob", "250"}, {"account:dave", "400"}},
              "Live view");

  // Verify point Get() through each snapshot.
  VerifyPointGet(db.get(), snap_a, "account:alice", true, "100");
  VerifyPointGet(db.get(), snap_a, "account:bob", true, "200");
  VerifyPointGet(db.get(), snap_a, "account:dave", false);

  VerifyPointGet(db.get(), snap_b, "account:alice", true, "150");
  VerifyPointGet(db.get(), snap_b, "account:bob", false);
  VerifyPointGet(db.get(), snap_b, "account:carol", true, "300");

  VerifyPointGet(db.get(), nullptr, "account:alice", true, "999");
  VerifyPointGet(db.get(), nullptr, "account:bob", true, "250");
  VerifyPointGet(db.get(), nullptr, "account:carol", false);
  std::cout << "\n[OK] All point Get() checks passed across Snapshot A, Snapshot B, and Live.\n";

  db->ReleaseSnapshot(snap_b);
  db->ReleaseSnapshot(snap_a);

  db.reset();
  forge::DestroyDB(db_path, opts);
  std::cout << "Done.\n";
  return 0;
}
