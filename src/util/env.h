#ifndef FORGE_UTIL_ENV_H_
#define FORGE_UTIL_ENV_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "forge/status.h"

namespace forge {

/// Interface for sequentially reading a file.
/// Requires external synchronization for concurrent access.
class SequentialFile {
 public:
  SequentialFile() = default;
  virtual ~SequentialFile() = default;

  SequentialFile(const SequentialFile&) = delete;
  SequentialFile& operator=(const SequentialFile&) = delete;

  /// Reads up to `n` bytes from the file. `*result` is set to the data read
  /// (which may reference `scratch[0..n-1]`). Returns OK on success or EOF.
  virtual Status Read(size_t n, std::string_view* result, char* scratch) = 0;

  /// Skips `n` bytes forward in the file.
  virtual Status Skip(uint64_t n) = 0;
};

/// Interface for randomly reading from a file.
/// Safe for concurrent use from multiple threads.
class RandomAccessFile {
 public:
  RandomAccessFile() = default;
  virtual ~RandomAccessFile() = default;

  RandomAccessFile(const RandomAccessFile&) = delete;
  RandomAccessFile& operator=(const RandomAccessFile&) = delete;

  /// Reads up to `n` bytes starting at `offset`. `*result` is set to the data
  /// read (which may reference `scratch[0..n-1]`).
  virtual Status Read(uint64_t offset, size_t n, std::string_view* result,
                      char* scratch) const = 0;
};

/// Interface for sequential buffered writes to a file.
/// Requires external synchronization for concurrent access.
class WritableFile {
 public:
  WritableFile() = default;
  virtual ~WritableFile() = default;

  WritableFile(const WritableFile&) = delete;
  WritableFile& operator=(const WritableFile&) = delete;

  virtual Status Append(std::string_view data) = 0;
  virtual Status Close() = 0;
  virtual Status Flush() = 0;
  virtual Status Sync() = 0;
};

/// Opaque handle representing an exclusive OS file lock.
class FileLock {
 public:
  FileLock() = default;
  virtual ~FileLock() = default;

  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;
};

namespace env {

Status NewSequentialFile(const std::string& fname,
                         std::unique_ptr<SequentialFile>* result);

Status NewRandomAccessFile(const std::string& fname,
                           std::unique_ptr<RandomAccessFile>* result);

Status NewWritableFile(const std::string& fname,
                       std::unique_ptr<WritableFile>* result);

Status NewAppendableFile(const std::string& fname,
                         std::unique_ptr<WritableFile>* result);

bool FileExists(const std::string& fname);

Status GetChildren(const std::string& dir, std::vector<std::string>* result);

Status DeleteFile(const std::string& fname);

Status CreateDir(const std::string& dirname);

Status DeleteDir(const std::string& dirname);

Status GetFileSize(const std::string& fname, uint64_t* file_size);

Status RenameFile(const std::string& src, const std::string& target);

Status SyncDir(const std::string& dirname);

Status LockFile(const std::string& fname, FileLock** lock);

Status UnlockFile(FileLock* lock);

}  // namespace env

/// Writes `data` to `fname` without fsync.
Status WriteStringToFile(std::string_view data, const std::string& fname);

/// Writes `data` to `fname` and calls fsync() before closing.
Status WriteStringToFileSync(std::string_view data, const std::string& fname);

/// Reads the entire contents of `fname` into `*data`.
Status ReadFileToString(const std::string& fname, std::string* data);

}  // namespace forge

#endif  // FORGE_UTIL_ENV_H_
