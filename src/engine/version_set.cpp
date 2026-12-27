#include "engine/version_set.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "forge/iterator.h"
#include "sstable/merger.h"
#include "sstable/table.h"
#include "sstable/table_cache.h"
#include "sstable/two_level_iterator.h"
#include "util/coding.h"
#include "util/env.h"
#include "util/filename.h"
#include "wal/log_reader.h"
#include "wal/log_writer.h"

namespace forge {

namespace {

size_t TargetFileSize(const Options* options) {
  return options->target_file_size_base;
}

int64_t MaxGrandParentOverlapBytes(const Options* options) {
  return 10LL * static_cast<int64_t>(TargetFileSize(options));
}

int64_t ExpandedCompactionByteSizeLimit(const Options* options) {
  return 25LL * static_cast<int64_t>(TargetFileSize(options));
}

double MaxBytesForLevel(const Options* options, int level) {
  double result = static_cast<double>(options->max_bytes_for_level_base);
  const double mult = static_cast<double>(
      options->level_size_multiplier > 1 ? options->level_size_multiplier : 10);
  while (level > 1) {
    result *= mult;
    --level;
  }
  return result;
}

uint64_t MaxFileSizeForLevel(const Options* options, int level) {
  (void)level;
  return TargetFileSize(options);
}

int64_t TotalFileSize(const std::vector<FileMetaData*>& files) {
  int64_t sum = 0;
  for (const FileMetaData* f : files) {
    sum += static_cast<int64_t>(f->file_size);
  }
  return sum;
}

inline int CompareUserKey(std::string_view a, std::string_view b) {
  return a.compare(b);
}

bool AfterFile(std::string_view* user_key, const FileMetaData* f) {
  return (user_key != nullptr &&
          CompareUserKey(*user_key, f->largest.user_key()) > 0);
}

bool BeforeFile(std::string_view* user_key, const FileMetaData* f) {
  return (user_key != nullptr &&
          CompareUserKey(*user_key, f->smallest.user_key()) < 0);
}

bool NewestFirst(FileMetaData* a, FileMetaData* b) {
  return a->number > b->number;
}

}  // namespace

int FindFile(const InternalKeyComparator& icmp,
             const std::vector<FileMetaData*>& files, std::string_view key) {
  uint32_t left = 0;
  uint32_t right = static_cast<uint32_t>(files.size());
  while (left < right) {
    uint32_t mid = left + (right - left) / 2;
    const FileMetaData* f = files[mid];
    if (icmp.Compare(f->largest.Encode(), key) < 0) {
      left = mid + 1;
    } else {
      right = mid;
    }
  }
  return static_cast<int>(right);
}

bool SomeFileOverlapsRange(const InternalKeyComparator& icmp,
                           bool disjoint_sorted_files,
                           const std::vector<FileMetaData*>& files,
                           const std::string_view* smallest_user_key,
                           const std::string_view* largest_user_key) {
  if (!disjoint_sorted_files) {
    for (size_t i = 0; i < files.size(); ++i) {
      const FileMetaData* f = files[i];
      if (AfterFile(const_cast<std::string_view*>(smallest_user_key), f) ||
          BeforeFile(const_cast<std::string_view*>(largest_user_key), f)) {
        // No overlap.
      } else {
        return true;
      }
    }
    return false;
  }

  uint32_t index = 0;
  if (smallest_user_key != nullptr) {
    InternalKey small_key(*smallest_user_key, kMaxSequenceNumber,
                          kValueTypeForSeek);
    index = static_cast<uint32_t>(FindFile(icmp, files, small_key.Encode()));
  }

  if (index >= files.size()) {
    return false;
  }

  return !BeforeFile(const_cast<std::string_view*>(largest_user_key),
                     files[index]);
}

// An internal iterator over a sorted vector of FileMetaData* for levels >= 1.
class Version::LevelFileNumIterator final : public Iterator {
 public:
  LevelFileNumIterator(const InternalKeyComparator& icmp,
                       const std::vector<FileMetaData*>* flist)
      : icmp_(icmp), flist_(flist), index_(static_cast<uint32_t>(flist->size())) {}

  bool Valid() const override { return index_ < flist_->size(); }

  void Seek(std::string_view target) override {
    index_ = static_cast<uint32_t>(FindFile(icmp_, *flist_, target));
  }

  void SeekToFirst() override { index_ = 0; }

  void SeekToLast() override {
    index_ = flist_->empty() ? 0 : static_cast<uint32_t>(flist_->size() - 1);
  }

  void Next() override {
    assert(Valid());
    ++index_;
  }

  void Prev() override {
    assert(Valid());
    if (index_ == 0) {
      index_ = static_cast<uint32_t>(flist_->size());
    } else {
      --index_;
    }
  }

  std::string_view key() const override {
    assert(Valid());
    return (*flist_)[index_]->largest.Encode();
  }

  std::string_view value() const override {
    assert(Valid());
    EncodeFixed64(value_buf_, (*flist_)[index_]->number);
    EncodeFixed64(value_buf_ + 8, (*flist_)[index_]->file_size);
    return std::string_view(value_buf_, sizeof(value_buf_));
  }

  Status status() const override { return Status::OK(); }

 private:
  const InternalKeyComparator icmp_;
  const std::vector<FileMetaData*>* const flist_;
  uint32_t index_;
  mutable char value_buf_[16];
};

static Iterator* GetFileIterator(void* arg, const ReadOptions& options,
                                 std::string_view file_value) {
  auto* cache = reinterpret_cast<TableCache*>(arg);
  if (file_value.size() != 16) {
    return NewErrorIterator(
        Status::Corruption("FileReader invoked with unexpected value"));
  }
  return cache->NewIterator(options, DecodeFixed64(file_value.data()),
                            DecodeFixed64(file_value.data() + 8));
}

Version::~Version() {
  assert(refs_ == 0);
  prev_->next_ = next_;
  next_->prev_ = prev_;

  for (int level = 0; level < config::kNumLevels; ++level) {
    for (FileMetaData* f : files_[level]) {
      assert(f->refs > 0);
      --f->refs;
      if (f->refs <= 0) {
        delete f;
      }
    }
  }
}

void Version::Ref() { ++refs_; }

void Version::Unref() {
  assert(this != &vset_->dummy_versions_);
  assert(refs_ >= 1);
  --refs_;
  if (refs_ == 0) {
    delete this;
  }
}

void Version::AddIterators(const ReadOptions& options,
                           std::vector<Iterator*>* iters) {
  // Merge all level 0 files together since they may overlap.
  for (FileMetaData* f : files_[0]) {
    iters->push_back(
        vset_->table_cache_->NewIterator(options, f->number, f->file_size));
  }

  // For levels >= 1, use a concatenating two-level iterator per non-empty level.
  for (int level = 1; level < config::kNumLevels; ++level) {
    if (!files_[level].empty()) {
      iters->push_back(NewTwoLevelIterator(
          new LevelFileNumIterator(vset_->icmp_, &files_[level]),
          &GetFileIterator, vset_->table_cache_, options));
    }
  }
}

void Version::ForEachOverlapping(std::string_view user_key,
                                 std::string_view internal_key, void* arg,
                                 bool (*func)(void*, int, FileMetaData*)) {
  // Search level-0 in order from newest to oldest.
  std::vector<FileMetaData*> tmp;
  tmp.reserve(files_[0].size());
  for (FileMetaData* f : files_[0]) {
    if (CompareUserKey(user_key, f->smallest.user_key()) >= 0 &&
        CompareUserKey(user_key, f->largest.user_key()) <= 0) {
      tmp.push_back(f);
    }
  }
  if (!tmp.empty()) {
    std::sort(tmp.begin(), tmp.end(), NewestFirst);
    for (FileMetaData* f : tmp) {
      if (!(*func)(arg, 0, f)) {
        return;
      }
    }
  }

  // Search other levels using binary search.
  for (int level = 1; level < config::kNumLevels; ++level) {
    const size_t num_files = files_[level].size();
    if (num_files == 0) continue;

    uint32_t index =
        static_cast<uint32_t>(FindFile(vset_->icmp_, files_[level], internal_key));
    if (index < num_files) {
      FileMetaData* f = files_[level][index];
      if (CompareUserKey(user_key, f->smallest.user_key()) < 0) {
        // All of "f" is past any data for user_key.
      } else {
        if (!(*func)(arg, level, f)) {
          return;
        }
      }
    }
  }
}

namespace {

enum class SaverState {
  kNotFound,
  kFound,
  kDeleted,
  kCorrupt,
};

struct Saver {
  SaverState state = SaverState::kNotFound;
  std::string_view user_key;
  std::string* value = nullptr;
};

void SaveValue(void* arg, std::string_view ikey, std::string_view v) {
  auto* s = reinterpret_cast<Saver*>(arg);
  ParsedInternalKey parsed_key;
  if (!ParseInternalKey(ikey, &parsed_key)) {
    s->state = SaverState::kCorrupt;
  } else {
    if (CompareUserKey(parsed_key.user_key, s->user_key) == 0) {
      s->state = (parsed_key.type == ValueType::kValue) ? SaverState::kFound
                                                        : SaverState::kDeleted;
      if (s->state == SaverState::kFound) {
        s->value->assign(v.data(), v.size());
      }
    }
  }
}

}  // namespace

Status Version::Get(const ReadOptions& options, const LookupKey& k,
                    std::string* value, GetStats* stats) {
  stats->seek_file = nullptr;
  stats->seek_file_level = -1;

  struct State {
    Saver saver;
    GetStats* stats;
    const ReadOptions* options;
    std::string_view ikey;
    FileMetaData* last_file_read = nullptr;
    int last_file_read_level = -1;
    VersionSet* vset;
    Status s;
    bool found = false;

    static bool Match(void* arg, int level, FileMetaData* f) {
      auto* state = reinterpret_cast<State*>(arg);
      if (state->stats->seek_file == nullptr &&
          state->last_file_read != nullptr) {
        state->stats->seek_file = state->last_file_read;
        state->stats->seek_file_level = state->last_file_read_level;
      }

      state->last_file_read = f;
      state->last_file_read_level = level;

      state->s = state->vset->table_cache_->Get(
          *state->options, f->number, f->file_size, state->ikey, &state->saver,
          SaveValue);
      if (!state->s.ok()) {
        state->found = true;
        return false;
      }
      switch (state->saver.state) {
        case SaverState::kNotFound:
          return true;  // Keep searching in other files.
        case SaverState::kFound:
          state->found = true;
          return false;
        case SaverState::kDeleted:
          state->s = Status::NotFound("");
          state->found = true;
          return false;
        case SaverState::kCorrupt:
          state->s = Status::Corruption("corrupted key for ",
                                        state->saver.user_key);
          state->found = true;
          return false;
      }
      return false;
    }
  };

  State state;
  state.stats = stats;
  state.options = &options;
  state.ikey = k.internal_key();
  state.vset = vset_;
  state.saver.state = SaverState::kNotFound;
  state.saver.user_key = k.user_key();
  state.saver.value = value;

  ForEachOverlapping(state.saver.user_key, state.ikey, &state, &State::Match);

  return state.found ? state.s : Status::NotFound("");
}

bool Version::UpdateStats(const GetStats& stats) {
  FileMetaData* f = stats.seek_file;
  if (f != nullptr) {
    --f->allowed_seeks;
    if (f->allowed_seeks <= 0 && file_to_compact_ == nullptr) {
      file_to_compact_ = f;
      file_to_compact_level_ = stats.seek_file_level;
      return true;
    }
  }
  return false;
}

bool Version::RecordReadSample(std::string_view internal_key) {
  ParsedInternalKey ikey;
  if (!ParseInternalKey(internal_key, &ikey)) {
    return false;
  }

  struct State {
    GetStats stats;
    int matches = 0;

    static bool Match(void* arg, int level, FileMetaData* f) {
      auto* state = reinterpret_cast<State*>(arg);
      ++state->matches;
      if (state->matches == 1) {
        state->stats.seek_file = f;
        state->stats.seek_file_level = level;
      }
      return state->matches < 2;
    }
  };

  State state;
  ForEachOverlapping(ikey.user_key, internal_key, &state, &State::Match);
  if (state.matches >= 2) {
    return UpdateStats(state.stats);
  }
  return false;
}

bool Version::OverlapInLevel(int level,
                             const std::string_view* smallest_user_key,
                             const std::string_view* largest_user_key) {
  return SomeFileOverlapsRange(vset_->icmp_, (level > 0), files_[level],
                               smallest_user_key, largest_user_key);
}

int Version::PickLevelForMemTableOutput(std::string_view smallest_user_key,
                                        std::string_view largest_user_key) {
  int level = 0;
  if (!OverlapInLevel(0, &smallest_user_key, &largest_user_key)) {
    InternalKey start(smallest_user_key, kMaxSequenceNumber, kValueTypeForSeek);
    InternalKey limit(largest_user_key, 0, static_cast<ValueType>(0));
    std::vector<FileMetaData*> overlaps;
    while (level < config::kMaxMemCompactLevel) {
      if (OverlapInLevel(level + 1, &smallest_user_key, &largest_user_key)) {
        break;
      }
      if (level + 2 < config::kNumLevels) {
        GetOverlappingInputs(level + 2, &start, &limit, &overlaps);
        const int64_t sum = TotalFileSize(overlaps);
        if (sum > MaxGrandParentOverlapBytes(vset_->options_)) {
          break;
        }
      }
      ++level;
    }
  }
  return level;
}

void Version::GetOverlappingInputs(int level, const InternalKey* begin,
                                   const InternalKey* end,
                                   std::vector<FileMetaData*>* inputs) {
  assert(level >= 0 && level < config::kNumLevels);
  inputs->clear();
  std::string_view user_begin;
  std::string_view user_end;
  if (begin != nullptr) {
    user_begin = begin->user_key();
  }
  if (end != nullptr) {
    user_end = end->user_key();
  }

  for (size_t i = 0; i < files_[level].size();) {
    FileMetaData* f = files_[level][i++];
    std::string_view file_start = f->smallest.user_key();
    std::string_view file_limit = f->largest.user_key();
    if (begin != nullptr && CompareUserKey(file_limit, user_begin) < 0) {
      // File is completely before specified range.
    } else if (end != nullptr && CompareUserKey(file_start, user_end) > 0) {
      // File is completely after specified range.
    } else {
      inputs->push_back(f);
      if (level == 0) {
        // Level-0 files may overlap each other, so restart if we expanded range.
        if (begin != nullptr && CompareUserKey(file_start, user_begin) < 0) {
          user_begin = file_start;
          inputs->clear();
          i = 0;
        } else if (end != nullptr && CompareUserKey(file_limit, user_end) > 0) {
          user_end = file_limit;
          inputs->clear();
          i = 0;
        }
      }
    }
  }
}

std::string Version::DebugString() const {
  std::ostringstream oss;
  for (int level = 0; level < config::kNumLevels; ++level) {
    oss << "--- level " << level << " ---\n";
    for (const FileMetaData* f : files_[level]) {
      oss << " " << f->number << ":" << f->file_size << "["
          << f->smallest.DebugString() << " .. " << f->largest.DebugString()
          << "]\n";
    }
  }
  return oss.str();
}

// Helper class to efficiently apply a sequence of VersionEdits to a base Version.
class VersionSet::Builder {
 private:
  struct BySmallestKey {
    const InternalKeyComparator* internal_comparator;

    bool operator()(FileMetaData* f1, FileMetaData* f2) const {
      int r = internal_comparator->Compare(f1->smallest, f2->smallest);
      if (r != 0) {
        return r < 0;
      }
      return f1->number < f2->number;
    }
  };

  using FileSet = std::set<FileMetaData*, BySmallestKey>;
  struct LevelState {
    std::set<uint64_t> deleted_files;
    FileSet* added_files = nullptr;
  };

  VersionSet* vset_;
  Version* base_;
  LevelState levels_[config::kNumLevels];

 public:
  Builder(VersionSet* vset, Version* base) : vset_(vset), base_(base) {
    base_->Ref();
    BySmallestKey cmp;
    cmp.internal_comparator = &vset_->icmp_;
    for (int level = 0; level < config::kNumLevels; ++level) {
      levels_[level].added_files = new FileSet(cmp);
    }
  }

  ~Builder() {
    for (int level = 0; level < config::kNumLevels; ++level) {
      const FileSet* added = levels_[level].added_files;
      std::vector<FileMetaData*> to_unref;
      to_unref.reserve(added->size());
      for (FileMetaData* f : *added) {
        to_unref.push_back(f);
      }
      delete added;
      for (FileMetaData* f : to_unref) {
        --f->refs;
        if (f->refs <= 0) {
          delete f;
        }
      }
    }
    base_->Unref();
  }

  void Apply(const VersionEdit* edit) {
    for (const auto& [level, key] : edit->compact_pointers_) {
      vset_->compact_pointer_[level] = std::string(key.Encode());
    }
    for (const auto& [level, file] : edit->deleted_files_) {
      levels_[level].deleted_files.insert(file);
    }
    for (const auto& [level, meta] : edit->new_files_) {
      auto* f = new FileMetaData(meta);
      f->refs = 1;
      // Estimate allowed seeks before seek-triggered compaction.
      f->allowed_seeks = static_cast<int>(f->file_size / 16384U);
      if (f->allowed_seeks < 100) f->allowed_seeks = 100;

      levels_[level].deleted_files.erase(f->number);
      levels_[level].added_files->insert(f);
    }
  }

  void SaveTo(Version* v) {
    BySmallestKey cmp;
    cmp.internal_comparator = &vset_->icmp_;
    for (int level = 0; level < config::kNumLevels; ++level) {
      const std::vector<FileMetaData*>& base_files = base_->files_[level];
      auto base_iter = base_files.begin();
      auto base_end = base_files.end();
      const FileSet* added_files = levels_[level].added_files;
      v->files_[level].reserve(base_files.size() + added_files->size());

      for (FileMetaData* added_file : *added_files) {
        for (auto bpos = std::upper_bound(base_iter, base_end, added_file, cmp);
             base_iter != bpos; ++base_iter) {
          MaybeAddFile(v, level, *base_iter);
        }
        MaybeAddFile(v, level, added_file);
      }

      for (; base_iter != base_end; ++base_iter) {
        MaybeAddFile(v, level, *base_iter);
      }
    }
  }

  void MaybeAddFile(Version* v, int level, FileMetaData* f) {
    if (levels_[level].deleted_files.count(f->number) > 0) {
      return;
    }
    std::vector<FileMetaData*>* files = &v->files_[level];
    if (level > 0 && !files->empty()) {
      assert(vset_->icmp_.Compare((*files)[files->size() - 1]->largest,
                                  f->smallest) < 0);
    }
    ++f->refs;
    files->push_back(f);
  }
};

VersionSet::VersionSet(const std::string& dbname, const Options* options,
                       TableCache* table_cache,
                       const InternalKeyComparator* cmp)
    : dbname_(dbname),
      options_(options),
      table_cache_(table_cache),
      icmp_(*cmp),
      dummy_versions_(this) {
  AppendVersion(new Version(this));
}

VersionSet::~VersionSet() {
  current_->Unref();
  assert(dummy_versions_.next_ == &dummy_versions_);
}

void VersionSet::AppendVersion(Version* v) {
  assert(v->refs_ == 0);
  assert(v != current_);
  if (current_ != nullptr) {
    current_->Unref();
  }
  current_ = v;
  v->Ref();

  v->prev_ = dummy_versions_.prev_;
  v->next_ = &dummy_versions_;
  v->prev_->next_ = v;
  v->next_->prev_ = v;
}

Status VersionSet::LogAndApply(VersionEdit* edit, std::mutex* mu) {
  if (edit->has_log_number_) {
    assert(edit->log_number_ >= log_number_);
    assert(edit->log_number_ < next_file_number_);
  } else {
    edit->SetLogNumber(log_number_);
  }

  if (!edit->has_prev_log_number_) {
    edit->SetPrevLogNumber(prev_log_number_);
  }

  edit->SetNextFile(next_file_number_);
  edit->SetLastSequence(last_sequence_);

  Version* v = new Version(this);
  {
    Builder builder(this, current_);
    builder.Apply(edit);
    builder.SaveTo(v);
  }
  Finalize(v);

  std::string new_manifest_file;
  Status s;
  if (descriptor_log_ == nullptr) {
    assert(descriptor_file_ == nullptr);
    new_manifest_file = ManifestFileName(dbname_, manifest_file_number_);
    s = env::NewWritableFile(new_manifest_file, &descriptor_file_);
    if (s.ok()) {
      descriptor_log_ = std::make_unique<wal::Writer>(descriptor_file_.get());
      s = WriteSnapshot(descriptor_log_.get());
    }
  }

  // Unlock during expensive MANIFEST write & sync.
  {
    mu->unlock();

    if (s.ok()) {
      std::string record;
      edit->EncodeTo(&record);
      s = descriptor_log_->AddRecord(record);
      if (s.ok()) {
        s = descriptor_file_->Sync();
      }
    }

    if (s.ok() && !new_manifest_file.empty()) {
      s = SetCurrentFile(dbname_, manifest_file_number_);
    }

    mu->lock();
  }

  if (s.ok()) {
    AppendVersion(v);
    log_number_ = edit->log_number_;
    prev_log_number_ = edit->prev_log_number_;
  } else {
    delete v;
    if (!new_manifest_file.empty()) {
      descriptor_log_.reset();
      descriptor_file_.reset();
      env::DeleteFile(new_manifest_file);
    }
  }

  return s;
}

Status VersionSet::Recover(bool* save_manifest) {
  struct LogReporter final : public wal::Reader::Reporter {
    Status* status = nullptr;
    void Corruption(size_t /*bytes*/, const Status& s) override {
      if (status->ok()) *status = s;
    }
  };

  std::string current;
  Status s = ReadFileToString(CurrentFileName(dbname_), &current);
  if (!s.ok()) {
    return s;
  }
  if (current.empty() || current.back() != '\n') {
    return Status::Corruption("CURRENT file does not end with newline");
  }
  current.resize(current.size() - 1);

  std::string dscname = dbname_ + "/" + current;
  std::unique_ptr<SequentialFile> file;
  s = env::NewSequentialFile(dscname, &file);
  if (!s.ok()) {
    return s;
  }

  bool have_log_number = false;
  bool have_prev_log_number = false;
  bool have_next_file = false;
  bool have_last_sequence = false;
  uint64_t next_file = 0;
  uint64_t last_sequence = 0;
  uint64_t log_number = 0;
  uint64_t prev_log_number = 0;
  Builder builder(this, current_);

  {
    LogReporter reporter;
    reporter.status = &s;
    wal::Reader reader(file.get(), &reporter, true, 0);
    std::string_view record;
    std::string scratch;
    while (reader.ReadRecord(&record, &scratch) && s.ok()) {
      VersionEdit edit;
      s = edit.DecodeFrom(record);
      if (s.ok()) {
        if (edit.has_comparator_ && edit.comparator_ != icmp_.Name()) {
          s = Status::InvalidArgument(edit.comparator_,
                                      "does not match existing comparator");
        }
      }
      if (s.ok()) {
        builder.Apply(&edit);
      }
      if (edit.has_log_number_) {
        log_number = edit.log_number_;
        have_log_number = true;
      }
      if (edit.has_prev_log_number_) {
        prev_log_number = edit.prev_log_number_;
        have_prev_log_number = true;
      }
      if (edit.has_next_file_number_) {
        next_file = edit.next_file_number_;
        have_next_file = true;
      }
      if (edit.has_last_sequence_) {
        last_sequence = edit.last_sequence_;
        have_last_sequence = true;
      }
    }
  }
  file.reset();

  if (s.ok()) {
    if (!have_next_file) {
      s = Status::Corruption("no meta-nextfile entry in descriptor");
    } else if (!have_log_number) {
      s = Status::Corruption("no meta-lognumber entry in descriptor");
    } else if (!have_last_sequence) {
      s = Status::Corruption("no last-sequence-number entry in descriptor");
    }
    if (!have_prev_log_number) {
      prev_log_number = 0;
    }

    MarkFileNumberUsed(prev_log_number);
    MarkFileNumberUsed(log_number);
  }

  if (s.ok()) {
    Version* v = new Version(this);
    builder.SaveTo(v);
    Finalize(v);
    AppendVersion(v);
    manifest_file_number_ = next_file;
    next_file_number_ = next_file + 1;
    last_sequence_ = last_sequence;
    log_number_ = log_number;
    prev_log_number_ = prev_log_number;

    if (ReuseManifest(dscname, current)) {
      *save_manifest = false;
    } else {
      *save_manifest = true;
    }
  }

  return s;
}

bool VersionSet::ReuseManifest(const std::string& dscname,
                               const std::string& dscbase) {
  (void)dscname;
  (void)dscbase;
  // Always rotate to a fresh compacted MANIFEST on reopen for simplicity and
  // cleanliness.
  return false;
}

void VersionSet::MarkFileNumberUsed(uint64_t number) {
  if (next_file_number_ <= number) {
    next_file_number_ = number + 1;
  }
}

void VersionSet::Finalize(Version* v) {
  int best_level = -1;
  double best_score = -1.0;

  for (int level = 0; level < config::kNumLevels - 1; ++level) {
    double score = 0.0;
    if (level == 0) {
      const int trigger = options_->l0_compaction_trigger > 0
                              ? options_->l0_compaction_trigger
                              : config::kL0_CompactionTrigger;
      score = static_cast<double>(v->files_[level].size()) /
              static_cast<double>(trigger);
    } else {
      const uint64_t level_bytes = static_cast<uint64_t>(TotalFileSize(v->files_[level]));
      score = static_cast<double>(level_bytes) / MaxBytesForLevel(options_, level);
    }

    if (score > best_score) {
      best_level = level;
      best_score = score;
    }
  }

  v->compaction_level_ = best_level;
  v->compaction_score_ = best_score;
}

Status VersionSet::WriteSnapshot(wal::Writer* log) {
  VersionEdit edit;
  edit.SetComparatorName(icmp_.Name());

  for (int level = 0; level < config::kNumLevels; ++level) {
    if (!compact_pointer_[level].empty()) {
      InternalKey key;
      key.DecodeFrom(compact_pointer_[level]);
      edit.SetCompactPointer(level, key);
    }
  }

  for (int level = 0; level < config::kNumLevels; ++level) {
    for (const FileMetaData* f : current_->files_[level]) {
      edit.AddFile(level, f->number, f->file_size, f->smallest, f->largest);
    }
  }

  std::string record;
  edit.EncodeTo(&record);
  return log->AddRecord(record);
}

int VersionSet::NumLevelFiles(int level) const {
  assert(level >= 0 && level < config::kNumLevels);
  return static_cast<int>(current_->files_[level].size());
}

int64_t VersionSet::NumLevelBytes(int level) const {
  assert(level >= 0 && level < config::kNumLevels);
  return TotalFileSize(current_->files_[level]);
}

std::string VersionSet::LevelSummary() const {
  std::ostringstream oss;
  oss << "files[ ";
  for (int level = 0; level < config::kNumLevels; ++level) {
    oss << current_->files_[level].size() << " ";
  }
  oss << "]";
  return oss.str();
}

uint64_t VersionSet::ApproximateOffsetOf(Version* v, const InternalKey& ikey) {
  uint64_t result = 0;
  for (int level = 0; level < config::kNumLevels; ++level) {
    for (const FileMetaData* f : v->files_[level]) {
      if (icmp_.Compare(f->largest, ikey) <= 0) {
        result += f->file_size;
      } else if (icmp_.Compare(f->smallest, ikey) > 0) {
        if (level > 0) {
          break;
        }
      } else {
        Table* tableptr = nullptr;
        std::unique_ptr<Iterator> iter(
            table_cache_->NewIterator(ReadOptions(), f->number, f->file_size,
                                      &tableptr));
        if (tableptr != nullptr) {
          result += tableptr->ApproximateOffsetOf(ikey.Encode());
        }
      }
    }
  }
  return result;
}

void VersionSet::AddLiveFiles(std::set<uint64_t>* live) {
  for (Version* v = dummy_versions_.next_; v != &dummy_versions_; v = v->next_) {
    for (int level = 0; level < config::kNumLevels; ++level) {
      for (const FileMetaData* f : v->files_[level]) {
        live->insert(f->number);
      }
    }
  }
}

void VersionSet::GetRange(const std::vector<FileMetaData*>& inputs,
                          InternalKey* smallest, InternalKey* largest) {
  assert(!inputs.empty());
  smallest->Clear();
  largest->Clear();
  for (size_t i = 0; i < inputs.size(); ++i) {
    FileMetaData* f = inputs[i];
    if (i == 0) {
      *smallest = f->smallest;
      *largest = f->largest;
    } else {
      if (icmp_.Compare(f->smallest, *smallest) < 0) {
        *smallest = f->smallest;
      }
      if (icmp_.Compare(f->largest, *largest) > 0) {
        *largest = f->largest;
      }
    }
  }
}

void VersionSet::GetRange2(const std::vector<FileMetaData*>& inputs1,
                           const std::vector<FileMetaData*>& inputs2,
                           InternalKey* smallest, InternalKey* largest) {
  std::vector<FileMetaData*> all = inputs1;
  all.insert(all.end(), inputs2.begin(), inputs2.end());
  GetRange(all, smallest, largest);
}

int64_t VersionSet::MaxNextLevelOverlappingBytes() {
  int64_t result = 0;
  std::vector<FileMetaData*> overlaps;
  for (int level = 1; level < config::kNumLevels - 1; ++level) {
    for (FileMetaData* f : current_->files_[level]) {
      current_->GetOverlappingInputs(level + 1, &f->smallest, &f->largest,
                                     &overlaps);
      const int64_t sum = TotalFileSize(overlaps);
      if (sum > result) {
        result = sum;
      }
    }
  }
  return result;
}

Compaction* VersionSet::PickCompaction() {
  const bool size_compaction = (current_->compaction_score_ >= 1.0);
  const bool seek_compaction = (current_->file_to_compact_ != nullptr);

  Compaction* c = nullptr;
  int level = 0;
  if (size_compaction) {
    level = current_->compaction_level_;
    assert(level >= 0);
    assert(level + 1 < config::kNumLevels);
    c = new Compaction(options_, level);

    // Pick the first file that comes after compact_pointer_[level].
    for (FileMetaData* f : current_->files_[level]) {
      if (compact_pointer_[level].empty() ||
          icmp_.Compare(f->largest.Encode(), compact_pointer_[level]) > 0) {
        c->inputs_[0].push_back(f);
        break;
      }
    }
    if (c->inputs_[0].empty()) {
      c->inputs_[0].push_back(current_->files_[level][0]);
    }
  } else if (seek_compaction) {
    level = current_->file_to_compact_level_;
    c = new Compaction(options_, level);
    c->inputs_[0].push_back(current_->file_to_compact_);
  } else {
    return nullptr;
  }

  c->input_version_ = current_;
  c->input_version_->Ref();

  // Level-0 files may overlap each other, so pick all overlapping L0 files.
  if (level == 0) {
    InternalKey smallest, largest;
    GetRange(c->inputs_[0], &smallest, &largest);
    current_->GetOverlappingInputs(0, &smallest, &largest, &c->inputs_[0]);
    assert(!c->inputs_[0].empty());
  }

  SetupOtherInputs(c);
  return c;
}

Compaction* VersionSet::CompactRange(int level, const InternalKey* begin,
                                     const InternalKey* end) {
  if (level < 0 || level + 1 >= config::kNumLevels) {
    return nullptr;
  }
  std::vector<FileMetaData*> inputs;
  current_->GetOverlappingInputs(level, begin, end, &inputs);
  if (inputs.empty()) {
    return nullptr;
  }

  if (level > 0) {
    const uint64_t limit = MaxFileSizeForLevel(options_, level);
    uint64_t total = 0;
    for (size_t i = 0; i < inputs.size(); ++i) {
      total += inputs[i]->file_size;
      if (total >= limit) {
        inputs.resize(i + 1);
        break;
      }
    }
  }

  Compaction* c = new Compaction(options_, level);
  c->input_version_ = current_;
  c->input_version_->Ref();
  c->inputs_[0] = std::move(inputs);
  SetupOtherInputs(c);
  return c;
}

void VersionSet::SetupOtherInputs(Compaction* c) {
  const int level = c->level();
  if (level + 1 >= config::kNumLevels) {
    return;
  }
  InternalKey smallest, largest;
  GetRange(c->inputs_[0], &smallest, &largest);
  current_->GetOverlappingInputs(level + 1, &smallest, &largest, &c->inputs_[1]);

  InternalKey all_start, all_limit;
  GetRange2(c->inputs_[0], c->inputs_[1], &all_start, &all_limit);

  if (!c->inputs_[1].empty()) {
    std::vector<FileMetaData*> expanded0;
    current_->GetOverlappingInputs(level, &all_start, &all_limit, &expanded0);
    const int64_t inputs0_size = TotalFileSize(c->inputs_[0]);
    const int64_t inputs1_size = TotalFileSize(c->inputs_[1]);
    const int64_t expanded0_size = TotalFileSize(expanded0);
    if (expanded0.size() > c->inputs_[0].size() &&
        inputs1_size + expanded0_size <
            ExpandedCompactionByteSizeLimit(options_)) {
      InternalKey new_start, new_limit;
      GetRange(expanded0, &new_start, &new_limit);
      std::vector<FileMetaData*> expanded1;
      current_->GetOverlappingInputs(level + 1, &new_start, &new_limit,
                                     &expanded1);
      if (expanded1.size() == c->inputs_[1].size()) {
        smallest = new_start;
        largest = new_limit;
        c->inputs_[0] = std::move(expanded0);
        c->inputs_[1] = std::move(expanded1);
        GetRange2(c->inputs_[0], c->inputs_[1], &all_start, &all_limit);
      }
    }
    (void)inputs0_size;
  }

  if (level + 2 < config::kNumLevels) {
    current_->GetOverlappingInputs(level + 2, &all_start, &all_limit,
                                   &c->grandparents_);
  }

  compact_pointer_[level] = std::string(largest.Encode());
  c->edit_.SetCompactPointer(level, largest);
}

Iterator* VersionSet::MakeInputIterator(Compaction* c) {
  ReadOptions options;
  options.verify_checksums = options_->paranoid_checks;
  options.fill_cache = false;

  const int space = (c->level() == 0 ? static_cast<int>(c->inputs_[0].size()) + 1
                                     : 2);
  std::vector<Iterator*> list;
  list.reserve(static_cast<size_t>(space));
  for (int which = 0; which < 2; ++which) {
    if (!c->inputs_[which].empty()) {
      if (c->level() + which == 0) {
        const std::vector<FileMetaData*>& files = c->inputs_[which];
        for (FileMetaData* f : files) {
          list.push_back(
              table_cache_->NewIterator(options, f->number, f->file_size));
        }
      } else {
        list.push_back(NewTwoLevelIterator(
            new Version::LevelFileNumIterator(icmp_, &c->inputs_[which]),
            &GetFileIterator, table_cache_, options));
      }
    }
  }
  return NewMergingIterator(&icmp_, list.data(), static_cast<int>(list.size()));
}

Compaction::Compaction(const Options* options, int level)
    : level_(level),
      max_output_file_size_(MaxFileSizeForLevel(options, level)) {}

Compaction::~Compaction() {
  if (input_version_ != nullptr) {
    input_version_->Unref();
  }
}

bool Compaction::IsTrivialMove() const {
  const VersionSet* vset = input_version_->vset_;
  return (num_input_files(0) == 1 && num_input_files(1) == 0 &&
          TotalFileSize(grandparents_) <=
              MaxGrandParentOverlapBytes(vset->options_));
}

void Compaction::AddInputDeletions(VersionEdit* edit) {
  for (int which = 0; which < 2; ++which) {
    for (FileMetaData* f : inputs_[which]) {
      edit->RemoveFile(level_ + which, f->number);
    }
  }
}

bool Compaction::IsBaseLevelForKey(std::string_view user_key) {
  for (int lvl = level_ + 2; lvl < config::kNumLevels; ++lvl) {
    const std::vector<FileMetaData*>& files = input_version_->files_[lvl];
    while (level_ptrs_[lvl] < files.size()) {
      FileMetaData* f = files[level_ptrs_[lvl]];
      if (CompareUserKey(user_key, f->largest.user_key()) <= 0) {
        if (CompareUserKey(user_key, f->smallest.user_key()) >= 0) {
          return false;
        }
        break;
      }
      ++level_ptrs_[lvl];
    }
  }
  return true;
}

bool Compaction::ShouldStopBefore(std::string_view internal_key) {
  const VersionSet* vset = input_version_->vset_;
  const InternalKeyComparator* icmp = &vset->icmp_;
  while (grandparent_index_ < grandparents_.size() &&
         icmp->Compare(internal_key,
                       grandparents_[grandparent_index_]->largest.Encode()) >
             0) {
    if (seen_key_) {
      overlapped_bytes_ +=
          static_cast<int64_t>(grandparents_[grandparent_index_]->file_size);
    }
    ++grandparent_index_;
  }
  seen_key_ = true;

  if (overlapped_bytes_ > MaxGrandParentOverlapBytes(vset->options_)) {
    overlapped_bytes_ = 0;
    return true;
  }
  return false;
}

void Compaction::ReleaseInputs() {
  if (input_version_ != nullptr) {
    input_version_->Unref();
    input_version_ = nullptr;
  }
}

}  // namespace forge
