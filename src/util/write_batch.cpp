#include "forge/write_batch.h"

#include <cassert>

#include "util/coding.h"
#include "util/internal_key.h"

namespace forge {

WriteBatch::WriteBatch() { Clear(); }

void WriteBatch::Clear() {
  rep_.clear();
  rep_.resize(kHeaderSize, 0);
}

size_t WriteBatch::ApproximateSize() const noexcept { return rep_.size(); }

uint32_t WriteBatch::Count() const noexcept {
  assert(rep_.size() >= kHeaderSize);
  return DecodeFixed32(rep_.data() + 8);
}

void WriteBatch::SetCount(uint32_t count) noexcept {
  assert(rep_.size() >= kHeaderSize);
  EncodeFixed32(rep_.data() + 8, count);
}

uint64_t WriteBatch::Sequence() const noexcept {
  assert(rep_.size() >= kHeaderSize);
  return DecodeFixed64(rep_.data());
}

void WriteBatch::SetSequence(uint64_t seq) noexcept {
  assert(rep_.size() >= kHeaderSize);
  EncodeFixed64(rep_.data(), seq);
}

void WriteBatch::SetContents(std::string_view contents) {
  assert(contents.size() >= kHeaderSize);
  rep_.assign(contents.data(), contents.size());
}

void WriteBatch::Put(std::string_view key, std::string_view value) {
  SetCount(Count() + 1);
  rep_.push_back(static_cast<char>(ValueType::kValue));
  PutLengthPrefixedString(&rep_, key);
  PutLengthPrefixedString(&rep_, value);
}

void WriteBatch::Delete(std::string_view key) {
  SetCount(Count() + 1);
  rep_.push_back(static_cast<char>(ValueType::kDeletion));
  PutLengthPrefixedString(&rep_, key);
}

void WriteBatch::Append(const WriteBatch& source) {
  assert(source.rep_.size() >= kHeaderSize);
  SetCount(Count() + source.Count());
  rep_.append(source.rep_.data() + kHeaderSize,
              source.rep_.size() - kHeaderSize);
}

Status WriteBatch::Iterate(Handler* handler) const {
  std::string_view input(rep_);
  if (input.size() < kHeaderSize) {
    return Status::Corruption("malformed WriteBatch (too small)");
  }

  input.remove_prefix(kHeaderSize);
  std::string_view key;
  std::string_view value;
  uint32_t found = 0;

  while (!input.empty()) {
    ++found;
    const char tag = input[0];
    input.remove_prefix(1);
    switch (static_cast<ValueType>(tag)) {
      case ValueType::kValue:
        if (GetLengthPrefixedString(&input, &key) &&
            GetLengthPrefixedString(&input, &value)) {
          handler->Put(key, value);
        } else {
          return Status::Corruption("bad WriteBatch Put");
        }
        break;
      case ValueType::kDeletion:
        if (GetLengthPrefixedString(&input, &key)) {
          handler->Delete(key);
        } else {
          return Status::Corruption("bad WriteBatch Delete");
        }
        break;
      default:
        return Status::Corruption("unknown WriteBatch tag");
    }
  }

  if (found != Count()) {
    return Status::Corruption("WriteBatch has wrong count");
  }
  return Status::OK();
}

}  // namespace forge
