#include "util/filename.h"

#include <cassert>
#include <cstdio>
#include <limits>

#include "util/env.h"

namespace forge {

namespace {

std::string MakeFileName(const std::string& dbname, uint64_t number,
                         const char* suffix) {
  char buf[100];
  std::snprintf(buf, sizeof(buf), "/%06llu.%s",
                static_cast<unsigned long long>(number), suffix);
  return dbname + buf;
}

bool ConsumeDecimalNumber(std::string_view* in, uint64_t* val) {
  constexpr uint64_t kMaxUint64 = std::numeric_limits<uint64_t>::max();
  constexpr char kLastDigitOfMaxUint64 = '0' + static_cast<char>(kMaxUint64 % 10);

  uint64_t value = 0;
  size_t digits = 0;
  while (digits < in->size()) {
    const char c = (*in)[digits];
    if (c < '0' || c > '9') break;
    if (value > kMaxUint64 / 10 ||
        (value == kMaxUint64 / 10 && c > kLastDigitOfMaxUint64)) {
      return false;
    }
    value = value * 10 + static_cast<uint64_t>(c - '0');
    ++digits;
  }
  if (digits == 0) return false;
  *val = value;
  in->remove_prefix(digits);
  return true;
}

}  // namespace

std::string LogFileName(const std::string& dbname, uint64_t number) {
  assert(number > 0);
  return MakeFileName(dbname, number, "log");
}

std::string TableFileName(const std::string& dbname, uint64_t number) {
  assert(number > 0);
  return MakeFileName(dbname, number, "ldb");
}

std::string ManifestFileName(const std::string& dbname, uint64_t number) {
  assert(number > 0);
  char buf[100];
  std::snprintf(buf, sizeof(buf), "/MANIFEST-%06llu",
                static_cast<unsigned long long>(number));
  return dbname + buf;
}

std::string CurrentFileName(const std::string& dbname) {
  return dbname + "/CURRENT";
}

std::string LockFileName(const std::string& dbname) {
  return dbname + "/LOCK";
}

std::string TempFileName(const std::string& dbname, uint64_t number) {
  assert(number > 0);
  return MakeFileName(dbname, number, "dbtmp");
}

std::string InfoLogFileName(const std::string& dbname) {
  return dbname + "/LOG";
}

bool ParseFileName(std::string_view filename, uint64_t* number,
                   FileType* type) {
  std::string_view rest = filename;
  if (rest == "CURRENT") {
    *number = 0;
    *type = FileType::kCurrentFile;
    return true;
  }
  if (rest == "LOCK") {
    *number = 0;
    *type = FileType::kDBLockFile;
    return true;
  }
  if (rest == "LOG" || rest == "LOG.old") {
    *number = 0;
    *type = FileType::kInfoLogFile;
    return true;
  }
  if (rest.starts_with("MANIFEST-")) {
    rest.remove_prefix(9);
    uint64_t num = 0;
    if (!ConsumeDecimalNumber(&rest, &num) || !rest.empty()) {
      return false;
    }
    *type = FileType::kManifestFile;
    *number = num;
    return true;
  }

  uint64_t num = 0;
  if (!ConsumeDecimalNumber(&rest, &num)) {
    return false;
  }
  if (rest == ".log") {
    *type = FileType::kLogFile;
  } else if (rest == ".ldb" || rest == ".sst") {
    *type = FileType::kTableFile;
  } else if (rest == ".dbtmp") {
    *type = FileType::kTempFile;
  } else {
    return false;
  }
  *number = num;
  return true;
}

Status SetCurrentFile(const std::string& dbname,
                      uint64_t manifest_file_number) {
  std::string manifest = ManifestFileName(dbname, manifest_file_number);
  std::string_view contents = manifest;
  assert(contents.starts_with(dbname + "/"));
  contents.remove_prefix(dbname.size() + 1);

  std::string tmp = TempFileName(dbname, manifest_file_number);
  Status s = WriteStringToFileSync(std::string(contents) + "\n", tmp);
  if (s.ok()) {
    s = env::RenameFile(tmp, CurrentFileName(dbname));
  }
  if (s.ok()) {
    s = env::SyncDir(dbname);
  } else {
    env::DeleteFile(tmp);
  }
  return s;
}

}  // namespace forge
