#include "forge/filter_policy.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "util/hash.h"

namespace forge {

namespace {

inline uint32_t BloomHash(std::string_view key) {
  return Hash(key.data(), key.size(), 0xbc9f1d34U);
}

class BloomFilterPolicy : public FilterPolicy {
 public:
  explicit BloomFilterPolicy(int bits_per_key) : bits_per_key_(bits_per_key) {
    // k = ln(2) * (m / n) ~= 0.69 * bits_per_key, rounded down and clamped.
    k_ = static_cast<size_t>(bits_per_key * 0.69);
    if (k_ < 1) k_ = 1;
    if (k_ > 30) k_ = 30;
  }

  const char* Name() const override { return "forge.BuiltinBloomFilter1"; }

  void CreateFilter(const std::string_view* keys, size_t n,
                    std::string* dst) const override {
    size_t bits = n * static_cast<size_t>(bits_per_key_);
    // Enforce a minimum filter size to avoid high false positive rates for
    // very small SSTables.
    if (bits < 64) bits = 64;

    const size_t bytes = (bits + 7) / 8;
    bits = bytes * 8;

    const size_t init_size = dst->size();
    dst->resize(init_size + bytes, 0);
    dst->push_back(static_cast<char>(k_));  // Store probe count at trailer byte.
    char* array = dst->data() + init_size;

    for (size_t i = 0; i < n; ++i) {
      // Double hashing (Kirsch-Mitzenmacher optimization).
      uint32_t h = BloomHash(keys[i]);
      const uint32_t delta = (h >> 17) | (h << 15);
      for (size_t j = 0; j < k_; ++j) {
        const uint32_t bitpos = h % static_cast<uint32_t>(bits);
        array[bitpos / 8] |= static_cast<char>(1U << (bitpos % 8));
        h += delta;
      }
    }
  }

  bool KeyMayMatch(std::string_view key,
                   std::string_view filter) const override {
    const size_t len = filter.size();
    if (len < 2) return false;

    const char* array = filter.data();
    const size_t bits = (len - 1) * 8;
    const size_t k = static_cast<uint8_t>(array[len - 1]);
    if (k > 30) {
      // Reserved for future encodings; assume match to preserve no false negatives.
      return true;
    }

    uint32_t h = BloomHash(key);
    const uint32_t delta = (h >> 17) | (h << 15);
    for (size_t j = 0; j < k; ++j) {
      const uint32_t bitpos = h % static_cast<uint32_t>(bits);
      if ((array[bitpos / 8] & (1U << (bitpos % 8))) == 0) {
        return false;
      }
      h += delta;
    }
    return true;
  }

 private:
  int bits_per_key_;
  size_t k_;
};

}  // namespace

std::shared_ptr<const FilterPolicy> NewBloomFilterPolicy(int bits_per_key) {
  return std::make_shared<BloomFilterPolicy>(bits_per_key);
}

}  // namespace forge
