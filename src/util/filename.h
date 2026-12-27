#ifndef FORGE_UTIL_FILENAME_H_
#define FORGE_UTIL_FILENAME_H_

#include <cstdint>
#include <string>
#include <string_view>

#include "forge/status.h"

namespace forge {

/// Types of files persisted inside a forge-lsm database directory.
enum class FileType {
  kLogFile,
  kDBLockFile,
  kTableFile,
  kManifestFile,
  kCurrentFile,
  kTempFile,
  kInfoLogFile,
};

/// Returns the WAL filename for `number` (e.g. "<dbname>/000003.log").
std::string LogFileName(const std::string& dbname, uint64_t number);

/// Returns the SSTable filename for `number` (e.g. "<dbname>/000003.ldb").
std::string TableFileName(const std::string& dbname, uint64_t number);

/// Returns the MANIFEST filename for `number` (e.g. "<dbname>/MANIFEST-000003").
std::string ManifestFileName(const std::string& dbname, uint64_t number);

/// Returns the CURRENT pointer filename ("<dbname>/CURRENT").
std::string CurrentFileName(const std::string& dbname);

/// Returns the database lock filename ("<dbname>/LOCK").
std::string LockFileName(const std::string& dbname);

/// Returns a temporary filename for atomic rename ("<dbname>/000003.dbtmp").
std::string TempFileName(const std::string& dbname, uint64_t number);

/// Returns the info log filename ("<dbname>/LOG").
std::string InfoLogFileName(const std::string& dbname);

/// Parses a bare filename (no directory prefix) into its file number and type.
/// Returns true on success.
bool ParseFileName(std::string_view filename, uint64_t* number, FileType* type);

/// Atomically writes `manifest_file_number` into CURRENT via temp file + rename.
Status SetCurrentFile(const std::string& dbname, uint64_t manifest_file_number);

}  // namespace forge

#endif  // FORGE_UTIL_FILENAME_H_
