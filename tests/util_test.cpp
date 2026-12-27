#include "test_harness.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "forge/cache.h"
#include "forge/filter_policy.h"
#include "forge/write_batch.h"
#include "util/arena.h"
#include "util/coding.h"
#include "util/crc32c.h"
#include "util/internal_key.h"

using namespace forge;

// -----------------------------------------------------------------------------
// coding
// -----------------------------------------------------------------------------
TEST(Coding, Fixed32AndFixed64) {
  std::string buf;
  const uint32_t v32[] = {0U, 1U, 127U, 128U, 0x12345678U,
                          std::numeric_limits<uint32_t>::max()};
  const uint64_t v64[] = {0ULL, 1ULL, 0x0102030405060708ULL,
                          std::numeric_limits<uint64_t>::max()};

  for (uint32_t x : v32) PutFixed32(&buf, x);
  for (uint64_t x : v64) PutFixed64(&buf, x);

  const char* p = buf.data();
  for (uint32_t x : v32) {
    ASSERT_EQ(DecodeFixed32(p), x);
    p += 4;
  }
  for (uint64_t x : v64) {
    ASSERT_EQ(DecodeFixed64(p), x);
    p += 8;
  }
  ASSERT_EQ(static_cast<size_t>(p - buf.data()), buf.size());
}

TEST(Coding, Varint32Boundaries) {
  const uint32_t values[] = {
      0U, 1U, 127U, 128U, 255U, 16383U, 16384U, (1U << 21) - 1, 1U << 21,
      (1U << 28) - 1, 1U << 28, std::numeric_limits<uint32_t>::max()};
  std::string buf;
  for (uint32_t v : values) {
    size_t before = buf.size();
    PutVarint32(&buf, v);
    ASSERT_EQ(static_cast<int>(buf.size() - before), VarintLength(v));
  }

  std::string_view input(buf);
  for (uint32_t expected : values) {
    uint32_t actual = 0;
    ASSERT_TRUE(GetVarint32(&input, &actual));
    ASSERT_EQ(actual, expected);
  }
  ASSERT_TRUE(input.empty());

  // Truncated varint must fail cleanly.
  std::string truncated(1, static_cast<char>(0x80));
  std::string_view bad(truncated);
  uint32_t out = 0;
  ASSERT_FALSE(GetVarint32(&bad, &out));
}

TEST(Coding, Varint64Boundaries) {
  const uint64_t values[] = {
      0ULL, 1ULL, 127ULL, 128ULL, 16383ULL, 16384ULL,
      static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()),
      static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 1ULL,
      (1ULL << 56) - 1,
      std::numeric_limits<uint64_t>::max()};
  std::string buf;
  for (uint64_t v : values) {
    size_t before = buf.size();
    PutVarint64(&buf, v);
    ASSERT_EQ(static_cast<int>(buf.size() - before), VarintLength(v));
  }

  std::string_view input(buf);
  for (uint64_t expected : values) {
    uint64_t actual = 0;
    ASSERT_TRUE(GetVarint64(&input, &actual));
    ASSERT_EQ(actual, expected);
  }
  ASSERT_TRUE(input.empty());

  // 10-byte all-continuation varint must fail cleanly.
  std::string truncated(5, static_cast<char>(0x81));
  std::string_view bad(truncated);
  uint64_t out = 0;
  ASSERT_FALSE(GetVarint64(&bad, &out));
}

TEST(Coding, LengthPrefixedString) {
  const std::vector<std::string> items = {
      "", "a", "hello world", std::string(300, 'x'),
      std::string("\x00\x01\xff", 3)};
  std::string buf;
  for (const auto& s : items) {
    PutLengthPrefixedString(&buf, s);
  }

  std::string_view input(buf);
  for (const auto& expected : items) {
    std::string_view actual;
    ASSERT_TRUE(GetLengthPrefixedString(&input, &actual));
    ASSERT_EQ(actual, std::string_view(expected));
  }
  ASSERT_TRUE(input.empty());

  // Truncated payload must fail cleanly.
  std::string bad_buf;
  PutVarint32(&bad_buf, 10);
  bad_buf.append("short");
  std::string_view bad_view(bad_buf);
  std::string_view out;
  ASSERT_FALSE(GetLengthPrefixedString(&bad_view, &out));
}

// -----------------------------------------------------------------------------
// crc32c
// -----------------------------------------------------------------------------
TEST(CRC32C, KnownVectorsAndExtend) {
  // Standard iSCSI / Castagnoli test vectors.
  ASSERT_EQ(crc32c::Value("", 0), 0U);
  const char* digits = "123456789";
  ASSERT_EQ(crc32c::Value(digits, 9), 0xe3069283U);

  const unsigned char zeros[32] = {};
  ASSERT_EQ(crc32c::Value(reinterpret_cast<const char*>(zeros), 32),
            0x8a9136aaU);

  unsigned char ff[32];
  std::memset(ff, 0xff, sizeof(ff));
  ASSERT_EQ(crc32c::Value(reinterpret_cast<const char*>(ff), 32), 0x62a8ab43U);

  // Extend chaining must match single-pass CRC.
  uint32_t c1 = crc32c::Value("1234", 4);
  uint32_t c2 = crc32c::Extend(c1, "56789", 5);
  ASSERT_EQ(c2, 0xe3069283U);
}

TEST(CRC32C, MaskUnmaskAndCorruption) {
  std::string data = "forge-lsm checksum verification payload";
  uint32_t crc = crc32c::Value(data.data(), data.size());
  uint32_t masked = crc32c::Mask(crc);
  ASSERT_NE(masked, crc);
  ASSERT_EQ(crc32c::Unmask(masked), crc);

  // Bit flip anywhere must change the CRC.
  for (size_t i = 0; i < data.size(); i += 7) {
    std::string corrupted = data;
    corrupted[i] ^= 0x01;
    ASSERT_NE(crc32c::Value(corrupted.data(), corrupted.size()), crc);
  }
}

// -----------------------------------------------------------------------------
// bloom
// -----------------------------------------------------------------------------
TEST(Bloom, ZeroFalseNegativesAndLowFalsePositiveRate) {
  auto policy = NewBloomFilterPolicy(10);
  ASSERT_TRUE(policy != nullptr);
  ASSERT_TRUE(std::string_view(policy->Name()).find("Bloom") !=
                  std::string_view::npos ||
              std::string_view(policy->Name()).find("bloom") !=
                  std::string_view::npos);

  constexpr int kNumKeys = 10000;
  std::vector<std::string> owned_keys;
  std::vector<std::string_view> views;
  owned_keys.reserve(kNumKeys);
  views.reserve(kNumKeys);
  for (int i = 0; i < kNumKeys; ++i) {
    owned_keys.push_back("key_" + std::to_string(i));
    views.push_back(owned_keys.back());
  }

  std::string filter;
  policy->CreateFilter(views.data(), views.size(), &filter);
  ASSERT_FALSE(filter.empty());

  // Zero false negatives.
  for (const auto& k : owned_keys) {
    ASSERT_TRUE(policy->KeyMayMatch(k, filter));
  }

  // False positive rate at 10 bits/key should be well below 2% (~1%).
  int false_positives = 0;
  constexpr int kNumQueries = 10000;
  for (int i = 0; i < kNumQueries; ++i) {
    std::string probe = "missing_" + std::to_string(i);
    if (policy->KeyMayMatch(probe, filter)) {
      ++false_positives;
    }
  }
  double fp_rate = static_cast<double>(false_positives) / kNumQueries;
  ASSERT_LT(fp_rate, 0.02);

  // Empty filter never matches.
  std::string empty_filter;
  policy->CreateFilter(nullptr, 0, &empty_filter);
  ASSERT_FALSE(policy->KeyMayMatch("anything", empty_filter));
}

// -----------------------------------------------------------------------------
// cache
// -----------------------------------------------------------------------------
namespace {

struct CacheTrack {
  std::atomic<int> deleted{0};
};

using CacheEntry = std::pair<int, CacheTrack*>;

void TrackDeleter(std::string_view /*key*/, void* value) {
  auto* p = static_cast<CacheEntry*>(value);
  p->second->deleted.fetch_add(1, std::memory_order_relaxed);
  delete p;
}

}  // namespace

TEST(Cache, EvictionPinningOverwriteAndErase) {
  CacheTrack tracker;
  auto cache = NewLRUCache(1600);

  auto make_val = [&](int v) { return new CacheEntry(v, &tracker); };
  auto get_val = [&](Cache::Handle* h) {
    return static_cast<CacheEntry*>(cache->Value(h))->first;
  };

  auto* h1 = cache->Insert("k1", make_val(1), 100, TrackDeleter);
  ASSERT_EQ(get_val(h1), 1);
  ASSERT_EQ(cache->TotalCharge(), 100U);

  auto* h1_lookup = cache->Lookup("k1");
  ASSERT_TRUE(h1_lookup != nullptr);
  ASSERT_EQ(get_val(h1_lookup), 1);
  cache->Release(h1_lookup);

  // Overwrite keeps old handle valid until released.
  auto* h1_new = cache->Insert("k1", make_val(2), 120, TrackDeleter);
  ASSERT_EQ(get_val(h1), 1);
  ASSERT_EQ(get_val(h1_new), 2);
  cache->Release(h1);
  ASSERT_EQ(tracker.deleted.load(), 1);
  ASSERT_EQ(cache->TotalCharge(), 120U);

  // Erase removes from lookup but keeps pinned handle alive until Release().
  cache->Erase("k1");
  ASSERT_TRUE(cache->Lookup("k1") == nullptr);
  ASSERT_EQ(tracker.deleted.load(), 1);
  cache->Release(h1_new);
  ASSERT_EQ(tracker.deleted.load(), 2);
  ASSERT_EQ(cache->TotalCharge(), 0U);

  // Fill beyond capacity and verify LRU eviction keeps TotalCharge bounded.
  std::vector<Cache::Handle*> pinned;
  auto* pinned_h = cache->Insert("pinned", make_val(999), 50, TrackDeleter);
  pinned.push_back(pinned_h);
  for (int i = 0; i < 200; ++i) {
    std::string key = "evict_" + std::to_string(i);
    auto* h = cache->Insert(key, make_val(i), 50, TrackDeleter);
    cache->Release(h);
  }
  ASSERT_LE(cache->TotalCharge(), 1600U);
  // Pinned entry must still be valid.
  ASSERT_EQ(get_val(pinned_h), 999);
  for (auto* h : pinned) cache->Release(h);

  cache->Prune();
  ASSERT_EQ(cache->TotalCharge(), 0U);
  ASSERT_EQ(tracker.deleted.load(), 203);
}

TEST(Cache, ConcurrentInsertAndLookup) {
  auto cache = NewLRUCache(1024 * 1024);
  std::atomic<int> deleted{0};
  auto deleter = [](std::string_view, void* v) {
    auto* cnt = static_cast<std::atomic<int>*>(v);
    cnt->fetch_add(1, std::memory_order_relaxed);
  };

  constexpr int kThreads = 4;
  constexpr int kOpsPerThread = 2000;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < kOpsPerThread; ++i) {
        std::string key = "t" + std::to_string(t) + "_k" + std::to_string(i);
        auto* h = cache->Insert(key, &deleted, 64, deleter);
        ASSERT_TRUE(h != nullptr);
        cache->Release(h);

        if (i > 0) {
          std::string prev =
              "t" + std::to_string(t) + "_k" + std::to_string(i - 1);
          auto* lh = cache->Lookup(prev);
          if (lh != nullptr) {
            cache->Release(lh);
          }
        }
      }
    });
  }
  for (auto& th : threads) th.join();
  cache->Prune();
  ASSERT_EQ(cache->TotalCharge(), 0U);
  ASSERT_EQ(deleted.load(), kThreads * kOpsPerThread);
}

// -----------------------------------------------------------------------------
// arena
// -----------------------------------------------------------------------------
TEST(Arena, AlignmentMultiBlockAndAccounting) {
  Arena arena;
  ASSERT_EQ(arena.MemoryUsage(), 0U);

  const size_t align = alignof(void*);
  for (size_t sz : {1UL, 3UL, 7UL, 8UL, 13UL, 64UL, 1025UL, 4097UL, 16384UL}) {
    char* p = arena.AllocateAligned(sz);
    ASSERT_TRUE(p != nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(p) % align, 0U);
    std::memset(p, 0xAB, sz);
  }
  ASSERT_GT(arena.MemoryUsage(), 20000U);

  size_t before = arena.MemoryUsage();
  for (int i = 0; i < 1000; ++i) {
    char* p = arena.Allocate(16);
    ASSERT_TRUE(p != nullptr);
    std::memset(p, i & 0xFF, 16);
  }
  ASSERT_GE(arena.MemoryUsage(), before);
}

// -----------------------------------------------------------------------------
// internal_key
// -----------------------------------------------------------------------------
TEST(InternalKey, RoundTripAndComparatorOrdering) {
  const std::vector<ParsedInternalKey> keys = {
      {"", 0, ValueType::kDeletion},
      {"", kMaxSequenceNumber, ValueType::kValue},
      {"alpha", 42, ValueType::kValue},
      {"alpha", 42, ValueType::kDeletion},
      {"beta", 1000000ULL, ValueType::kValue},
  };

  for (const auto& k : keys) {
    std::string enc;
    AppendInternalKey(&enc, k);
    ParsedInternalKey dec;
    ASSERT_TRUE(ParseInternalKey(enc, &dec));
    ASSERT_EQ(dec.user_key, k.user_key);
    ASSERT_EQ(dec.sequence, k.sequence);
    ASSERT_EQ(static_cast<int>(dec.type), static_cast<int>(k.type));
    ASSERT_EQ(ExtractUserKey(enc), k.user_key);
  }

  // Ordering: user_key asc, sequence desc, type desc.
  InternalKeyComparator cmp;
  InternalKey a_s10_val("a", 10, ValueType::kValue);
  InternalKey a_s10_del("a", 10, ValueType::kDeletion);
  InternalKey a_s5_val("a", 5, ValueType::kValue);
  InternalKey b_s100_val("b", 100, ValueType::kValue);

  ASSERT_LT(cmp.Compare(a_s10_val, a_s10_del), 0);
  ASSERT_LT(cmp.Compare(a_s10_del, a_s5_val), 0);
  ASSERT_LT(cmp.Compare(a_s5_val, b_s100_val), 0);
  ASSERT_EQ(cmp.Compare(a_s10_val, a_s10_val), 0);
  ASSERT_GT(cmp.Compare(b_s100_val, a_s10_val), 0);

  // LookupKey round-trip.
  LookupKey lk("hello", 77);
  ASSERT_EQ(lk.user_key(), std::string_view("hello"));
  ParsedInternalKey parsed_lk;
  ASSERT_TRUE(ParseInternalKey(lk.internal_key(), &parsed_lk));
  ASSERT_EQ(parsed_lk.user_key, std::string_view("hello"));
  ASSERT_EQ(parsed_lk.sequence, 77U);
  ASSERT_EQ(static_cast<int>(parsed_lk.type),
            static_cast<int>(kValueTypeForSeek));
}

// -----------------------------------------------------------------------------
// write_batch
// -----------------------------------------------------------------------------
namespace {

struct RecordingHandler : public WriteBatch::Handler {
  std::vector<std::string> ops;
  void Put(std::string_view key, std::string_view value) override {
    ops.push_back("Put(" + std::string(key) + "," + std::string(value) + ")");
  }
  void Delete(std::string_view key) override {
    ops.push_back("Del(" + std::string(key) + ")");
  }
};

}  // namespace

TEST(WriteBatch, OperationsAndContentsRoundTrip) {
  WriteBatch wb;
  ASSERT_EQ(wb.Count(), 0U);
  ASSERT_EQ(wb.ApproximateSize(), WriteBatch::kHeaderSize);

  wb.SetSequence(12345);
  wb.Put("k1", "v1");
  wb.Put("k2", "value2");
  wb.Delete("k1");
  ASSERT_EQ(wb.Count(), 3U);
  ASSERT_EQ(wb.Sequence(), 12345U);
  ASSERT_GT(wb.ApproximateSize(), WriteBatch::kHeaderSize);

  RecordingHandler h;
  ASSERT_OK(wb.Iterate(&h));
  ASSERT_EQ(h.ops.size(), 3U);
  ASSERT_EQ(h.ops[0], "Put(k1,v1)");
  ASSERT_EQ(h.ops[1], "Put(k2,value2)");
  ASSERT_EQ(h.ops[2], "Del(k1)");

  // SetContents round-trip.
  WriteBatch wb2;
  wb2.SetContents(wb.Contents());
  ASSERT_EQ(wb2.Count(), 3U);
  ASSERT_EQ(wb2.Sequence(), 12345U);
  RecordingHandler h2;
  ASSERT_OK(wb2.Iterate(&h2));
  ASSERT_EQ(h2.ops.size(), 3U);
  ASSERT_EQ(h2.ops[0], h.ops[0]);
  ASSERT_EQ(h2.ops[1], h.ops[1]);
  ASSERT_EQ(h2.ops[2], h.ops[2]);

  // Append & Clear.
  WriteBatch extra;
  extra.Put("k3", "v3");
  wb2.Append(extra);
  ASSERT_EQ(wb2.Count(), 4U);

  wb2.Clear();
  ASSERT_EQ(wb2.Count(), 0U);
  RecordingHandler h3;
  ASSERT_OK(wb2.Iterate(&h3));
  ASSERT_TRUE(h3.ops.empty());
}

FORGE_TEST_MAIN()
