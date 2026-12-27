#ifndef FORGE_UTIL_INTERNAL_KEY_H_
#define FORGE_UTIL_INTERNAL_KEY_H_

#include <cassert>
#include <cstdint>
#include <string>
#include <string_view>

namespace forge {

/// Mutation type encoded in the lowest byte of the internal key trailer.
enum class ValueType : uint8_t {
  kDeletion = 0x0,
  kValue = 0x1,
};

/// Monotonically increasing 56-bit sequence number.
using SequenceNumber = uint64_t;

/// Maximum value representable in 56 bits.
static constexpr SequenceNumber kMaxSequenceNumber = (1ULL << 56) - 1;

/// Tag value used for Seek() when looking up the latest version of a key.
static constexpr ValueType kValueTypeForSeek = ValueType::kValue;

/// Packs a 56-bit sequence number and 8-bit ValueType into a 64-bit tag.
inline uint64_t PackSequenceAndType(uint64_t seq, ValueType t) {
  assert(seq <= kMaxSequenceNumber);
  return (seq << 8) | static_cast<uint64_t>(t);
}

/// Decoded components of an encoded internal key.
struct ParsedInternalKey {
  std::string_view user_key;
  SequenceNumber sequence = 0;
  ValueType type = ValueType::kValue;

  ParsedInternalKey() = default;
  ParsedInternalKey(std::string_view u, SequenceNumber s, ValueType t)
      : user_key(u), sequence(s), type(t) {}

  std::string DebugString() const;
};

/// Appends the encoded form of `key` to `*result`.
void AppendInternalKey(std::string* result, const ParsedInternalKey& key);

/// Parses an encoded internal key into `*result`. Returns false if malformed.
bool ParseInternalKey(std::string_view internal_key, ParsedInternalKey* result);

/// Extracts the user key portion from an encoded internal key.
inline std::string_view ExtractUserKey(std::string_view internal_key) {
  assert(internal_key.size() >= 8);
  return std::string_view(internal_key.data(), internal_key.size() - 8);
}

/// Comparator ordering internal keys by:
///   1. increasing user key (bytewise lexicographical)
///   2. decreasing sequence number
///   3. decreasing value type
class InternalKeyComparator {
 public:
  InternalKeyComparator() = default;

  const char* Name() const { return "forge.InternalKeyComparator"; }

  int Compare(std::string_view a, std::string_view b) const;
  int Compare(const class InternalKey& a, const class InternalKey& b) const;

  void FindShortestSeparator(std::string* start, std::string_view limit) const;
  void FindShortSuccessor(std::string* key) const;
};

/// Owning wrapper around an encoded internal key string.
class InternalKey {
 public:
  InternalKey() = default;
  InternalKey(std::string_view user_key, SequenceNumber s, ValueType t) {
    AppendInternalKey(&rep_, ParsedInternalKey(user_key, s, t));
  }

  bool DecodeFrom(std::string_view s) {
    rep_.assign(s.data(), s.size());
    return !rep_.empty();
  }

  std::string_view Encode() const {
    assert(!rep_.empty());
    return rep_;
  }

  std::string_view user_key() const { return ExtractUserKey(rep_); }

  void SetFrom(const ParsedInternalKey& p) {
    rep_.clear();
    AppendInternalKey(&rep_, p);
  }

  void Clear() { rep_.clear(); }

  std::string DebugString() const;

 private:
  std::string rep_;
};

/// Helper that formats a user key + sequence number as a memtable lookup key:
///   varint32(internal_key_size) | user_key | fixed64(PackSequenceAndType)
class LookupKey {
 public:
  LookupKey(std::string_view user_key, SequenceNumber sequence);
  ~LookupKey();

  LookupKey(const LookupKey&) = delete;
  LookupKey& operator=(const LookupKey&) = delete;

  /// Key suitable for lookup in a SkipList MemTable (includes length prefix).
  std::string_view memtable_key() const {
    return std::string_view(start_, static_cast<size_t>(end_ - start_));
  }

  /// Key suitable for lookup in SSTables / InternalKeyComparator.
  std::string_view internal_key() const {
    return std::string_view(kstart_, static_cast<size_t>(end_ - kstart_));
  }

  /// Raw user key.
  std::string_view user_key() const {
    return std::string_view(kstart_, static_cast<size_t>(end_ - kstart_ - 8));
  }

 private:
  const char* start_;
  const char* kstart_;
  const char* end_;
  char space_[200];  // Stack buffer avoids heap allocation for short keys.
};

}  // namespace forge

#endif  // FORGE_UTIL_INTERNAL_KEY_H_
