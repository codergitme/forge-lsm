#include "engine/version_edit.h"

#include <sstream>

#include "engine/version_set.h"
#include "util/coding.h"

namespace forge {

namespace {

enum Tag : uint32_t {
  kComparator = 1,
  kLogNumber = 2,
  kNextFileNumber = 3,
  kLastSequence = 4,
  kCompactPointer = 5,
  kDeletedFile = 6,
  kNewFile = 7,
  // 8 was used for large value refs in early designs.
  kPrevLogNumber = 9,
};

bool GetInternalKey(std::string_view* input, InternalKey* dst) {
  std::string_view str;
  if (GetLengthPrefixedString(input, &str)) {
    return dst->DecodeFrom(str);
  }
  return false;
}

bool GetLevel(std::string_view* input, int* level) {
  uint32_t v = 0;
  if (GetVarint32(input, &v) && v < static_cast<uint32_t>(config::kNumLevels)) {
    *level = static_cast<int>(v);
    return true;
  }
  return false;
}

}  // namespace

void VersionEdit::Clear() {
  comparator_.clear();
  log_number_ = 0;
  prev_log_number_ = 0;
  next_file_number_ = 0;
  last_sequence_ = 0;
  has_comparator_ = false;
  has_log_number_ = false;
  has_prev_log_number_ = false;
  has_next_file_number_ = false;
  has_last_sequence_ = false;
  compact_pointers_.clear();
  deleted_files_.clear();
  new_files_.clear();
}

void VersionEdit::EncodeTo(std::string* dst) const {
  if (has_comparator_) {
    PutVarint32(dst, kComparator);
    PutLengthPrefixedString(dst, comparator_);
  }
  if (has_log_number_) {
    PutVarint32(dst, kLogNumber);
    PutVarint64(dst, log_number_);
  }
  if (has_prev_log_number_) {
    PutVarint32(dst, kPrevLogNumber);
    PutVarint64(dst, prev_log_number_);
  }
  if (has_next_file_number_) {
    PutVarint32(dst, kNextFileNumber);
    PutVarint64(dst, next_file_number_);
  }
  if (has_last_sequence_) {
    PutVarint32(dst, kLastSequence);
    PutVarint64(dst, last_sequence_);
  }

  for (const auto& [level, key] : compact_pointers_) {
    PutVarint32(dst, kCompactPointer);
    PutVarint32(dst, static_cast<uint32_t>(level));
    PutLengthPrefixedString(dst, key.Encode());
  }

  for (const auto& [level, file] : deleted_files_) {
    PutVarint32(dst, kDeletedFile);
    PutVarint32(dst, static_cast<uint32_t>(level));
    PutVarint64(dst, file);
  }

  for (const auto& [level, f] : new_files_) {
    PutVarint32(dst, kNewFile);
    PutVarint32(dst, static_cast<uint32_t>(level));
    PutVarint64(dst, f.number);
    PutVarint64(dst, f.file_size);
    PutLengthPrefixedString(dst, f.smallest.Encode());
    PutLengthPrefixedString(dst, f.largest.Encode());
  }
}

Status VersionEdit::DecodeFrom(std::string_view src) {
  Clear();
  std::string_view input = src;
  const char* msg = nullptr;
  uint32_t tag = 0;

  int level = 0;
  uint64_t number = 0;
  FileMetaData f;
  std::string_view str;
  InternalKey key;

  while (msg == nullptr && GetVarint32(&input, &tag)) {
    switch (tag) {
      case kComparator:
        if (GetLengthPrefixedString(&input, &str)) {
          comparator_.assign(str.data(), str.size());
          has_comparator_ = true;
        } else {
          msg = "comparator name";
        }
        break;

      case kLogNumber:
        if (GetVarint64(&input, &log_number_)) {
          has_log_number_ = true;
        } else {
          msg = "log number";
        }
        break;

      case kPrevLogNumber:
        if (GetVarint64(&input, &prev_log_number_)) {
          has_prev_log_number_ = true;
        } else {
          msg = "previous log number";
        }
        break;

      case kNextFileNumber:
        if (GetVarint64(&input, &next_file_number_)) {
          has_next_file_number_ = true;
        } else {
          msg = "next file number";
        }
        break;

      case kLastSequence:
        if (GetVarint64(&input, &last_sequence_)) {
          has_last_sequence_ = true;
        } else {
          msg = "last sequence number";
        }
        break;

      case kCompactPointer:
        if (GetLevel(&input, &level) && GetInternalKey(&input, &key)) {
          compact_pointers_.emplace_back(level, key);
        } else {
          msg = "compaction pointer";
        }
        break;

      case kDeletedFile:
        if (GetLevel(&input, &level) && GetVarint64(&input, &number)) {
          deleted_files_.emplace(level, number);
        } else {
          msg = "deleted file";
        }
        break;

      case kNewFile:
        if (GetLevel(&input, &level) && GetVarint64(&input, &f.number) &&
            GetVarint64(&input, &f.file_size) &&
            GetInternalKey(&input, &f.smallest) &&
            GetInternalKey(&input, &f.largest)) {
          new_files_.emplace_back(level, f);
        } else {
          msg = "new-file entry";
        }
        break;

      default:
        msg = "unknown tag";
        break;
    }
  }

  if (msg == nullptr && !input.empty()) {
    msg = "invalid tag";
  }

  if (msg != nullptr) {
    return Status::Corruption("VersionEdit", msg);
  }
  return Status::OK();
}

std::string VersionEdit::DebugString() const {
  std::ostringstream oss;
  oss << "VersionEdit {";
  if (has_comparator_) {
    oss << "\n  Comparator: " << comparator_;
  }
  if (has_log_number_) {
    oss << "\n  LogNumber: " << log_number_;
  }
  if (has_prev_log_number_) {
    oss << "\n  PrevLogNumber: " << prev_log_number_;
  }
  if (has_next_file_number_) {
    oss << "\n  NextFile: " << next_file_number_;
  }
  if (has_last_sequence_) {
    oss << "\n  LastSeq: " << last_sequence_;
  }
  for (const auto& [level, key] : compact_pointers_) {
    oss << "\n  CompactPointer: " << level << " " << key.DebugString();
  }
  for (const auto& [level, file] : deleted_files_) {
    oss << "\n  RemoveFile: " << level << " " << file;
  }
  for (const auto& [level, f] : new_files_) {
    oss << "\n  AddFile: " << level << " " << f.number << " " << f.file_size
        << " " << f.smallest.DebugString() << " .. " << f.largest.DebugString();
  }
  oss << "\n}\n";
  return oss.str();
}

}  // namespace forge
