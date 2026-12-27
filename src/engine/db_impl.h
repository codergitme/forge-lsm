#ifndef FORGE_ENGINE_DB_IMPL_H_
#define FORGE_ENGINE_DB_IMPL_H_

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "engine/snapshot_impl.h"
#include "engine/version_set.h"
#include "forge/db.h"
#include "forge/options.h"
#include "forge/status.h"
#include "util/internal_key.h"

namespace forge {

class FileLock;
class MemTable;
class TableBuilder;
class TableCache;
class WritableFile;

namespace wal {
class Writer;
}  // namespace wal

/// Concrete LSM-tree database implementation supporting concurrent reads/writes,
/// WAL durability, MVCC snapshots, and background leveled compaction.
class DBImpl final : public DB {
 public:
  DBImpl(const Options& options, const std::string& dbname);
  ~DBImpl() override;

  DBImpl(const DBImpl&) = delete;
  DBImpl& operator=(const DBImpl&) = delete;

  // DB interface
  Status Put(const WriteOptions& options, std::string_view key,
             std::string_view value) override;
  Status Delete(const WriteOptions& options, std::string_view key) override;
  Status Write(const WriteOptions& options, WriteBatch* updates) override;
  Status Get(const ReadOptions& options, std::string_view key,
             std::string* value) override;
  Iterator* NewIterator(const ReadOptions& options) override;
  const Snapshot* GetSnapshot() override;
  void ReleaseSnapshot(const Snapshot* snapshot) override;
  bool GetProperty(std::string_view property, std::string* value) override;
  void ApproximateSizes(const Range* ranges, int n, uint64_t* sizes) override;
  void CompactRange(const std::string_view* begin,
                    const std::string_view* end) override;
  Status Flush() override;

  // Internal helpers called by DB::Open()
  Status Recover(VersionEdit* edit, bool* save_manifest);
  void DeleteObsoleteFiles();
  void MaybeScheduleCompaction();

  std::mutex& mutex() { return mutex_; }
  VersionSet* versions() const { return versions_.get(); }

 private:
  friend class DB;

  struct Writer;
  struct CompactionStats {
    int64_t micros = 0;
    int64_t bytes_read = 0;
    int64_t bytes_written = 0;

    void Add(const CompactionStats& c) {
      micros += c.micros;
      bytes_read += c.bytes_read;
      bytes_written += c.bytes_written;
    }
  };

  struct CompactionState {
    struct Output {
      uint64_t number = 0;
      uint64_t file_size = 0;
      InternalKey smallest;
      InternalKey largest;
    };

    explicit CompactionState(Compaction* c) : compaction(c) {}
    ~CompactionState();

    Compaction* const compaction;
    SequenceNumber smallest_snapshot = 0;
    std::vector<Output> outputs;
    std::unique_ptr<WritableFile> outfile;
    std::unique_ptr<TableBuilder> builder;
    uint64_t total_bytes = 0;

    Output* current_output() { return &outputs[outputs.size() - 1]; }
  };

  struct ManualCompaction {
    int level = 0;
    bool done = false;
    const InternalKey* begin = nullptr;
    const InternalKey* end = nullptr;
    InternalKey tmp_storage;
  };

  Status NewDB();
  Status RecoverLogFile(uint64_t log_number, bool last_log, bool* save_manifest,
                        VersionEdit* edit, SequenceNumber* max_sequence);
  Status WriteLevel0Table(MemTable* mem, VersionEdit* edit, Version* base);
  Status MakeRoomForWrite(bool force);
  WriteBatch* BuildBatchGroup(Writer** last_writer);
  void RecordBackgroundError(const Status& s);

  // Background compaction loop and workers
  void BackgroundThreadMain();
  void BackgroundCall();
  void BackgroundCompaction();
  void CompactMemTable();
  Status DoCompactionWork(CompactionState* compact);
  Status OpenCompactionOutputFile(CompactionState* compact);
  Status FinishCompactionOutputFile(CompactionState* compact, Iterator* input);
  Status InstallCompactionResults(CompactionState* compact);
  void CleanupCompaction(CompactionState* compact);
  void CompactSingleLevel(int level, const std::string_view* begin,
                          const std::string_view* end);

  Iterator* NewInternalIterator(const ReadOptions& options,
                                SequenceNumber* latest_snapshot,
                                uint32_t* seed);

  // Constant after construction
  const InternalKeyComparator internal_comparator_;
  const Options options_;
  const std::string dbname_;
  std::unique_ptr<TableCache> table_cache_;
  FileLock* db_lock_ = nullptr;

  // State protected by mutex_
  std::mutex mutex_;
  std::atomic<bool> shutting_down_{false};
  std::condition_variable background_work_finished_signal_;
  std::condition_variable background_work_cv_;
  std::thread background_thread_;
  bool background_compaction_scheduled_ = false;
  bool has_imm_ = false;  // True when imm_ != nullptr (for lock-free checks).

  MemTable* mem_ = nullptr;
  MemTable* imm_ = nullptr;
  std::unique_ptr<WritableFile> logfile_;
  uint64_t logfile_number_ = 0;
  std::unique_ptr<wal::Writer> log_;
  uint32_t seed_ = 0;

  std::deque<Writer*> writers_;
  WriteBatch tmp_batch_;
  SnapshotList snapshots_;
  std::set<uint64_t> pending_outputs_;
  ManualCompaction* manual_compaction_ = nullptr;
  std::unique_ptr<VersionSet> versions_;
  Status bg_error_;
  CompactionStats stats_[config::kNumLevels];
};

}  // namespace forge

#endif  // FORGE_ENGINE_DB_IMPL_H_
