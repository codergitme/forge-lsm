#ifndef FORGE_ENGINE_VERSION_SET_H_
#define FORGE_ENGINE_VERSION_SET_H_

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "engine/version_edit.h"
#include "forge/options.h"
#include "forge/status.h"
#include "util/internal_key.h"

namespace forge {

namespace config {
inline constexpr int kNumLevels = 7;
inline constexpr int kL0_CompactionTrigger = 4;
inline constexpr int kL0_SlowdownWritesTrigger = 8;
inline constexpr int kL0_StopWritesTrigger = 12;
inline constexpr int kMaxMemCompactLevel = 2;
inline constexpr int kReadBytesPeriod = 1048576;
}  // namespace config

namespace wal {
class Writer;
}  // namespace wal

class Compaction;
class Iterator;
class TableCache;
class Version;
class VersionSet;
class WritableFile;

/// Finds the smallest index in `files` whose largest key is >= `key`.
/// Returns `files.size()` if no such file exists.
int FindFile(const InternalKeyComparator& icmp,
             const std::vector<FileMetaData*>& files, std::string_view key);

/// Returns true if some file in `files` overlaps the user key range
/// `[smallest_user_key, largest_user_key]`.
bool SomeFileOverlapsRange(const InternalKeyComparator& icmp,
                           bool disjoint_sorted_files,
                           const std::vector<FileMetaData*>& files,
                           const std::string_view* smallest_user_key,
                           const std::string_view* largest_user_key);

/// Immutable, reference-counted snapshot of all SSTable files across levels.
class Version {
 public:
  struct GetStats {
    FileMetaData* seek_file = nullptr;
    int seek_file_level = -1;
  };

  /// Appends iterators that collectively yield the contents of this Version.
  void AddIterators(const ReadOptions& options,
                    std::vector<Iterator*>* iters);

  /// Looks up the value for `key`. If found, stores it in `*val` and returns
  /// OK; otherwise returns NotFound (or an I/O error).
  Status Get(const ReadOptions& options, const LookupKey& key, std::string* val,
             GetStats* stats);

  /// Updates seek statistics from a prior Get(). Returns true if a seek-based
  /// compaction should be scheduled.
  bool UpdateStats(const GetStats& stats);

  /// Records a byte read sample for read-triggered compaction.
  bool RecordReadSample(std::string_view key);

  void Ref();
  void Unref();

  /// Populates `*inputs` with all files at `level` overlapping `[begin, end]`.
  void GetOverlappingInputs(int level, const InternalKey* begin,
                            const InternalKey* end,
                            std::vector<FileMetaData*>* inputs);

  /// Returns true if any file at `level` overlaps `[smallest, largest]`.
  bool OverlapInLevel(int level, const std::string_view* smallest_user_key,
                      const std::string_view* largest_user_key);

  /// Chooses the deepest level (up to kMaxMemCompactLevel) for a flushed
  /// memtable covering `[smallest_user_key, largest_user_key]`.
  int PickLevelForMemTableOutput(std::string_view smallest_user_key,
                                 std::string_view largest_user_key);

  int NumFiles(int level) const {
    return static_cast<int>(files_[level].size());
  }

  std::string DebugString() const;

 private:
  friend class Compaction;
  friend class VersionSet;

  class LevelFileNumIterator;

  explicit Version(VersionSet* vset) : vset_(vset) {}
  ~Version();

  Version(const Version&) = delete;
  Version& operator=(const Version&) = delete;

  void ForEachOverlapping(std::string_view user_key,
                          std::string_view internal_key, void* arg,
                          bool (*func)(void*, int, FileMetaData*));

  VersionSet* vset_;
  Version* next_ = this;
  Version* prev_ = this;
  int refs_ = 0;

  // List of files per level.
  std::vector<FileMetaData*> files_[config::kNumLevels];

  // Next file to compact based on seek stats.
  FileMetaData* file_to_compact_ = nullptr;
  int file_to_compact_level_ = -1;

  // Level that should be compacted next and its compaction score.
  double compaction_score_ = -1.0;
  int compaction_level_ = -1;
};

/// Encapsulates information about a single leveled compaction task.
class Compaction {
 public:
  ~Compaction();

  int level() const { return level_; }

  VersionEdit* edit() { return &edit_; }

  /// Number of input files in input level `which` (0 or 1).
  int num_input_files(int which) const {
    return static_cast<int>(inputs_[which].size());
  }

  FileMetaData* input(int which, int i) const { return inputs_[which][i]; }

  uint64_t MaxOutputFileSize() const { return max_output_file_size_; }

  /// Returns true if this compaction can be executed simply by moving a single
  /// input file from `level()` to `level() + 1` with no merge/rewrite.
  bool IsTrivialMove() const;

  /// Adds all input file deletions to `*edit`.
  void AddInputDeletions(VersionEdit* edit);

  /// Returns true if `user_key` is guaranteed not to exist in any level
  /// strictly greater than `level() + 1`.
  bool IsBaseLevelForKey(std::string_view user_key);

  /// Returns true if we should stop building the current output file before
  /// processing `internal_key` to avoid excessive grandparent overlap.
  bool ShouldStopBefore(std::string_view internal_key);

  /// Releases the input Version reference once compaction finishes.
  void ReleaseInputs();

 private:
  friend class Version;
  friend class VersionSet;

  Compaction(const Options* options, int level);

  int level_;
  uint64_t max_output_file_size_;
  Version* input_version_ = nullptr;
  VersionEdit edit_;

  // inputs_[0] are files at level_, inputs_[1] are overlapping files at level_+1.
  std::vector<FileMetaData*> inputs_[2];

  // Files at level_ + 2 overlapping the compaction key range.
  std::vector<FileMetaData*> grandparents_;
  size_t grandparent_index_ = 0;
  bool seen_key_ = false;
  int64_t overlapped_bytes_ = 0;

  // Per-level cursor indices used by IsBaseLevelForKey().
  size_t level_ptrs_[config::kNumLevels] = {};
};

/// Manages the doubly-linked list of live Versions and the MANIFEST log.
class VersionSet {
 public:
  VersionSet(const std::string& dbname, const Options* options,
             TableCache* table_cache, const InternalKeyComparator* cmp);
  ~VersionSet();

  VersionSet(const VersionSet&) = delete;
  VersionSet& operator=(const VersionSet&) = delete;

  /// Applies `*edit` to the current version, appends it to MANIFEST, and
  /// installs the resulting Version as `current()`.
  /// `mu` must be held on entry and may be temporarily unlocked during I/O.
  Status LogAndApply(VersionEdit* edit, std::mutex* mu);

  /// Recovers the last saved Version state from CURRENT and MANIFEST.
  Status Recover(bool* save_manifest);

  Version* current() const { return current_; }

  uint64_t ManifestFileNumber() const { return manifest_file_number_; }

  uint64_t NewFileNumber() { return next_file_number_++; }

  void ReuseFileNumber(uint64_t file_number) {
    if (next_file_number_ == file_number + 1) {
      next_file_number_ = file_number;
    }
  }

  int NumLevelFiles(int level) const;
  int64_t NumLevelBytes(int level) const;

  uint64_t LastSequence() const { return last_sequence_; }
  void SetLastSequence(uint64_t s) { last_sequence_ = s; }

  void MarkFileNumberUsed(uint64_t number);

  uint64_t LogNumber() const { return log_number_; }
  uint64_t PrevLogNumber() const { return prev_log_number_; }

  /// Picks a level and inputs for a background compaction, or nullptr.
  Compaction* PickCompaction();

  /// Returns a compaction covering `[begin, end]` at `level`, or nullptr.
  Compaction* CompactRange(int level, const InternalKey* begin,
                           const InternalKey* end);

  /// Maximum overlapping bytes with level+1 among files in level (for stats).
  int64_t MaxNextLevelOverlappingBytes();

  /// Builds a merging iterator over all input files of `c`.
  Iterator* MakeInputIterator(Compaction* c);

  bool NeedsCompaction() const {
    return current_->compaction_score_ >= 1.0 ||
           current_->file_to_compact_ != nullptr;
  }

  /// Inserts file numbers of all live SSTables across all live Versions.
  void AddLiveFiles(std::set<uint64_t>* live);

  /// Returns the approximate byte offset in the database for `key` in `v`.
  uint64_t ApproximateOffsetOf(Version* v, const InternalKey& key);

  /// Returns a short one-line summary of file counts per level.
  std::string LevelSummary() const;

 private:
  class Builder;
  friend class Compaction;
  friend class Version;

  bool ReuseManifest(const std::string& dscname, const std::string& dscbase);
  void Finalize(Version* v);
  void GetRange(const std::vector<FileMetaData*>& inputs, InternalKey* smallest,
                InternalKey* largest);
  void GetRange2(const std::vector<FileMetaData*>& inputs1,
                 const std::vector<FileMetaData*>& inputs2,
                 InternalKey* smallest, InternalKey* largest);
  void SetupOtherInputs(Compaction* c);
  Status WriteSnapshot(wal::Writer* log);
  void AppendVersion(Version* v);

  const std::string dbname_;
  const Options* const options_;
  TableCache* const table_cache_;
  const InternalKeyComparator icmp_;
  uint64_t next_file_number_ = 2;
  uint64_t manifest_file_number_ = 0;
  uint64_t last_sequence_ = 0;
  uint64_t log_number_ = 0;
  uint64_t prev_log_number_ = 0;

  std::unique_ptr<WritableFile> descriptor_file_;
  std::unique_ptr<wal::Writer> descriptor_log_;
  Version dummy_versions_;
  Version* current_ = nullptr;

  std::string compact_pointer_[config::kNumLevels];
};

}  // namespace forge

#endif  // FORGE_ENGINE_VERSION_SET_H_
