#include "engine/db_impl.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "engine/builder.h"
#include "engine/db_iter.h"
#include "engine/version_edit.h"
#include "forge/cache.h"
#include "forge/filter_policy.h"
#include "forge/write_batch.h"
#include "memtable/memtable.h"
#include "sstable/merger.h"
#include "sstable/table_builder.h"
#include "sstable/table_cache.h"
#include "util/coding.h"
#include "util/env.h"
#include "util/filename.h"
#include "wal/log_reader.h"
#include "wal/log_writer.h"

namespace forge {

namespace {

constexpr int kNumNonTableCacheFiles = 10;

int TableCacheSize(const Options& sanitized_options) {
  int max_open = sanitized_options.max_open_files;
  if (max_open < 64) max_open = 64;
  return max_open - kNumNonTableCacheFiles;
}

Options SanitizeOptions(const Options& src) {
  Options result = src;
  if (result.write_buffer_size < 64 * 1024) {
    result.write_buffer_size = 64 * 1024;
  }
  if (result.block_size < 1024) {
    result.block_size = 1024;
  }
  if (result.block_restart_interval < 1) {
    result.block_restart_interval = 16;
  }
  if (result.max_open_files < 64) {
    result.max_open_files = 64;
  }
  if (result.block_cache == nullptr && result.block_cache_capacity > 0) {
    result.block_cache = NewLRUCache(result.block_cache_capacity);
  }
  if (result.filter_policy == nullptr && result.bloom_bits_per_key > 0) {
    result.filter_policy = NewBloomFilterPolicy(result.bloom_bits_per_key);
  }
  if (result.target_file_size_base < 64 * 1024) {
    result.target_file_size_base = 64 * 1024;
  }
  if (result.max_bytes_for_level_base < 64 * 1024) {
    result.max_bytes_for_level_base = 64 * 1024;
  }
  if (result.l0_compaction_trigger < 1) {
    result.l0_compaction_trigger = config::kL0_CompactionTrigger;
  }
  if (result.l0_slowdown_writes_trigger < result.l0_compaction_trigger) {
    result.l0_slowdown_writes_trigger = result.l0_compaction_trigger + 4;
  }
  if (result.l0_stop_writes_trigger < result.l0_slowdown_writes_trigger) {
    result.l0_stop_writes_trigger = result.l0_slowdown_writes_trigger + 4;
  }
  return result;
}

class MemTableInserter final : public WriteBatch::Handler {
 public:
  MemTableInserter(SequenceNumber seq, MemTable* mem)
      : sequence_(seq), mem_(mem) {}

  void Put(std::string_view key, std::string_view value) override {
    mem_->Add(sequence_, ValueType::kValue, key, value);
    ++sequence_;
  }

  void Delete(std::string_view key) override {
    mem_->Add(sequence_, ValueType::kDeletion, key, "");
    ++sequence_;
  }

 private:
  SequenceNumber sequence_;
  MemTable* mem_;
};

Status InsertInto(const WriteBatch* batch, MemTable* memtable) {
  MemTableInserter inserter(batch->Sequence(), memtable);
  return batch->Iterate(&inserter);
}

int64_t NowMicros() {
  using namespace std::chrono;
  return duration_cast<microseconds>(steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

struct DBImpl::Writer {
  explicit Writer(std::mutex* /*mu*/) {}

  Status status;
  WriteBatch* batch = nullptr;
  bool sync = false;
  bool done = false;
  std::condition_variable cv;
};

DBImpl::CompactionState::~CompactionState() = default;

DBImpl::DBImpl(const Options& options, const std::string& dbname)
    : options_(SanitizeOptions(options)),
      dbname_(dbname),
      table_cache_(std::make_unique<TableCache>(dbname_, options_,
                                                TableCacheSize(options_))),
      versions_(std::make_unique<VersionSet>(dbname_, &options_,
                                             table_cache_.get(),
                                             &internal_comparator_)) {
  background_thread_ = std::thread(&DBImpl::BackgroundThreadMain, this);
}

DBImpl::~DBImpl() {
  {
    std::unique_lock<std::mutex> lock(mutex_);
    shutting_down_.store(true, std::memory_order_release);
    background_work_cv_.notify_all();
    while (background_compaction_scheduled_) {
      background_work_finished_signal_.wait(lock);
    }
  }

  if (background_thread_.joinable()) {
    background_thread_.join();
  }

  if (db_lock_ != nullptr) {
    env::UnlockFile(db_lock_);
    db_lock_ = nullptr;
  }

  versions_.reset();
  if (mem_ != nullptr) {
    mem_->Unref();
    mem_ = nullptr;
  }
  if (imm_ != nullptr) {
    imm_->Unref();
    imm_ = nullptr;
  }
  log_.reset();
  logfile_.reset();
  table_cache_.reset();
}

void DBImpl::BackgroundThreadMain() {
  while (true) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      while (!shutting_down_.load(std::memory_order_acquire) &&
             !background_compaction_scheduled_) {
        background_work_cv_.wait(lock);
      }
      if (shutting_down_.load(std::memory_order_acquire) &&
          !background_compaction_scheduled_) {
        break;
      }
    }
    BackgroundCall();
  }
}

void DBImpl::MaybeScheduleCompaction() {
  if (background_compaction_scheduled_) {
    // Already scheduled.
  } else if (shutting_down_.load(std::memory_order_acquire)) {
    // DB is being deleted; no more background compactions.
  } else if (!bg_error_.ok()) {
    // Already got an error; no more changes.
  } else if (imm_ == nullptr && manual_compaction_ == nullptr &&
             !versions_->NeedsCompaction()) {
    // No work to be done.
  } else {
    background_compaction_scheduled_ = true;
    background_work_cv_.notify_one();
  }
}

void DBImpl::BackgroundCall() {
  std::unique_lock<std::mutex> lock(mutex_);
  assert(background_compaction_scheduled_);
  if (shutting_down_.load(std::memory_order_acquire)) {
    // No more background work when shutting down.
  } else if (!bg_error_.ok()) {
    // No more background work after a background error.
  } else {
    BackgroundCompaction();
  }

  background_compaction_scheduled_ = false;

  // Previous compaction may have produced too many files in a level,
  // so reschedule another compaction if needed.
  MaybeScheduleCompaction();
  background_work_finished_signal_.notify_all();
}

void DBImpl::RecordBackgroundError(const Status& s) {
  if (bg_error_.ok()) {
    bg_error_ = s;
    background_work_finished_signal_.notify_all();
  }
}

Status DBImpl::NewDB() {
  VersionEdit new_db;
  new_db.SetComparatorName(internal_comparator_.Name());
  new_db.SetLogNumber(0);
  new_db.SetNextFile(2);
  new_db.SetLastSequence(0);

  const std::string manifest = ManifestFileName(dbname_, 1);
  std::unique_ptr<WritableFile> file;
  Status s = env::NewWritableFile(manifest, &file);
  if (!s.ok()) {
    return s;
  }
  {
    wal::Writer log(file.get());
    std::string record;
    new_db.EncodeTo(&record);
    s = log.AddRecord(record);
    if (s.ok()) {
      s = file->Sync();
    }
    if (s.ok()) {
      s = file->Close();
    }
  }
  file.reset();
  if (s.ok()) {
    s = SetCurrentFile(dbname_, 1);
  } else {
    env::DeleteFile(manifest);
  }
  return s;
}

void DBImpl::DeleteObsoleteFiles() {
  if (!bg_error_.ok()) {
    return;
  }

  std::set<uint64_t> live = pending_outputs_;
  versions_->AddLiveFiles(&live);

  std::vector<std::string> filenames;
  if (!env::GetChildren(dbname_, &filenames).ok()) {
    return;
  }

  uint64_t number = 0;
  FileType type = FileType::kInfoLogFile;
  std::vector<std::string> files_to_delete;
  for (const std::string& fname : filenames) {
    if (ParseFileName(fname, &number, &type)) {
      bool keep = true;
      switch (type) {
        case FileType::kLogFile:
          keep = ((number >= versions_->LogNumber()) ||
                  (number == versions_->PrevLogNumber()));
          break;
        case FileType::kManifestFile:
          keep = (number >= versions_->ManifestFileNumber());
          break;
        case FileType::kTableFile:
          keep = (live.find(number) != live.end());
          break;
        case FileType::kTempFile:
          keep = (live.find(number) != live.end());
          break;
        case FileType::kCurrentFile:
        case FileType::kDBLockFile:
        case FileType::kInfoLogFile:
          keep = true;
          break;
      }

      if (!keep) {
        files_to_delete.push_back(fname);
        if (type == FileType::kTableFile) {
          table_cache_->Evict(number);
        }
      }
    }
  }

  // Unlock while performing filesystem deletions.
  mutex_.unlock();
  for (const std::string& fname : files_to_delete) {
    env::DeleteFile(dbname_ + "/" + fname);
  }
  mutex_.lock();
}

Status DBImpl::Recover(VersionEdit* edit, bool* save_manifest) {
  Status s = env::CreateDir(dbname_);
  if (!s.ok() && !env::FileExists(dbname_)) {
    return s;
  }

  s = env::LockFile(LockFileName(dbname_), &db_lock_);
  if (!s.ok()) {
    return s;
  }

  if (!env::FileExists(CurrentFileName(dbname_))) {
    if (options_.create_if_missing) {
      s = NewDB();
      if (!s.ok()) {
        return s;
      }
    } else {
      return Status::InvalidArgument(dbname_,
                                     "does not exist (create_if_missing is false)");
    }
  } else {
    if (options_.error_if_exists) {
      return Status::InvalidArgument(dbname_,
                                     "exists (error_if_exists is true)");
    }
  }

  s = versions_->Recover(save_manifest);
  if (!s.ok()) {
    return s;
  }

  SequenceNumber max_sequence = 0;

  // Recover from all newer WAL files than the one recorded in MANIFEST.
  const uint64_t min_log = versions_->LogNumber();
  const uint64_t prev_log = versions_->PrevLogNumber();
  std::vector<std::string> filenames;
  s = env::GetChildren(dbname_, &filenames);
  if (!s.ok()) {
    return s;
  }

  std::set<uint64_t> expected;
  versions_->AddLiveFiles(&expected);
  uint64_t number = 0;
  FileType type = FileType::kInfoLogFile;
  std::vector<uint64_t> logs;
  for (const std::string& fname : filenames) {
    if (ParseFileName(fname, &number, &type)) {
      expected.erase(number);
      if (type == FileType::kLogFile &&
          ((number >= min_log) || (number == prev_log))) {
        logs.push_back(number);
      }
    }
  }
  if (!expected.empty()) {
    return Status::Corruption("missing SSTable files during recovery");
  }

  std::sort(logs.begin(), logs.end());
  for (size_t i = 0; i < logs.size(); ++i) {
    s = RecoverLogFile(logs[i], (i == logs.size() - 1), save_manifest, edit,
                       &max_sequence);
    if (!s.ok()) {
      return s;
    }
    versions_->MarkFileNumberUsed(logs[i]);
  }

  if (versions_->LastSequence() < max_sequence) {
    versions_->SetLastSequence(max_sequence);
  }

  return Status::OK();
}

Status DBImpl::RecoverLogFile(uint64_t log_number, bool last_log,
                              bool* save_manifest, VersionEdit* edit,
                              SequenceNumber* max_sequence) {
  struct LogReporter final : public wal::Reader::Reporter {
    bool paranoid_checks = false;
    Status* status = nullptr;

    void Corruption(size_t /*bytes*/, const Status& s) override {
      if (paranoid_checks && status->ok()) {
        *status = s;
      }
    }
  };

  std::string fname = LogFileName(dbname_, log_number);
  std::unique_ptr<SequentialFile> file;
  Status status = env::NewSequentialFile(fname, &file);
  if (!status.ok()) {
    return status;
  }

  LogReporter reporter;
  reporter.paranoid_checks = options_.paranoid_checks;
  reporter.status = &status;

  wal::Reader reader(file.get(), &reporter, true /*checksum*/, 0 /*initial_offset*/);

  std::string scratch;
  std::string_view record;
  WriteBatch batch;
  int compactions = 0;
  MemTable* mem = nullptr;

  while (reader.ReadRecord(&record, &scratch) && status.ok()) {
    if (record.size() < WriteBatch::kHeaderSize) {
      reporter.Corruption(record.size(),
                          Status::Corruption("log record too small"));
      continue;
    }
    batch.SetContents(record);

    if (mem == nullptr) {
      mem = new MemTable(internal_comparator_);
      mem->Ref();
    }
    status = InsertInto(&batch, mem);
    if (!status.ok()) {
      break;
    }
    const SequenceNumber last_seq = batch.Sequence() + batch.Count() - 1;
    if (last_seq > *max_sequence) {
      *max_sequence = last_seq;
    }

    if (mem->ApproximateMemoryUsage() > options_.write_buffer_size) {
      ++compactions;
      *save_manifest = true;
      status = WriteLevel0Table(mem, edit, nullptr);
      mem->Unref();
      mem = nullptr;
      if (!status.ok()) {
        break;
      }
    }
  }

  // Keep it simple: flush any remaining recovered entries to L0 so recovery
  // always starts with a clean WAL.
  (void)last_log;
  (void)compactions;
  if (status.ok() && mem != nullptr) {
    *save_manifest = true;
    status = WriteLevel0Table(mem, edit, nullptr);
  }

  if (mem != nullptr) {
    mem->Unref();
  }
  return status;
}

Status DBImpl::WriteLevel0Table(MemTable* mem, VersionEdit* edit,
                                Version* base) {
  const int64_t start_micros = NowMicros();
  FileMetaData meta;
  meta.number = versions_->NewFileNumber();
  pending_outputs_.insert(meta.number);

  Iterator* iter = mem->NewIterator();
  Status s;
  {
    mutex_.unlock();
    s = BuildTable(dbname_, options_, table_cache_.get(), iter, &meta);
    mutex_.lock();
  }
  delete iter;
  pending_outputs_.erase(meta.number);

  // If file_size is 0, the file was deleted and should not be added.
  int level = 0;
  if (s.ok() && meta.file_size > 0) {
    std::string_view min_user_key = meta.smallest.user_key();
    std::string_view max_user_key = meta.largest.user_key();
    if (base != nullptr) {
      level = base->PickLevelForMemTableOutput(min_user_key, max_user_key);
    }
    edit->AddFile(level, meta.number, meta.file_size, meta.smallest,
                  meta.largest);
  }

  CompactionStats stats;
  stats.micros = NowMicros() - start_micros;
  stats.bytes_written = static_cast<int64_t>(meta.file_size);
  stats_[level].Add(stats);
  return s;
}

void DBImpl::CompactMemTable() {
  assert(imm_ != nullptr);

  VersionEdit edit;
  Version* base = versions_->current();
  base->Ref();
  Status s = WriteLevel0Table(imm_, &edit, base);
  base->Unref();

  if (s.ok() && shutting_down_.load(std::memory_order_acquire)) {
    s = Status::IOError("Deleting DB during memtable compaction");
  }

  if (s.ok()) {
    edit.SetPrevLogNumber(0);
    edit.SetLogNumber(logfile_number_);
    s = versions_->LogAndApply(&edit, &mutex_);
  }

  if (s.ok()) {
    imm_->Unref();
    imm_ = nullptr;
    has_imm_ = false;
    DeleteObsoleteFiles();
  } else {
    RecordBackgroundError(s);
  }
}

void DBImpl::BackgroundCompaction() {
  if (imm_ != nullptr) {
    CompactMemTable();
    return;
  }

  Compaction* c = nullptr;
  const bool is_manual = (manual_compaction_ != nullptr);
  InternalKey manual_end;
  if (is_manual) {
    ManualCompaction* m = manual_compaction_;
    c = versions_->CompactRange(m->level, m->begin, m->end);
    m->done = (c == nullptr);
    if (c != nullptr) {
      manual_end = c->input(0, c->num_input_files(0) - 1)->largest;
    }
  } else {
    c = versions_->PickCompaction();
  }

  Status status;
  if (c == nullptr) {
    // Nothing to do.
  } else if (!is_manual && c->IsTrivialMove()) {
    // Move single file directly to level + 1.
    assert(c->num_input_files(0) == 1);
    FileMetaData* f = c->input(0, 0);
    c->edit()->RemoveFile(c->level(), f->number);
    c->edit()->AddFile(c->level() + 1, f->number, f->file_size, f->smallest,
                       f->largest);
    status = versions_->LogAndApply(c->edit(), &mutex_);
    if (!status.ok()) {
      RecordBackgroundError(status);
    }
  } else {
    auto* compact = new CompactionState(c);
    status = DoCompactionWork(compact);
    if (!status.ok()) {
      RecordBackgroundError(status);
    }
    CleanupCompaction(compact);
    c->ReleaseInputs();
    DeleteObsoleteFiles();
  }
  delete c;

  if (status.ok()) {
    // Done.
  } else if (shutting_down_.load(std::memory_order_acquire)) {
    // Ignore errors during shutdown.
  }

  if (is_manual) {
    ManualCompaction* m = manual_compaction_;
    if (!status.ok()) {
      m->done = true;
    }
    if (!m->done) {
      m->tmp_storage = manual_end;
      m->begin = &m->tmp_storage;
    }
    manual_compaction_ = nullptr;
  }
}

void DBImpl::CleanupCompaction(CompactionState* compact) {
  if (compact->builder != nullptr) {
    compact->builder->Abandon();
    compact->builder.reset();
  }
  compact->outfile.reset();
  for (const auto& out : compact->outputs) {
    pending_outputs_.erase(out.number);
  }
  delete compact;
}

Status DBImpl::OpenCompactionOutputFile(CompactionState* compact) {
  assert(compact != nullptr);
  assert(compact->builder == nullptr);
  uint64_t file_number = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    file_number = versions_->NewFileNumber();
    pending_outputs_.insert(file_number);
    CompactionState::Output out;
    out.number = file_number;
    compact->outputs.push_back(out);
  }

  std::string fname = TableFileName(dbname_, file_number);
  Status s = env::NewWritableFile(fname, &compact->outfile);
  if (s.ok()) {
    compact->builder =
        std::make_unique<TableBuilder>(options_, compact->outfile.get());
  }
  return s;
}

Status DBImpl::FinishCompactionOutputFile(CompactionState* compact,
                                          Iterator* input) {
  assert(compact != nullptr);
  assert(compact->outfile != nullptr);
  assert(compact->builder != nullptr);

  const uint64_t output_number = compact->current_output()->number;
  assert(output_number != 0);

  Status s = input->status();
  const uint64_t current_entries = compact->builder->NumEntries();
  if (s.ok()) {
    s = compact->builder->Finish();
  } else {
    compact->builder->Abandon();
  }
  const uint64_t current_bytes = compact->builder->FileSize();
  compact->current_output()->file_size = current_bytes;
  compact->total_bytes += current_bytes;
  compact->builder.reset();

  if (s.ok()) {
    s = compact->outfile->Sync();
  }
  if (s.ok()) {
    s = compact->outfile->Close();
  }
  compact->outfile.reset();

  if (s.ok() && current_entries > 0) {
    std::unique_ptr<Iterator> iter(
        table_cache_->NewIterator(ReadOptions(), output_number, current_bytes));
    s = iter->status();
  }
  return s;
}

Status DBImpl::InstallCompactionResults(CompactionState* compact) {
  compact->compaction->AddInputDeletions(compact->compaction->edit());
  const int level = compact->compaction->level();
  for (const auto& out : compact->outputs) {
    compact->compaction->edit()->AddFile(level + 1, out.number, out.file_size,
                                         out.smallest, out.largest);
  }
  return versions_->LogAndApply(compact->compaction->edit(), &mutex_);
}

Status DBImpl::DoCompactionWork(CompactionState* compact) {
  const int64_t start_micros = NowMicros();
  int64_t imm_micros = 0;

  if (snapshots_.empty()) {
    compact->smallest_snapshot = versions_->LastSequence();
  } else {
    compact->smallest_snapshot = snapshots_.oldest()->sequence_number();
  }

  std::unique_ptr<Iterator> input(
      versions_->MakeInputIterator(compact->compaction));

  mutex_.unlock();

  input->SeekToFirst();
  Status status;
  ParsedInternalKey ikey;
  std::string current_user_key;
  bool has_current_user_key = false;
  SequenceNumber last_sequence_for_key = kMaxSequenceNumber;

  while (input->Valid() && !shutting_down_.load(std::memory_order_acquire)) {
    // Prioritize immutable memtable flush work.
    if (has_imm_) {
      const int64_t imm_start = NowMicros();
      std::lock_guard<std::mutex> lock(mutex_);
      if (imm_ != nullptr) {
        CompactMemTable();
        background_work_finished_signal_.notify_all();
      }
      imm_micros += (NowMicros() - imm_start);
    }

    std::string_view key = input->key();
    if (compact->compaction->ShouldStopBefore(key) &&
        compact->builder != nullptr) {
      status = FinishCompactionOutputFile(compact, input.get());
      if (!status.ok()) {
        break;
      }
    }

    bool drop = false;
    if (!ParseInternalKey(key, &ikey)) {
      current_user_key.clear();
      has_current_user_key = false;
      last_sequence_for_key = kMaxSequenceNumber;
    } else {
      if (!has_current_user_key || ikey.user_key != current_user_key) {
        current_user_key.assign(ikey.user_key.data(), ikey.user_key.size());
        has_current_user_key = true;
        last_sequence_for_key = kMaxSequenceNumber;
      }

      if (last_sequence_for_key <= compact->smallest_snapshot) {
        // Hidden by an entry that is visible to all snapshots.
        drop = true;
      } else if (ikey.type == ValueType::kDeletion &&
                 ikey.sequence <= compact->smallest_snapshot &&
                 compact->compaction->IsBaseLevelForKey(ikey.user_key)) {
        // Tombstone is not visible to any live snapshot and no older data
        // exists in deeper levels.
        drop = true;
      }

      last_sequence_for_key = ikey.sequence;
    }

    if (!drop) {
      if (compact->builder == nullptr) {
        status = OpenCompactionOutputFile(compact);
        if (!status.ok()) {
          break;
        }
      }
      if (compact->builder->NumEntries() == 0) {
        compact->current_output()->smallest.DecodeFrom(key);
      }
      compact->current_output()->largest.DecodeFrom(key);
      compact->builder->Add(key, input->value());

      if (compact->builder->FileSize() >=
          compact->compaction->MaxOutputFileSize()) {
        status = FinishCompactionOutputFile(compact, input.get());
        if (!status.ok()) {
          break;
        }
      }
    }

    input->Next();
  }

  if (status.ok() && shutting_down_.load(std::memory_order_acquire)) {
    status = Status::IOError("Deleting DB during compaction");
  }
  if (status.ok() && compact->builder != nullptr) {
    status = FinishCompactionOutputFile(compact, input.get());
  }
  if (status.ok()) {
    status = input->status();
  }
  input.reset();

  CompactionStats stats;
  stats.micros = NowMicros() - start_micros - imm_micros;
  for (int which = 0; which < 2; ++which) {
    for (int i = 0; i < compact->compaction->num_input_files(which); ++i) {
      stats.bytes_read +=
          static_cast<int64_t>(compact->compaction->input(which, i)->file_size);
    }
  }
  for (const auto& out : compact->outputs) {
    stats.bytes_written += static_cast<int64_t>(out.file_size);
  }

  mutex_.lock();
  stats_[compact->compaction->level() + 1].Add(stats);

  if (status.ok()) {
    status = InstallCompactionResults(compact);
  }
  if (!status.ok()) {
    RecordBackgroundError(status);
  }
  return status;
}

Status DBImpl::MakeRoomForWrite(bool force) {
  assert(!writers_.empty());
  bool allow_delay = !force;
  Status s;
  std::unique_lock<std::mutex> lock(mutex_, std::adopt_lock);
  while (true) {
    if (!bg_error_.ok()) {
      s = bg_error_;
      break;
    } else if (allow_delay &&
               versions_->NumLevelFiles(0) >=
                   options_.l0_slowdown_writes_trigger) {
      lock.unlock();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      allow_delay = false;
      lock.lock();
    } else if (!force &&
               mem_->ApproximateMemoryUsage() <= options_.write_buffer_size) {
      break;
    } else if (imm_ != nullptr) {
      background_work_finished_signal_.wait(lock);
    } else if (versions_->NumLevelFiles(0) >= options_.l0_stop_writes_trigger) {
      background_work_finished_signal_.wait(lock);
    } else {
      assert(versions_->PrevLogNumber() == 0);
      uint64_t new_log_number = versions_->NewFileNumber();
      std::unique_ptr<WritableFile> lfile;
      s = env::NewWritableFile(LogFileName(dbname_, new_log_number), &lfile);
      if (!s.ok()) {
        versions_->ReuseFileNumber(new_log_number);
        break;
      }

      log_.reset();
      logfile_.reset();
      logfile_number_ = new_log_number;
      logfile_ = std::move(lfile);
      log_ = std::make_unique<wal::Writer>(logfile_.get());
      imm_ = mem_;
      has_imm_ = true;
      mem_ = new MemTable(internal_comparator_);
      mem_->Ref();
      force = false;
      MaybeScheduleCompaction();
    }
  }
  lock.release();  // Caller owns mutex_ lock.
  return s;
}

WriteBatch* DBImpl::BuildBatchGroup(Writer** last_writer) {
  assert(!writers_.empty());
  Writer* first = writers_.front();
  WriteBatch* result = first->batch;
  assert(result != nullptr);

  size_t size = first->batch->ApproximateSize();
  size_t max_size = 1 << 20;
  if (size <= (128 << 10)) {
    max_size = size + (128 << 10);
  }

  *last_writer = first;
  auto iter = writers_.begin();
  ++iter;
  for (; iter != writers_.end(); ++iter) {
    Writer* w = *iter;
    if (w->sync && !first->sync) {
      break;
    }
    if (w->batch != nullptr) {
      size += w->batch->ApproximateSize();
      if (size > max_size) {
        break;
      }
      if (result == first->batch) {
        result = &tmp_batch_;
        assert(result->Count() == 0);
        result->Append(*first->batch);
      }
      result->Append(*w->batch);
    }
    *last_writer = w;
  }
  return result;
}

Status DBImpl::Put(const WriteOptions& options, std::string_view key,
                   std::string_view value) {
  WriteBatch batch;
  batch.Put(key, value);
  return Write(options, &batch);
}

Status DBImpl::Delete(const WriteOptions& options, std::string_view key) {
  WriteBatch batch;
  batch.Delete(key);
  return Write(options, &batch);
}

Status DBImpl::Write(const WriteOptions& options, WriteBatch* updates) {
  Writer w(&mutex_);
  w.batch = updates;
  w.sync = options.sync;
  w.done = false;

  std::unique_lock<std::mutex> lock(mutex_);
  writers_.push_back(&w);
  while (!w.done && &w != writers_.front()) {
    w.cv.wait(lock);
  }
  if (w.done) {
    return w.status;
  }

  Status status = MakeRoomForWrite(updates == nullptr);
  uint64_t last_sequence = versions_->LastSequence();
  Writer* last_writer = &w;
  if (status.ok() && updates != nullptr) {
    WriteBatch* write_batch = BuildBatchGroup(&last_writer);
    write_batch->SetSequence(last_sequence + 1);
    last_sequence += write_batch->Count();

    // Release mutex during WAL write & memtable insertion.
    {
      lock.unlock();
      status = log_->AddRecord(write_batch->Contents());
      bool sync_error = false;
      if (status.ok() && options.sync) {
        status = logfile_->Sync();
        if (!status.ok()) {
          sync_error = true;
        }
      }
      if (status.ok()) {
        status = InsertInto(write_batch, mem_);
      }
      lock.lock();
      if (sync_error) {
        RecordBackgroundError(status);
      }
    }
    if (write_batch == &tmp_batch_) tmp_batch_.Clear();
    versions_->SetLastSequence(last_sequence);
  }

  while (true) {
    Writer* ready = writers_.front();
    writers_.pop_front();
    if (ready != &w) {
      ready->status = status;
      ready->done = true;
      ready->cv.notify_one();
    }
    if (ready == last_writer) break;
  }

  if (!writers_.empty()) {
    writers_.front()->cv.notify_one();
  }

  return status;
}

Status DBImpl::Get(const ReadOptions& options, std::string_view key,
                   std::string* value) {
  Status s;
  SequenceNumber snapshot = 0;
  MemTable* mem = nullptr;
  MemTable* imm = nullptr;
  Version* current = nullptr;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (options.snapshot != nullptr) {
      snapshot = static_cast<const SnapshotImpl*>(options.snapshot)
                     ->sequence_number();
    } else {
      snapshot = versions_->LastSequence();
    }

    mem = mem_;
    imm = imm_;
    current = versions_->current();
    mem->Ref();
    if (imm != nullptr) imm->Ref();
    current->Ref();
  }

  bool have_stat_update = false;
  Version::GetStats stats;

  {
    LookupKey lkey(key, snapshot);
    if (mem->Get(lkey, value, &s)) {
      // Found value or deletion tombstone in active memtable.
    } else if (imm != nullptr && imm->Get(lkey, value, &s)) {
      // Found value or deletion tombstone in immutable memtable.
    } else {
      s = current->Get(options, lkey, value, &stats);
      have_stat_update = true;
    }
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (have_stat_update && current->UpdateStats(stats)) {
      MaybeScheduleCompaction();
    }
    mem->Unref();
    if (imm != nullptr) imm->Unref();
    current->Unref();
  }
  return s;
}

static void CleanupIteratorState(void* arg1, void* arg2) {
  auto* db = reinterpret_cast<DBImpl*>(arg1);
  auto* mem = reinterpret_cast<MemTable*>(arg2);
  if (mem != nullptr) {
    std::lock_guard<std::mutex> lock(db->mutex());
    mem->Unref();
  }
}

Iterator* DBImpl::NewInternalIterator(const ReadOptions& options,
                                      SequenceNumber* latest_snapshot,
                                      uint32_t* seed) {
  std::lock_guard<std::mutex> lock(mutex_);
  *latest_snapshot = versions_->LastSequence();
  *seed = ++seed_;

  std::vector<Iterator*> list;
  list.push_back(mem_->NewIterator());
  mem_->Ref();
  MemTable* imm = imm_;
  if (imm != nullptr) {
    list.push_back(imm->NewIterator());
    imm->Ref();
  }
  Version* current = versions_->current();
  current->Ref();
  current->AddIterators(options, &list);

  Iterator* internal_iter = NewMergingIterator(
      &internal_comparator_, list.data(), static_cast<int>(list.size()));

  internal_iter->RegisterCleanup(
      [](void* arg1, void* arg2) {
        auto* v = reinterpret_cast<Version*>(arg1);
        auto* db = reinterpret_cast<DBImpl*>(arg2);
        std::lock_guard<std::mutex> lock(db->mutex());
        v->Unref();
      },
      current, this);
  internal_iter->RegisterCleanup(CleanupIteratorState, this, mem_);
  if (imm != nullptr) {
    internal_iter->RegisterCleanup(CleanupIteratorState, this, imm);
  }
  return internal_iter;
}

Iterator* DBImpl::NewIterator(const ReadOptions& options) {
  SequenceNumber latest_snapshot = 0;
  uint32_t seed = 0;
  Iterator* iter = NewInternalIterator(options, &latest_snapshot, &seed);
  return NewDBIterator(
      this, &internal_comparator_, iter,
      (options.snapshot != nullptr
           ? static_cast<const SnapshotImpl*>(options.snapshot)
                 ->sequence_number()
           : latest_snapshot),
      seed);
}

const Snapshot* DBImpl::GetSnapshot() {
  std::lock_guard<std::mutex> lock(mutex_);
  return snapshots_.New(versions_->LastSequence());
}

void DBImpl::ReleaseSnapshot(const Snapshot* snapshot) {
  std::lock_guard<std::mutex> lock(mutex_);
  snapshots_.Delete(static_cast<const SnapshotImpl*>(snapshot));
}

bool DBImpl::GetProperty(std::string_view property, std::string* value) {
  value->clear();
  std::lock_guard<std::mutex> lock(mutex_);

  constexpr std::string_view kPrefix = "forge.";
  if (property.substr(0, kPrefix.size()) != kPrefix) {
    return false;
  }
  std::string_view sub = property.substr(kPrefix.size());

  constexpr std::string_view kNumFilesPrefix = "num-files-at-level";
  if (sub.substr(0, kNumFilesPrefix.size()) == kNumFilesPrefix) {
    std::string level_str(sub.substr(kNumFilesPrefix.size()));
    char* end = nullptr;
    long level = std::strtol(level_str.c_str(), &end, 10);
    if (level_str.empty() || end != level_str.c_str() + level_str.size() ||
        level < 0 || level >= config::kNumLevels) {
      return false;
    }
    *value = std::to_string(versions_->NumLevelFiles(static_cast<int>(level)));
    return true;
  }

  if (sub == "stats") {
    std::ostringstream oss;
    oss << "                               Compactions\n"
        << "Level  Files Size(MB) Time(sec) Read(MB) Write(MB)\n"
        << "--------------------------------------------------\n";
    char buf[200];
    for (int level = 0; level < config::kNumLevels; ++level) {
      int files = versions_->NumLevelFiles(level);
      if (stats_[level].micros > 0 || files > 0) {
        std::snprintf(buf, sizeof(buf),
                      "%3d %8d %8.2f %9.3f %8.2f %9.2f\n", level, files,
                      versions_->NumLevelBytes(level) / 1048576.0,
                      stats_[level].micros / 1e6,
                      stats_[level].bytes_read / 1048576.0,
                      stats_[level].bytes_written / 1048576.0);
        oss << buf;
      }
    }
    *value = oss.str();
    return true;
  }

  if (sub == "sstables") {
    *value = versions_->current()->DebugString();
    return true;
  }

  if (sub == "approximate-memory-usage") {
    size_t total_usage = 0;
    if (options_.block_cache != nullptr) {
      total_usage += options_.block_cache->TotalCharge();
    }
    if (mem_ != nullptr) {
      total_usage += mem_->ApproximateMemoryUsage();
    }
    if (imm_ != nullptr) {
      total_usage += imm_->ApproximateMemoryUsage();
    }
    *value = std::to_string(total_usage);
    return true;
  }

  return false;
}

void DBImpl::ApproximateSizes(const Range* ranges, int n, uint64_t* sizes) {
  Version* v = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    v = versions_->current();
    v->Ref();
  }

  for (int i = 0; i < n; ++i) {
    InternalKey k1(ranges[i].start, kMaxSequenceNumber, kValueTypeForSeek);
    InternalKey k2(ranges[i].limit, kMaxSequenceNumber, kValueTypeForSeek);
    uint64_t start = versions_->ApproximateOffsetOf(v, k1);
    uint64_t limit = versions_->ApproximateOffsetOf(v, k2);
    sizes[i] = (limit >= start ? limit - start : 0);
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    v->Unref();
  }
}

void DBImpl::CompactSingleLevel(int level, const std::string_view* begin,
                                const std::string_view* end) {
  InternalKey begin_storage;
  InternalKey end_storage;
  auto manual = std::make_unique<ManualCompaction>();
  manual->level = level;
  manual->done = false;
  if (begin == nullptr) {
    manual->begin = nullptr;
  } else {
    begin_storage = InternalKey(*begin, kMaxSequenceNumber, kValueTypeForSeek);
    manual->begin = &begin_storage;
  }
  if (end == nullptr) {
    manual->end = nullptr;
  } else {
    end_storage = InternalKey(*end, 0, static_cast<ValueType>(0));
    manual->end = &end_storage;
  }

  std::unique_lock<std::mutex> lock(mutex_);
  while (!manual->done && !shutting_down_.load(std::memory_order_acquire) &&
         bg_error_.ok()) {
    if (manual_compaction_ == nullptr) {
      manual_compaction_ = manual.get();
      MaybeScheduleCompaction();
    }
    background_work_finished_signal_.wait(lock);
  }
  if (manual_compaction_ == manual.get()) {
    manual_compaction_ = nullptr;
  }
}

void DBImpl::CompactRange(const std::string_view* begin,
                          const std::string_view* end) {
  int max_level_with_files = 1;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    Version* base = versions_->current();
    for (int level = 1; level < config::kNumLevels; ++level) {
      if (base->OverlapInLevel(level, begin, end)) {
        max_level_with_files = level;
      }
    }
  }

  Flush();
  for (int level = 0; level < max_level_with_files; ++level) {
    CompactSingleLevel(level, begin, end);
  }
}

Status DBImpl::Flush() {
  Writer w(&mutex_);
  w.batch = nullptr;
  w.sync = false;
  w.done = false;

  std::unique_lock<std::mutex> lock(mutex_);
  if (mem_->ApproximateMemoryUsage() == 0 && imm_ == nullptr) {
    return bg_error_;
  }
  writers_.push_back(&w);
  while (!w.done && &w != writers_.front()) {
    w.cv.wait(lock);
  }
  if (w.done) {
    return w.status;
  }

  Status status = MakeRoomForWrite(true /* force */);
  while (true) {
    Writer* ready = writers_.front();
    writers_.pop_front();
    if (ready != &w) {
      ready->status = status;
      ready->done = true;
      ready->cv.notify_one();
    } else {
      break;
    }
  }
  if (!writers_.empty()) {
    writers_.front()->cv.notify_one();
  }

  if (status.ok()) {
    // Wait until the rotated immutable memtable has been flushed to L0.
    while (imm_ != nullptr && bg_error_.ok() &&
           !shutting_down_.load(std::memory_order_acquire)) {
      background_work_finished_signal_.wait(lock);
    }
    if (!bg_error_.ok()) {
      status = bg_error_;
    }
  }
  return status;
}

Status DB::Open(const Options& options, const std::string& name, DB** dbptr) {
  *dbptr = nullptr;
  auto* impl = new DBImpl(options, name);
  std::unique_lock<std::mutex> lock(impl->mutex_);

  VersionEdit edit;
  bool save_manifest = false;
  Status s = impl->Recover(&edit, &save_manifest);
  if (s.ok() && impl->mem_ == nullptr) {
    uint64_t new_log_number = impl->versions_->NewFileNumber();
    std::unique_ptr<WritableFile> lfile;
    s = env::NewWritableFile(LogFileName(name, new_log_number), &lfile);
    if (s.ok()) {
      edit.SetLogNumber(new_log_number);
      impl->logfile_ = std::move(lfile);
      impl->logfile_number_ = new_log_number;
      impl->log_ = std::make_unique<wal::Writer>(impl->logfile_.get());
      impl->mem_ = new MemTable(impl->internal_comparator_);
      impl->mem_->Ref();
    }
  }
  if (s.ok() && save_manifest) {
    edit.SetPrevLogNumber(0);
    edit.SetLogNumber(impl->logfile_number_);
    s = impl->versions_->LogAndApply(&edit, &impl->mutex_);
  }
  if (s.ok()) {
    impl->DeleteObsoleteFiles();
    impl->MaybeScheduleCompaction();
  }
  lock.unlock();

  if (s.ok()) {
    *dbptr = impl;
  } else {
    delete impl;
  }
  return s;
}

Status DB::Open(const Options& options, const std::string& name,
                std::unique_ptr<DB>* dbptr) {
  DB* raw = nullptr;
  Status s = Open(options, name, &raw);
  if (s.ok()) {
    dbptr->reset(raw);
  } else {
    dbptr->reset();
  }
  return s;
}

Status DestroyDB(const std::string& name, const Options& /*options*/) {
  std::vector<std::string> filenames;
  Status result = env::GetChildren(name, &filenames);
  if (!result.ok()) {
    // If directory doesn't exist, nothing to destroy.
    return Status::OK();
  }

  FileLock* lock = nullptr;
  const std::string lockname = LockFileName(name);
  result = env::LockFile(lockname, &lock);
  if (result.ok()) {
    uint64_t number = 0;
    FileType type = FileType::kInfoLogFile;
    for (const std::string& fname : filenames) {
      if (ParseFileName(fname, &number, &type) &&
          type != FileType::kDBLockFile) {
        Status del = env::DeleteFile(name + "/" + fname);
        if (result.ok() && !del.ok()) {
          result = del;
        }
      }
    }
    env::UnlockFile(lock);
    env::DeleteFile(lockname);
    env::DeleteDir(name);
  }
  return result;
}

}  // namespace forge
