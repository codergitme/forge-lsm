#ifndef FORGE_ENGINE_VERSION_EDIT_H_
#define FORGE_ENGINE_VERSION_EDIT_H_

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "forge/status.h"
#include "util/internal_key.h"

namespace forge {

class VersionSet;

/// Metadata describing a single immutable SSTable file.
struct FileMetaData {
  int refs = 0;
  int allowed_seeks = 1 << 30;  // Seeks allowed until compaction trigger.
  uint64_t number = 0;
  uint64_t file_size = 0;
  InternalKey smallest;  // Smallest internal key served by table.
  InternalKey largest;   // Largest internal key served by table.
};

/// Atomic delta applied to a Version and persisted to the MANIFEST log.
class VersionEdit {
 public:
  VersionEdit() { Clear(); }
  ~VersionEdit() = default;

  void Clear();

  void SetComparatorName(std::string_view name) {
    has_comparator_ = true;
    comparator_.assign(name.data(), name.size());
  }
  void SetLogNumber(uint64_t num) {
    has_log_number_ = true;
    log_number_ = num;
  }
  void SetPrevLogNumber(uint64_t num) {
    has_prev_log_number_ = true;
    prev_log_number_ = num;
  }
  void SetNextFile(uint64_t num) {
    has_next_file_number_ = true;
    next_file_number_ = num;
  }
  void SetLastSequence(SequenceNumber seq) {
    has_last_sequence_ = true;
    last_sequence_ = seq;
  }
  void SetCompactPointer(int level, const InternalKey& key) {
    compact_pointers_.emplace_back(level, key);
  }

  /// Adds a newly created SSTable file to `level`.
  void AddFile(int level, uint64_t file, uint64_t file_size,
               const InternalKey& smallest, const InternalKey& largest) {
    FileMetaData f;
    f.number = file;
    f.file_size = file_size;
    f.smallest = smallest;
    f.largest = largest;
    new_files_.emplace_back(level, std::move(f));
  }

  /// Marks an existing SSTable file as deleted from `level`.
  void RemoveFile(int level, uint64_t file) {
    deleted_files_.emplace(level, file);
  }

  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(std::string_view src);

  std::string DebugString() const;

 private:
  friend class VersionSet;

  using DeletedFileSet = std::set<std::pair<int, uint64_t>>;

  std::string comparator_;
  uint64_t log_number_ = 0;
  uint64_t prev_log_number_ = 0;
  uint64_t next_file_number_ = 0;
  SequenceNumber last_sequence_ = 0;
  bool has_comparator_ = false;
  bool has_log_number_ = false;
  bool has_prev_log_number_ = false;
  bool has_next_file_number_ = false;
  bool has_last_sequence_ = false;

  std::vector<std::pair<int, InternalKey>> compact_pointers_;
  DeletedFileSet deleted_files_;
  std::vector<std::pair<int, FileMetaData>> new_files_;
};

}  // namespace forge

#endif  // FORGE_ENGINE_VERSION_EDIT_H_
