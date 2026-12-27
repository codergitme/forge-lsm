#include "test_harness.h"

#include <cstdint>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "forge/cache.h"
#include "forge/filter_policy.h"
#include "forge/iterator.h"
#include "forge/options.h"
#include "sstable/block.h"
#include "sstable/block_builder.h"
#include "sstable/filter_block.h"
#include "sstable/format.h"
#include "sstable/merger.h"
#include "sstable/table.h"
#include "sstable/table_builder.h"
#include "util/env.h"
#include "util/internal_key.h"

using namespace forge;

namespace {

std::string PadKey(const std::string& prefix, int i) {
  std::ostringstream oss;
  oss << prefix << std::setw(6) << std::setfill('0') << i;
  return oss.str();
}

std::string MakeIKey(std::string_view user_key, SequenceNumber seq = 1,
                     ValueType type = ValueType::kValue) {
  std::string out;
  AppendInternalKey(&out, ParsedInternalKey(user_key, seq, type));
  return out;
}

class VectorIterator : public Iterator {
 public:
  explicit VectorIterator(std::vector<std::pair<std::string, std::string>> data)
      : data_(std::move(data)) {}

  bool Valid() const override {
    return pos_ >= 0 && static_cast<size_t>(pos_) < data_.size();
  }
  void SeekToFirst() override { pos_ = data_.empty() ? -1 : 0; }
  void SeekToLast() override {
    pos_ = data_.empty() ? -1 : static_cast<int>(data_.size()) - 1;
  }
  void Seek(std::string_view target) override {
    InternalKeyComparator cmp;
    pos_ = -1;
    for (size_t i = 0; i < data_.size(); ++i) {
      if (cmp.Compare(data_[i].first, target) >= 0) {
        pos_ = static_cast<int>(i);
        return;
      }
    }
  }
  void Next() override {
    if (Valid()) ++pos_;
  }
  void Prev() override {
    if (Valid()) --pos_;
  }
  std::string_view key() const override { return data_[pos_].first; }
  std::string_view value() const override { return data_[pos_].second; }
  Status status() const override { return Status::OK(); }

 private:
  std::vector<std::pair<std::string, std::string>> data_;
  int pos_ = -1;
};

}  // namespace

// -----------------------------------------------------------------------------
// BlockBuilder + Block
// -----------------------------------------------------------------------------
TEST(Block, PrefixCompressionRestartAndSeek) {
  BlockBuilder builder(4);
  ASSERT_TRUE(builder.empty());

  std::vector<std::pair<std::string, std::string>> entries;
  for (int i = 0; i < 100; ++i) {
    std::string k = PadKey("prefix_key_", i * 2);
    std::string v = "value_" + std::to_string(i);
    builder.Add(k, v);
    entries.emplace_back(std::move(k), std::move(v));
  }
  ASSERT_FALSE(builder.empty());
  ASSERT_GT(builder.CurrentSizeEstimate(), 0U);

  std::string_view raw = builder.Finish();
  std::string owned(raw);

  BlockContents contents;
  contents.data = owned;
  contents.cachable = false;
  contents.heap_allocated = false;
  Block block(contents);
  ASSERT_EQ(block.size(), owned.size());

  // Bytewise comparator (nullptr).
  std::unique_ptr<Iterator> it(block.NewIterator(nullptr));
  it->SeekToFirst();
  size_t idx = 0;
  while (it->Valid()) {
    ASSERT_LT(idx, entries.size());
    ASSERT_EQ(it->key(), std::string_view(entries[idx].first));
    ASSERT_EQ(it->value(), std::string_view(entries[idx].second));
    ++idx;
    it->Next();
  }
  ASSERT_EQ(idx, entries.size());
  ASSERT_OK(it->status());

  // Backward scan.
  it->SeekToLast();
  idx = entries.size();
  while (it->Valid()) {
    ASSERT_GT(idx, 0U);
    --idx;
    ASSERT_EQ(it->key(), std::string_view(entries[idx].first));
    ASSERT_EQ(it->value(), std::string_view(entries[idx].second));
    it->Prev();
  }
  ASSERT_EQ(idx, 0U);

  // Seek before first.
  it->Seek("000000");
  ASSERT_TRUE(it->Valid());
  ASSERT_EQ(it->key(), std::string_view(entries.front().first));

  // Seek exact.
  it->Seek(entries[33].first);
  ASSERT_TRUE(it->Valid());
  ASSERT_EQ(it->key(), std::string_view(entries[33].first));
  ASSERT_EQ(it->value(), std::string_view(entries[33].second));

  // Seek between keys (odd index lands on next even key).
  std::string expected_36 = PadKey("prefix_key_", 36);
  it->Seek(PadKey("prefix_key_", 35));
  ASSERT_TRUE(it->Valid());
  ASSERT_EQ(it->key(), std::string_view(expected_36));

  // Seek past last.
  it->Seek("zzzzzz");
  ASSERT_FALSE(it->Valid());
}

TEST(Block, SingleEntry) {
  BlockBuilder builder(16);
  builder.Add("only", "val");
  std::string owned(builder.Finish());
  BlockContents bc{owned, false, false};
  Block block(bc);
  std::unique_ptr<Iterator> it(block.NewIterator(nullptr));
  it->SeekToFirst();
  ASSERT_TRUE(it->Valid());
  ASSERT_EQ(it->key(), std::string_view("only"));
  ASSERT_EQ(it->value(), std::string_view("val"));
  it->Next();
  ASSERT_FALSE(it->Valid());
  it->SeekToLast();
  ASSERT_TRUE(it->Valid());
  it->Prev();
  ASSERT_FALSE(it->Valid());
}

// -----------------------------------------------------------------------------
// FilterBlockBuilder + FilterBlockReader
// -----------------------------------------------------------------------------
TEST(FilterBlock, MultiBlockOffsets) {
  auto policy = NewBloomFilterPolicy(10);
  FilterBlockBuilder builder(policy.get());

  // Block 0 at offset 0.
  builder.StartBlock(0);
  builder.AddKey("foo");
  builder.AddKey("bar");
  builder.AddKey("baz");

  // Block 1 at offset 4096 (crosses 2KB boundary).
  builder.StartBlock(4096);
  builder.AddKey("alpha");
  builder.AddKey("beta");

  // Block 2 at offset 12000.
  builder.StartBlock(12000);
  builder.AddKey("gamma");

  std::string owned(builder.Finish());
  FilterBlockReader reader(policy.get(), owned);

  ASSERT_TRUE(reader.KeyMayMatch(0, "foo"));
  ASSERT_TRUE(reader.KeyMayMatch(0, "bar"));
  ASSERT_TRUE(reader.KeyMayMatch(0, "baz"));
  ASSERT_TRUE(reader.KeyMayMatch(4096, "alpha"));
  ASSERT_TRUE(reader.KeyMayMatch(4096, "beta"));
  ASSERT_TRUE(reader.KeyMayMatch(12000, "gamma"));

  // Cross-block non-matches should almost certainly return false.
  int false_hits = 0;
  for (int i = 0; i < 200; ++i) {
    if (reader.KeyMayMatch(0, "nope_" + std::to_string(i))) ++false_hits;
  }
  ASSERT_LT(false_hits, 10);
}

// -----------------------------------------------------------------------------
// TableBuilder + Table
// -----------------------------------------------------------------------------
TEST(Table, RoundTripBloomCacheInternalGetAndCorruption) {
  test::TempDir dir("forge_sstable");
  std::string path = dir.file("000001.ldb");

  Options opts;
  opts.block_size = 512;  // Force multiple data blocks.
  opts.block_restart_interval = 4;
  opts.bloom_bits_per_key = 10;
  opts.filter_policy = NewBloomFilterPolicy(10);
  opts.block_cache = NewLRUCache(1024 * 1024);

  std::vector<std::pair<std::string, std::string>> expected;
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_OK(env::NewWritableFile(path, &wf));
    TableBuilder builder(opts, wf.get());
    for (int i = 0; i < 400; ++i) {
      std::string uk = PadKey("user_", i * 2);
      std::string ik = MakeIKey(uk, 100 + i, ValueType::kValue);
      std::string val = "payload_" + std::to_string(i) + "_" + std::string(20, 'v');
      builder.Add(ik, val);
      expected.emplace_back(std::move(ik), std::move(val));
    }
    ASSERT_EQ(builder.NumEntries(), 400U);
    ASSERT_OK(builder.Finish());
    ASSERT_GT(builder.FileSize(), 0U);
    ASSERT_OK(wf->Close());
  }

  uint64_t fsize = 0;
  ASSERT_OK(env::GetFileSize(path, &fsize));

  std::unique_ptr<RandomAccessFile> raf;
  ASSERT_OK(env::NewRandomAccessFile(path, &raf));
  std::unique_ptr<Table> table;
  ASSERT_OK(Table::Open(opts, raf.get(), fsize, &table));

  ReadOptions ro;
  ro.verify_checksums = true;
  ro.fill_cache = true;

  // Full forward scan.
  {
    std::unique_ptr<Iterator> it(table->NewIterator(ro));
    it->SeekToFirst();
    size_t idx = 0;
    while (it->Valid()) {
      ASSERT_LT(idx, expected.size());
      ASSERT_EQ(it->key(), std::string_view(expected[idx].first));
      ASSERT_EQ(it->value(), std::string_view(expected[idx].second));
      ++idx;
      it->Next();
    }
    ASSERT_EQ(idx, expected.size());
    ASSERT_OK(it->status());
  }

  // Block cache should now hold entries.
  ASSERT_GT(opts.block_cache->TotalCharge(), 0U);

  // Backward scan.
  {
    std::unique_ptr<Iterator> it(table->NewIterator(ro));
    it->SeekToLast();
    size_t idx = expected.size();
    while (it->Valid()) {
      ASSERT_GT(idx, 0U);
      --idx;
      ASSERT_EQ(it->key(), std::string_view(expected[idx].first));
      ASSERT_EQ(it->value(), std::string_view(expected[idx].second));
      it->Prev();
    }
    ASSERT_EQ(idx, 0U);
    ASSERT_OK(it->status());
  }

  // ApproximateOffsetOf should be monotonically non-decreasing.
  uint64_t off_first = table->ApproximateOffsetOf(expected.front().first);
  uint64_t off_mid = table->ApproximateOffsetOf(expected[200].first);
  uint64_t off_past = table->ApproximateOffsetOf(MakeIKey("zzzzz", 1));
  ASSERT_LE(off_first, off_mid);
  ASSERT_LE(off_mid, off_past);
  ASSERT_LE(off_past, fsize);

  // InternalGet hit & Bloom-filter short-circuit miss.
  struct Saver {
    bool called = false;
    std::string k;
    std::string v;
  };
  auto save_fn = [](void* arg, std::string_view k, std::string_view v) {
    auto* s = static_cast<Saver*>(arg);
    s->called = true;
    s->k.assign(k);
    s->v.assign(v);
  };

  {
    Saver s;
    std::string target = MakeIKey(PadKey("user_", 40), 1000, ValueType::kValue);
    ASSERT_OK(table->InternalGet(ro, target, &s, save_fn));
    ASSERT_TRUE(s.called);
    ASSERT_EQ(ExtractUserKey(s.k), std::string_view(PadKey("user_", 40)));
    ASSERT_EQ(s.v, expected[20].second);
  }
  {
    Saver s;
    std::string miss = MakeIKey("nonexistent_key_xyz", 1000, ValueType::kValue);
    ASSERT_OK(table->InternalGet(ro, miss, &s, save_fn));
    ASSERT_FALSE(s.called);
  }

  // Flip a byte in the first data block and verify verify_checksums detects it.
  {
    std::string raw;
    ASSERT_OK(ReadFileToString(path, &raw));
    raw[10] ^= 0x55;
    std::string bad_path = dir.file("corrupt.ldb");
    ASSERT_OK(WriteStringToFile(raw, bad_path));

    Options bad_opts = opts;
    bad_opts.block_cache = NewLRUCache(1024 * 1024);  // Fresh cache so block is read.
    std::unique_ptr<RandomAccessFile> bad_raf;
    ASSERT_OK(env::NewRandomAccessFile(bad_path, &bad_raf));
    std::unique_ptr<Table> bad_table;
    ASSERT_OK(Table::Open(bad_opts, bad_raf.get(), raw.size(), &bad_table));

    std::unique_ptr<Iterator> it(bad_table->NewIterator(ro));
    it->SeekToFirst();
    ASSERT_CORRUPTION(it->status());
  }
}

// -----------------------------------------------------------------------------
// MergingIterator
// -----------------------------------------------------------------------------
TEST(Merger, ZeroOneAndMultipleOverlappingIterators) {
  InternalKeyComparator cmp;

  // 0 children.
  {
    std::unique_ptr<Iterator> m(NewMergingIterator(&cmp, nullptr, 0));
    m->SeekToFirst();
    ASSERT_FALSE(m->Valid());
    ASSERT_OK(m->status());
  }

  // 1 child.
  {
    std::vector<std::pair<std::string, std::string>> d = {
        {MakeIKey("a", 1), "1"},
        {MakeIKey("c", 1), "3"},
    };
    Iterator* children[1] = {new VectorIterator(d)};
    std::unique_ptr<Iterator> m(NewMergingIterator(&cmp, children, 1));
    m->SeekToFirst();
    ASSERT_TRUE(m->Valid());
    ASSERT_EQ(ExtractUserKey(m->key()), std::string_view("a"));
    m->Next();
    ASSERT_TRUE(m->Valid());
    ASSERT_EQ(ExtractUserKey(m->key()), std::string_view("c"));
    m->Next();
    ASSERT_FALSE(m->Valid());
  }

  // 3 overlapping children, forward and backward.
  {
    std::vector<std::pair<std::string, std::string>> c0 = {
        {MakeIKey("a", 5), "a5"},
        {MakeIKey("d", 1), "d1"},
        {MakeIKey("g", 2), "g2"},
    };
    std::vector<std::pair<std::string, std::string>> c1 = {
        {MakeIKey("a", 10), "a10"},
        {MakeIKey("b", 1), "b1"},
        {MakeIKey("e", 3), "e3"},
    };
    std::vector<std::pair<std::string, std::string>> c2 = {
        {MakeIKey("c", 1), "c1"},
        {MakeIKey("f", 1), "f1"},
    };
    Iterator* children[3] = {
        new VectorIterator(c0),
        new VectorIterator(c1),
        new VectorIterator(c2),
    };
    std::unique_ptr<Iterator> m(NewMergingIterator(&cmp, children, 3));

    const std::vector<std::string> expected_vals = {
        "a10", "a5", "b1", "c1", "d1", "e3", "f1", "g2"};

    m->SeekToFirst();
    std::vector<std::string> fwd;
    while (m->Valid()) {
      fwd.emplace_back(m->value());
      m->Next();
    }
    ASSERT_EQ(fwd.size(), expected_vals.size());
    for (size_t i = 0; i < expected_vals.size(); ++i) {
      ASSERT_EQ(fwd[i], expected_vals[i]);
    }

    m->SeekToLast();
    std::vector<std::string> bwd;
    while (m->Valid()) {
      bwd.emplace_back(m->value());
      m->Prev();
    }
    ASSERT_EQ(bwd.size(), expected_vals.size());
    for (size_t i = 0; i < expected_vals.size(); ++i) {
      ASSERT_EQ(bwd[i], expected_vals[expected_vals.size() - 1 - i]);
    }

    // Seek into middle and iterate forward.
    m->Seek(MakeIKey("d", 10));
    ASSERT_TRUE(m->Valid());
    ASSERT_EQ(m->value(), std::string_view("d1"));
    m->Prev();
    ASSERT_TRUE(m->Valid());
    ASSERT_EQ(m->value(), std::string_view("c1"));
  }
}

FORGE_TEST_MAIN()
