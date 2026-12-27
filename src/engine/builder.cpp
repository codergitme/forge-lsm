#include "engine/builder.h"

#include <memory>

#include "engine/version_edit.h"
#include "forge/iterator.h"
#include "forge/options.h"
#include "sstable/table_builder.h"
#include "sstable/table_cache.h"
#include "util/env.h"
#include "util/filename.h"

namespace forge {

Status BuildTable(const std::string& dbname, const Options& options,
                  TableCache* table_cache, Iterator* iter, FileMetaData* meta) {
  Status s;
  meta->file_size = 0;
  iter->SeekToFirst();

  std::string fname = TableFileName(dbname, meta->number);
  if (iter->Valid()) {
    std::unique_ptr<WritableFile> file;
    s = env::NewWritableFile(fname, &file);
    if (!s.ok()) {
      return s;
    }

    TableBuilder builder(options, file.get());
    meta->smallest.DecodeFrom(iter->key());
    std::string_view key;
    for (; iter->Valid(); iter->Next()) {
      key = iter->key();
      builder.Add(key, iter->value());
    }
    if (!key.empty()) {
      meta->largest.DecodeFrom(key);
    }

    s = builder.Finish();
    if (s.ok()) {
      meta->file_size = builder.FileSize();
    }

    if (s.ok()) {
      s = file->Sync();
    }
    if (s.ok()) {
      s = file->Close();
    }
    file.reset();

    if (s.ok()) {
      // Verify that the table is readable via TableCache.
      std::unique_ptr<Iterator> it(
          table_cache->NewIterator(ReadOptions(), meta->number, meta->file_size));
      s = it->status();
    }
  }

  if (!iter->status().ok()) {
    s = iter->status();
  }

  if (s.ok() && meta->file_size > 0) {
    // Keep the newly created table file.
  } else {
    env::DeleteFile(fname);
  }
  return s;
}

}  // namespace forge
