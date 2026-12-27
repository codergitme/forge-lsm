#include "util/internal_key.h"

#include <cstring>
#include <sstream>

#include "util/coding.h"

namespace forge {

namespace {

inline int CompareBytewise(std::string_view a, std::string_view b) {
  const int r = a.compare(b);
  if (r < 0) return -1;
  if (r > 0) return 1;
  return 0;
}

}  // namespace

void AppendInternalKey(std::string* result, const ParsedInternalKey& key) {
  result->append(key.user_key.data(), key.user_key.size());
  PutFixed64(result, PackSequenceAndType(key.sequence, key.type));
}

bool ParseInternalKey(std::string_view internal_key,
                      ParsedInternalKey* result) {
  const size_t n = internal_key.size();
  if (n < 8) return false;
  uint64_t num = DecodeFixed64(internal_key.data() + n - 8);
  uint8_t c = static_cast<uint8_t>(num & 0xffU);
  if (c > static_cast<uint8_t>(ValueType::kValue)) {
    return false;
  }
  result->sequence = num >> 8;
  result->type = static_cast<ValueType>(c);
  result->user_key = std::string_view(internal_key.data(), n - 8);
  return true;
}

std::string ParsedInternalKey::DebugString() const {
  std::ostringstream ss;
  ss << '\'' << user_key << "' @ " << sequence << " : "
     << static_cast<int>(type);
  return ss.str();
}

std::string InternalKey::DebugString() const {
  ParsedInternalKey parsed;
  if (ParseInternalKey(rep_, &parsed)) {
    return parsed.DebugString();
  }
  std::ostringstream ss;
  ss << "(bad)" << rep_;
  return ss.str();
}

int InternalKeyComparator::Compare(std::string_view a,
                                   std::string_view b) const {
  // Increasing user key, then decreasing (sequence, type).
  int r = CompareBytewise(ExtractUserKey(a), ExtractUserKey(b));
  if (r == 0) {
    const uint64_t anum = DecodeFixed64(a.data() + a.size() - 8);
    const uint64_t bnum = DecodeFixed64(b.data() + b.size() - 8);
    if (anum > bnum) {
      r = -1;
    } else if (anum < bnum) {
      r = 1;
    }
  }
  return r;
}

int InternalKeyComparator::Compare(const InternalKey& a,
                                   const InternalKey& b) const {
  return Compare(a.Encode(), b.Encode());
}

void InternalKeyComparator::FindShortestSeparator(
    std::string* start, std::string_view limit) const {
  std::string_view user_start = ExtractUserKey(*start);
  std::string_view user_limit = ExtractUserKey(limit);
  std::string tmp(user_start);

  // Bytewise FindShortestSeparator on user key.
  const size_t min_length = std::min(tmp.size(), user_limit.size());
  size_t diff_index = 0;
  while (diff_index < min_length && tmp[diff_index] == user_limit[diff_index]) {
    diff_index++;
  }
  if (diff_index < min_length) {
    const uint8_t diff_byte = static_cast<uint8_t>(tmp[diff_index]);
    if (diff_byte < static_cast<uint8_t>(0xff) &&
        diff_byte + 1 < static_cast<uint8_t>(user_limit[diff_index])) {
      tmp[diff_index] = static_cast<char>(diff_byte + 1);
      tmp.resize(diff_index + 1);
    }
  }

  if (tmp.size() < user_start.size() && CompareBytewise(user_start, tmp) < 0) {
    // Logically larger than start (and smaller than limit).
    PutFixed64(&tmp, PackSequenceAndType(kMaxSequenceNumber, kValueTypeForSeek));
    assert(Compare(*start, tmp) < 0);
    assert(Compare(tmp, limit) < 0);
    start->swap(tmp);
  }
}

void InternalKeyComparator::FindShortSuccessor(std::string* key) const {
  std::string_view user_key = ExtractUserKey(*key);
  std::string tmp(user_key);

  for (size_t i = 0; i < tmp.size(); ++i) {
    const uint8_t byte = static_cast<uint8_t>(tmp[i]);
    if (byte != static_cast<uint8_t>(0xff)) {
      tmp[i] = static_cast<char>(byte + 1);
      tmp.resize(i + 1);
      break;
    }
  }

  if (tmp.size() < user_key.size() && CompareBytewise(user_key, tmp) < 0) {
    PutFixed64(&tmp, PackSequenceAndType(kMaxSequenceNumber, kValueTypeForSeek));
    assert(Compare(*key, tmp) < 0);
    key->swap(tmp);
  }
}

LookupKey::LookupKey(std::string_view user_key, SequenceNumber sequence) {
  const size_t usize = user_key.size();
  const size_t needed = usize + 13;  // Max 5-byte varint + user_key + 8-byte tag.
  char* dst = nullptr;
  if (needed <= sizeof(space_)) {
    dst = space_;
  } else {
    dst = new char[needed];
  }
  start_ = dst;
  dst = EncodeVarint32(dst, static_cast<uint32_t>(usize + 8));
  kstart_ = dst;
  if (usize > 0) {
    std::memcpy(dst, user_key.data(), usize);
  }
  dst += usize;
  EncodeFixed64(dst, PackSequenceAndType(sequence, kValueTypeForSeek));
  dst += 8;
  end_ = dst;
}

LookupKey::~LookupKey() {
  if (start_ != space_) {
    delete[] start_;
  }
}

}  // namespace forge
