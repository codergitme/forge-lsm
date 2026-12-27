#include "test_harness.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "memtable/memtable.h"
#include "memtable/skiplist.h"
#include "util/arena.h"
#include "util/env.h"
#include "util/internal_key.h"
#include "wal/log_format.h"
#include "wal/log_reader.h"
#include "wal/log_writer.h"

using namespace forge;

namespace {

class RecordingReporter : public wal::Reader::Reporter {
 public:
  size_t dropped_bytes = 0;
  int calls = 0;
  Status last_status;

  void Corruption(size_t bytes, const Status& status) override {
    dropped_bytes += bytes;
    ++calls;
    last_status = status;
  }
};

std::string MakePattern(size_t len, char seed) {
  std::string s(len, '\0');
  for (size_t i = 0; i < len; ++i) {
    s[i] = static_cast<char>('a' + ((i + static_cast<size_t>(seed)) % 26));
  }
  return s;
}

void WriteLogRecords(const std::string& path,
                     const std::vector<std::string>& records) {
  std::unique_ptr<WritableFile> wf;
  ASSERT_OK(env::NewWritableFile(path, &wf));
  wal::Writer writer(wf.get());
  for (const auto& rec : records) {
    ASSERT_OK(writer.AddRecord(rec));
  }
  ASSERT_OK(wf->Close());
}

std::vector<std::string> ReadLogRecords(const std::string& path,
                                        uint64_t initial_offset = 0,
                                        bool checksum = true,
                                        RecordingReporter* reporter = nullptr) {
  std::unique_ptr<SequentialFile> sf;
  ASSERT_OK(env::NewSequentialFile(path, &sf));
  wal::Reader reader(sf.get(), reporter, checksum, initial_offset);
  std::vector<std::string> out;
  std::string_view record;
  std::string scratch;
  while (reader.ReadRecord(&record, &scratch)) {
    out.emplace_back(record);
  }
  return out;
}

}  // namespace

// -----------------------------------------------------------------------------
// WAL tests
// -----------------------------------------------------------------------------
TEST(WAL, EmptySmallBoundaryAndFragmentedRecords) {
  test::TempDir dir("forge_wal_basic");
  std::string log_path = dir.file("000001.log");

  const size_t kBlock = wal::kBlockSize;
  const size_t kHdr = wal::kHeaderSize;

  std::vector<std::string> expected = {
      "",                                       // empty record
      "small",                                  // tiny record
      MakePattern(kBlock - kHdr - 10, 1),       // nearly fills block
      MakePattern(3, 2),                        // forces trailer zero-padding
      MakePattern(kBlock - kHdr, 3),            // exact single-block record
      MakePattern(kBlock, 4),                   // FIRST + LAST
      MakePattern(2 * kBlock + 1234, 5),        // FIRST + MIDDLE + LAST
      "after fragmentation",                    // trailing small record
  };

  WriteLogRecords(log_path, expected);
  RecordingReporter reporter;
  auto actual = ReadLogRecords(log_path, 0, true, &reporter);

  ASSERT_EQ(reporter.calls, 0);
  ASSERT_EQ(actual.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    ASSERT_EQ(actual[i].size(), expected[i].size());
    ASSERT_EQ(actual[i], expected[i]);
  }
}

TEST(WAL, SeekWithInitialOffset) {
  test::TempDir dir("forge_wal_offset");
  std::string log_path = dir.file("000002.log");

  std::vector<std::string> records = {
      MakePattern(10000, 1),
      MakePattern(10000, 2),
      MakePattern(10000, 3),
      MakePattern(10000, 4),
      MakePattern(5000, 5),
  };
  WriteLogRecords(log_path, records);

  RecordingReporter reporter;
  // Offset past the first record starts returning records at or after that offset.
  auto after_first = ReadLogRecords(log_path, 15000, true, &reporter);
  ASSERT_EQ(reporter.calls, 0);
  ASSERT_FALSE(after_first.empty());
  ASSERT_EQ(after_first.back(), records.back());
  ASSERT_LT(after_first.size(), records.size());

  // Offset beyond EOF yields zero records.
  auto beyond_eof = ReadLogRecords(log_path, 1000000, true, &reporter);
  ASSERT_TRUE(beyond_eof.empty());
}

TEST(WAL, CorruptionDetectionAndTruncatedTail) {
  test::TempDir dir("forge_wal_corrupt");
  std::string log_path = dir.file("000003.log");

  std::vector<std::string> records = {
      "first-record",
      "second-record-to-corrupt",
      MakePattern(wal::kBlockSize, 9),  // Spans into next block boundary.
      "third-record-survives",
  };
  WriteLogRecords(log_path, records);

  // Flip a byte inside the second record's payload.
  std::string contents;
  ASSERT_OK(ReadFileToString(log_path, &contents));
  size_t pos = contents.find("second-record");
  ASSERT_NE(pos, std::string::npos);
  contents[pos + 3] ^= 0xFF;
  ASSERT_OK(WriteStringToFile(contents, log_path));

  RecordingReporter reporter;
  auto recovered = ReadLogRecords(log_path, 0, true, &reporter);
  ASSERT_GT(reporter.calls, 0);
  ASSERT_GT(reporter.dropped_bytes, 0U);
  // First record before corruption must survive, and the corrupted record must
  // not appear in the recovered stream.
  ASSERT_GE(recovered.size(), 1U);
  ASSERT_EQ(recovered[0], "first-record");
  for (const auto& r : recovered) {
    ASSERT_NE(r, "second-record-to-corrupt");
  }
  ASSERT_EQ(recovered.back(), "third-record-survives");

  // Truncated tail should terminate cleanly without crashing.
  std::string trunc_path = dir.file("000004.log");
  WriteLogRecords(trunc_path, {"alpha", "beta", MakePattern(500, 7)});
  std::string trunc_contents;
  ASSERT_OK(ReadFileToString(trunc_path, &trunc_contents));
  trunc_contents.resize(trunc_contents.size() - 200);
  ASSERT_OK(WriteStringToFile(trunc_contents, trunc_path));

  RecordingReporter trunc_reporter;
  auto trunc_out = ReadLogRecords(trunc_path, 0, true, &trunc_reporter);
  ASSERT_EQ(trunc_out.size(), 2U);
  ASSERT_EQ(trunc_out[0], "alpha");
  ASSERT_EQ(trunc_out[1], "beta");
}

// -----------------------------------------------------------------------------
// SkipList tests
// -----------------------------------------------------------------------------
namespace {

struct IntComparator {
  int operator()(const uint64_t& a, const uint64_t& b) const {
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
  }
};

}  // namespace

TEST(SkipList, InsertContainsAndBidirectionalIteration) {
  Arena arena;
  IntComparator cmp;
  SkipList<uint64_t, IntComparator> list(cmp, &arena);

  // Empty iterator behavior.
  SkipList<uint64_t, IntComparator>::Iterator empty_it(&list);
  ASSERT_FALSE(empty_it.Valid());
  empty_it.SeekToFirst();
  ASSERT_FALSE(empty_it.Valid());
  empty_it.SeekToLast();
  ASSERT_FALSE(empty_it.Valid());
  empty_it.Seek(42);
  ASSERT_FALSE(empty_it.Valid());

  // Insert out-of-order even numbers 0, 2, 4, ..., 198.
  std::vector<uint64_t> expected;
  for (uint64_t i = 0; i < 100; ++i) {
    uint64_t v = ((i * 37) % 100) * 2;
    list.Insert(v);
  }
  for (uint64_t i = 0; i < 100; ++i) {
    expected.push_back(i * 2);
    ASSERT_TRUE(list.Contains(i * 2));
    ASSERT_FALSE(list.Contains(i * 2 + 1));
  }

  // Forward scan.
  SkipList<uint64_t, IntComparator>::Iterator it(&list);
  it.SeekToFirst();
  std::vector<uint64_t> fwd;
  while (it.Valid()) {
    fwd.push_back(it.key());
    it.Next();
  }
  ASSERT_EQ(fwd.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    ASSERT_EQ(fwd[i], expected[i]);
  }

  // Backward scan.
  it.SeekToLast();
  std::vector<uint64_t> bwd;
  while (it.Valid()) {
    bwd.push_back(it.key());
    it.Prev();
  }
  ASSERT_EQ(bwd.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    ASSERT_EQ(bwd[i], expected[expected.size() - 1 - i]);
  }

  // Seek exact, between, and past last.
  it.Seek(0);
  ASSERT_TRUE(it.Valid());
  ASSERT_EQ(it.key(), 0U);

  it.Seek(51);
  ASSERT_TRUE(it.Valid());
  ASSERT_EQ(it.key(), 52U);

  it.Seek(198);
  ASSERT_TRUE(it.Valid());
  ASSERT_EQ(it.key(), 198U);

  it.Seek(199);
  ASSERT_FALSE(it.Valid());
}

// -----------------------------------------------------------------------------
// MemTable tests
// -----------------------------------------------------------------------------
TEST(MemTable, CrudTombstonesAndMVCC) {
  InternalKeyComparator cmp;
  auto* mem = new MemTable(cmp);
  mem->Ref();

  size_t initial_usage = mem->ApproximateMemoryUsage();

  mem->Add(1, ValueType::kValue, "k1", "v1_seq1");
  mem->Add(2, ValueType::kValue, "k2", "v2_seq2");
  mem->Add(3, ValueType::kValue, "k1", "v1_seq3");
  mem->Add(4, ValueType::kDeletion, "k1", "");
  mem->Add(5, ValueType::kValue, "k1", "v1_seq5");
  ASSERT_GE(mem->ApproximateMemoryUsage(), initial_usage);

  auto lookup = [&](std::string_view key, SequenceNumber seq,
                    std::string* val, Status* s) {
    *s = Status::OK();
    val->clear();
    return mem->Get(LookupKey(key, seq), val, s);
  };

  std::string val;
  Status s;

  // Missing key returns false.
  ASSERT_FALSE(lookup("missing", 10, &val, &s));

  // MVCC visibility for k1 across sequence numbers.
  ASSERT_TRUE(lookup("k1", 1, &val, &s));
  ASSERT_OK(s);
  ASSERT_EQ(val, "v1_seq1");

  ASSERT_TRUE(lookup("k1", 3, &val, &s));
  ASSERT_OK(s);
  ASSERT_EQ(val, "v1_seq3");

  ASSERT_TRUE(lookup("k1", 4, &val, &s));
  ASSERT_NOT_FOUND(s);

  ASSERT_TRUE(lookup("k1", 5, &val, &s));
  ASSERT_OK(s);
  ASSERT_EQ(val, "v1_seq5");

  // Iterator yields internal keys sorted by (user_key asc, seq desc).
  std::unique_ptr<Iterator> it(mem->NewIterator());
  it->SeekToFirst();
  std::vector<std::string> seen;
  while (it->Valid()) {
    ParsedInternalKey pik;
    ASSERT_TRUE(ParseInternalKey(it->key(), &pik));
    seen.push_back(std::string(pik.user_key) + "@" +
                   std::to_string(pik.sequence));
    it->Next();
  }
  ASSERT_EQ(seen.size(), 5U);
  ASSERT_EQ(seen[0], "k1@5");
  ASSERT_EQ(seen[1], "k1@4");
  ASSERT_EQ(seen[2], "k1@3");
  ASSERT_EQ(seen[3], "k1@1");
  ASSERT_EQ(seen[4], "k2@2");

  mem->Unref();
}

FORGE_TEST_MAIN()
