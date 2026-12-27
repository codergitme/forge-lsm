#include "util/env.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>

namespace forge {

namespace {

Status PosixError(const std::string& context, int error_number) {
  if (error_number == ENOENT) {
    return Status::NotFound(context, std::strerror(error_number));
  }
  return Status::IOError(context, std::strerror(error_number));
}

constexpr size_t kWritableFileBufferSize = 65536;

// Tracks files locked within the current process because POSIX fcntl locks
// are per-process and would silently succeed if acquired twice in the same PID.
class PosixLockTable {
 public:
  bool Insert(const std::string& fname) {
    std::lock_guard<std::mutex> lock(mu_);
    return locked_files_.insert(fname).second;
  }

  void Remove(const std::string& fname) {
    std::lock_guard<std::mutex> lock(mu_);
    locked_files_.erase(fname);
  }

 private:
  std::mutex mu_;
  std::set<std::string> locked_files_;
};

PosixLockTable& GlobalLockTable() {
  static PosixLockTable table;
  return table;
}

int LockOrUnlock(int fd, bool lock) {
  errno = 0;
  struct flock file_lock_info{};
  file_lock_info.l_type = (lock ? F_WRLCK : F_UNLCK);
  file_lock_info.l_whence = SEEK_SET;
  file_lock_info.l_start = 0;
  file_lock_info.l_len = 0;  // Lock entire file.
  return ::fcntl(fd, F_SETLK, &file_lock_info);
}

class PosixSequentialFile final : public SequentialFile {
 public:
  PosixSequentialFile(std::string filename, int fd)
      : fd_(fd), filename_(std::move(filename)) {}

  ~PosixSequentialFile() override { ::close(fd_); }

  Status Read(size_t n, std::string_view* result, char* scratch) override {
    Status status;
    while (true) {
      const ssize_t read_size = ::read(fd_, scratch, n);
      if (read_size < 0) {
        if (errno == EINTR) {
          continue;
        }
        status = PosixError(filename_, errno);
        break;
      }
      *result = std::string_view(scratch, static_cast<size_t>(read_size));
      break;
    }
    return status;
  }

  Status Skip(uint64_t n) override {
    if (::lseek(fd_, static_cast<off_t>(n), SEEK_CUR) == static_cast<off_t>(-1)) {
      return PosixError(filename_, errno);
    }
    return Status::OK();
  }

 private:
  const int fd_;
  const std::string filename_;
};

class PosixRandomAccessFile final : public RandomAccessFile {
 public:
  PosixRandomAccessFile(std::string filename, int fd)
      : fd_(fd), filename_(std::move(filename)) {}

  ~PosixRandomAccessFile() override { ::close(fd_); }

  Status Read(uint64_t offset, size_t n, std::string_view* result,
              char* scratch) const override {
    Status status;
    size_t total_read = 0;
    while (total_read < n) {
      const ssize_t read_size = ::pread(
          fd_, scratch + total_read, n - total_read,
          static_cast<off_t>(offset + total_read));
      if (read_size < 0) {
        if (errno == EINTR) {
          continue;
        }
        status = PosixError(filename_, errno);
        break;
      }
      if (read_size == 0) {
        break;  // EOF
      }
      total_read += static_cast<size_t>(read_size);
    }
    *result = std::string_view(scratch, total_read);
    return status;
  }

 private:
  const int fd_;
  const std::string filename_;
};

class PosixWritableFile final : public WritableFile {
 public:
  PosixWritableFile(std::string filename, int fd)
      : pos_(0), fd_(fd), filename_(std::move(filename)) {}

  ~PosixWritableFile() override {
    if (fd_ >= 0) {
      (void)Close();
    }
  }

  Status Append(std::string_view data) override {
    size_t write_size = data.size();
    const char* write_data = data.data();

    // Fit as much as possible into the internal buffer.
    const size_t copy_size =
        std::min(write_size, kWritableFileBufferSize - pos_);
    if (copy_size > 0) {
      std::memcpy(buf_ + pos_, write_data, copy_size);
      write_data += copy_size;
      write_size -= copy_size;
      pos_ += copy_size;
    }
    if (write_size == 0) {
      return Status::OK();
    }

    // Buffer is full; flush before writing the remainder.
    Status status = FlushBuffer();
    if (!status.ok()) {
      return status;
    }

    // Small remainders go into the fresh buffer; large ones write directly.
    if (write_size < kWritableFileBufferSize) {
      std::memcpy(buf_, write_data, write_size);
      pos_ = write_size;
      return Status::OK();
    }
    return WriteUnbuffered(write_data, write_size);
  }

  Status Close() override {
    Status status = FlushBuffer();
    const int close_result = ::close(fd_);
    if (close_result < 0 && status.ok()) {
      status = PosixError(filename_, errno);
    }
    fd_ = -1;
    return status;
  }

  Status Flush() override { return FlushBuffer(); }

  Status Sync() override {
    Status status = FlushBuffer();
    if (!status.ok()) {
      return status;
    }
#if defined(__linux__)
    if (::fdatasync(fd_) != 0) {
      return PosixError(filename_, errno);
    }
#else
    if (::fsync(fd_) != 0) {
      return PosixError(filename_, errno);
    }
#endif
    return Status::OK();
  }

 private:
  Status FlushBuffer() {
    Status status = WriteUnbuffered(buf_, pos_);
    pos_ = 0;
    return status;
  }

  Status WriteUnbuffered(const char* data, size_t size) {
    while (size > 0) {
      const ssize_t write_result = ::write(fd_, data, size);
      if (write_result < 0) {
        if (errno == EINTR) {
          continue;
        }
        return PosixError(filename_, errno);
      }
      data += write_result;
      size -= static_cast<size_t>(write_result);
    }
    return Status::OK();
  }

  char buf_[kWritableFileBufferSize]{};
  size_t pos_;
  int fd_;
  const std::string filename_;
};

class PosixFileLock final : public FileLock {
 public:
  PosixFileLock(int fd, std::string filename)
      : fd_(fd), filename_(std::move(filename)) {}

  int fd() const { return fd_; }
  const std::string& filename() const { return filename_; }

 private:
  const int fd_;
  const std::string filename_;
};

Status DoWriteStringToFile(std::string_view data, const std::string& fname,
                           bool should_sync) {
  std::unique_ptr<WritableFile> file;
  Status s = env::NewWritableFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  s = file->Append(data);
  if (s.ok() && should_sync) {
    s = file->Sync();
  }
  if (s.ok()) {
    s = file->Close();
  }
  file.reset();
  if (!s.ok()) {
    env::DeleteFile(fname);
  }
  return s;
}

}  // namespace

namespace env {

Status NewSequentialFile(const std::string& fname,
                         std::unique_ptr<SequentialFile>* result) {
  const int fd = ::open(fname.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    *result = nullptr;
    return PosixError(fname, errno);
  }
  *result = std::make_unique<PosixSequentialFile>(fname, fd);
  return Status::OK();
}

Status NewRandomAccessFile(const std::string& fname,
                           std::unique_ptr<RandomAccessFile>* result) {
  const int fd = ::open(fname.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    *result = nullptr;
    return PosixError(fname, errno);
  }
  *result = std::make_unique<PosixRandomAccessFile>(fname, fd);
  return Status::OK();
}

Status NewWritableFile(const std::string& fname,
                       std::unique_ptr<WritableFile>* result) {
  const int fd =
      ::open(fname.c_str(), O_TRUNC | O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    *result = nullptr;
    return PosixError(fname, errno);
  }
  *result = std::make_unique<PosixWritableFile>(fname, fd);
  return Status::OK();
}

Status NewAppendableFile(const std::string& fname,
                         std::unique_ptr<WritableFile>* result) {
  const int fd =
      ::open(fname.c_str(), O_APPEND | O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    *result = nullptr;
    return PosixError(fname, errno);
  }
  *result = std::make_unique<PosixWritableFile>(fname, fd);
  return Status::OK();
}

bool FileExists(const std::string& fname) {
  return ::access(fname.c_str(), F_OK) == 0;
}

Status GetChildren(const std::string& dir, std::vector<std::string>* result) {
  result->clear();
  DIR* d = ::opendir(dir.c_str());
  if (d == nullptr) {
    return PosixError(dir, errno);
  }
  struct dirent* entry = nullptr;
  while ((entry = ::readdir(d)) != nullptr) {
    if (std::strcmp(entry->d_name, ".") == 0 ||
        std::strcmp(entry->d_name, "..") == 0) {
      continue;
    }
    result->emplace_back(entry->d_name);
  }
  ::closedir(d);
  return Status::OK();
}

Status DeleteFile(const std::string& fname) {
  if (::unlink(fname.c_str()) != 0) {
    return PosixError(fname, errno);
  }
  return Status::OK();
}

Status CreateDir(const std::string& dirname) {
  if (::mkdir(dirname.c_str(), 0755) != 0) {
    if (errno == EEXIST) {
      return Status::OK();
    }
    return PosixError(dirname, errno);
  }
  return Status::OK();
}

Status DeleteDir(const std::string& dirname) {
  if (::rmdir(dirname.c_str()) != 0) {
    return PosixError(dirname, errno);
  }
  return Status::OK();
}

Status GetFileSize(const std::string& fname, uint64_t* file_size) {
  struct stat sbuf{};
  if (::stat(fname.c_str(), &sbuf) != 0) {
    *file_size = 0;
    return PosixError(fname, errno);
  }
  *file_size = static_cast<uint64_t>(sbuf.st_size);
  return Status::OK();
}

Status RenameFile(const std::string& src, const std::string& target) {
  if (::rename(src.c_str(), target.c_str()) != 0) {
    return PosixError(src, errno);
  }
  return Status::OK();
}

Status SyncDir(const std::string& dirname) {
  const int fd = ::open(dirname.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    return PosixError(dirname, errno);
  }
  Status s;
  if (::fsync(fd) != 0) {
    // Some filesystems (e.g. tmpfs or certain virtualized mounts) return
    // EINVAL when fsync is called on a directory fd.
    if (errno != EINVAL && errno != EROFS) {
      s = PosixError(dirname, errno);
    }
  }
  ::close(fd);
  return s;
}

Status LockFile(const std::string& fname, FileLock** lock) {
  *lock = nullptr;
  const int fd = ::open(fname.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    return PosixError(fname, errno);
  }

  if (!GlobalLockTable().Insert(fname)) {
    ::close(fd);
    return Status::IOError("lock " + fname, "already held by process");
  }

  if (LockOrUnlock(fd, true) == -1) {
    const int lock_errno = errno;
    ::close(fd);
    GlobalLockTable().Remove(fname);
    return PosixError("lock " + fname, lock_errno);
  }

  *lock = new PosixFileLock(fd, fname);
  return Status::OK();
}

Status UnlockFile(FileLock* lock) {
  PosixFileLock* my_lock = static_cast<PosixFileLock*>(lock);
  Status s;
  if (LockOrUnlock(my_lock->fd(), false) == -1) {
    s = PosixError("unlock " + my_lock->filename(), errno);
  }
  GlobalLockTable().Remove(my_lock->filename());
  ::close(my_lock->fd());
  delete my_lock;
  return s;
}

}  // namespace env

Status WriteStringToFile(std::string_view data, const std::string& fname) {
  return DoWriteStringToFile(data, fname, false);
}

Status WriteStringToFileSync(std::string_view data, const std::string& fname) {
  return DoWriteStringToFile(data, fname, true);
}

Status ReadFileToString(const std::string& fname, std::string* data) {
  data->clear();
  std::unique_ptr<SequentialFile> file;
  Status s = env::NewSequentialFile(fname, &file);
  if (!s.ok()) {
    return s;
  }
  static constexpr size_t kBufferSize = 8192;
  char space[kBufferSize];
  while (true) {
    std::string_view fragment;
    s = file->Read(kBufferSize, &fragment, space);
    if (!s.ok()) {
      break;
    }
    data->append(fragment.data(), fragment.size());
    if (fragment.empty()) {
      break;
    }
  }
  return s;
}

}  // namespace forge
