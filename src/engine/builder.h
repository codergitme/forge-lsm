#ifndef FORGE_ENGINE_BUILDER_H_
#define FORGE_ENGINE_BUILDER_H_

#include <string>

#include "forge/status.h"

namespace forge {

struct FileMetaData;
class Iterator;
struct Options;
class TableCache;

/// Builds a new SSTable file from the contents of `iter`.
/// The generated file is named according to `meta->number`.
/// On success, fills out the rest of `*meta`. If `iter` is empty,
/// sets `meta->file_size = 0` and creates no file.
Status BuildTable(const std::string& dbname, const Options& options,
                  TableCache* table_cache, Iterator* iter, FileMetaData* meta);

}  // namespace forge

#endif  // FORGE_ENGINE_BUILDER_H_
