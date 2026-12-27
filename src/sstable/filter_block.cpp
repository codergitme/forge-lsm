#include "sstable/filter_block.h"

#include <cassert>

#include "forge/filter_policy.h"
#include "util/coding.h"

namespace forge {

namespace {

// Generate a new filter every 2 KiB of data.
static constexpr size_t kFilterBaseLg = 11;
static constexpr size_t kFilterBase = 1 << kFilterBaseLg;

}  // namespace

FilterBlockBuilder::FilterBlockBuilder(const FilterPolicy* policy)
    : policy_(policy) {}

void FilterBlockBuilder::StartBlock(uint64_t block_offset) {
  const uint64_t filter_index = block_offset / kFilterBase;
  assert(filter_index >= filter_offsets_.size());
  while (filter_index > filter_offsets_.size()) {
    GenerateFilter();
  }
}

void FilterBlockBuilder::AddKey(std::string_view key) {
  start_.push_back(keys_.size());
  keys_.append(key.data(), key.size());
}

std::string_view FilterBlockBuilder::Finish() {
  if (!start_.empty()) {
    GenerateFilter();
  }

  const uint32_t array_offset = static_cast<uint32_t>(result_.size());
  for (uint32_t offset : filter_offsets_) {
    PutFixed32(&result_, offset);
  }
  PutFixed32(&result_, array_offset);
  result_.push_back(static_cast<char>(kFilterBaseLg));
  return result_;
}

void FilterBlockBuilder::GenerateFilter() {
  const size_t num_keys = start_.size();
  if (num_keys == 0) {
    // Fast path when no keys were added for this filter interval.
    filter_offsets_.push_back(static_cast<uint32_t>(result_.size()));
    return;
  }

  // Sentinel makes computing the length of the last key uniform.
  start_.push_back(keys_.size());
  tmp_keys_.resize(num_keys);
  for (size_t i = 0; i < num_keys; ++i) {
    const char* base = keys_.data() + start_[i];
    const size_t length = start_[i + 1] - start_[i];
    tmp_keys_[i] = std::string_view(base, length);
  }

  filter_offsets_.push_back(static_cast<uint32_t>(result_.size()));
  policy_->CreateFilter(tmp_keys_.data(), num_keys, &result_);

  tmp_keys_.clear();
  keys_.clear();
  start_.clear();
}

FilterBlockReader::FilterBlockReader(const FilterPolicy* policy,
                                     std::string_view contents)
    : policy_(policy) {
  const size_t n = contents.size();
  if (n < 5) return;  // 1 byte base_lg + 4 bytes array_offset.
  base_lg_ = static_cast<uint8_t>(contents[n - 1]);
  const uint32_t last_word = DecodeFixed32(contents.data() + n - 5);
  if (last_word > n - 5) return;
  data_ = contents.data();
  offset_ = data_ + last_word;
  num_ = (n - 5 - last_word) / 4;
}

bool FilterBlockReader::KeyMayMatch(uint64_t block_offset,
                                    std::string_view key) {
  const uint64_t index = block_offset >> base_lg_;
  if (index < num_) {
    const uint32_t start = DecodeFixed32(offset_ + index * 4);
    const uint32_t limit = DecodeFixed32(offset_ + index * 4 + 4);
    if (start <= limit &&
        limit <= static_cast<size_t>(offset_ - data_)) {
      std::string_view filter(data_ + start, limit - start);
      return policy_->KeyMayMatch(key, filter);
    } else if (start == limit) {
      // Empty filter matches no keys.
      return false;
    }
  }
  return true;  // Treat errors / out-of-range as potential matches.
}

}  // namespace forge
