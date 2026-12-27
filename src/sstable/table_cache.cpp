#include "sstable/table_cache.h"

#include <memory>

#include "forge/cache.h"
#include "forge/iterator.h"
#include "sstable/table.h"
#include "util/coding.h"
#include "util/env.h"
#include "util/filename.h"

namespace forge {

namespace {

struct TableAndFile {
  std::unique_ptr<RandomAccessFile> file;
  std::unique_ptr<Table> table;
};

void DeleteEntry(std::string_view /*key*/, void* value) {
  delete static_cast<TableAndFile*>(value);
}

void UnrefEntry(void* arg1, void* arg2) {
  auto* cache = static_cast<Cache*>(arg1);
  auto* handle = static_cast<Cache::Handle*>(arg2);
  cache->Release(handle);
}

}  // namespace

TableCache::TableCache(const std::string& dbname, const Options& options,
                       int entries)
    : dbname_(dbname),
      options_(options),
      cache_(NewLRUCache(static_cast<size_t>(entries > 0 ? entries : 1))) {}

TableCache::~TableCache() = default;

Status TableCache::FindTable(uint64_t file_number, uint64_t file_size,
                             Cache::Handle** handle) {
  Status s;
  char buf[sizeof(file_number)];
  EncodeFixed64(buf, file_number);
  std::string_view key(buf, sizeof(buf));
  *handle = cache_->Lookup(key);
  if (*handle == nullptr) {
    std::string fname = TableFileName(dbname_, file_number);
    std::unique_ptr<RandomAccessFile> file;
    std::unique_ptr<Table> table;
    s = env::NewRandomAccessFile(fname, &file);
    if (s.ok()) {
      s = Table::Open(options_, file.get(), file_size, &table);
    }
    if (s.ok()) {
      auto* tf = new TableAndFile;
      tf->file = std::move(file);
      tf->table = std::move(table);
      *handle = cache_->Insert(key, tf, 1, &DeleteEntry);
    }
  }
  return s;
}

Iterator* TableCache::NewIterator(const ReadOptions& options,
                                  uint64_t file_number,
                                  uint64_t file_size,
                                  Table** tableptr) {
  if (tableptr != nullptr) {
    *tableptr = nullptr;
  }

  Cache::Handle* handle = nullptr;
  Status s = FindTable(file_number, file_size, &handle);
  if (!s.ok()) {
    return NewErrorIterator(s);
  }

  Table* table = static_cast<TableAndFile*>(cache_->Value(handle))->table.get();
  Iterator* result = table->NewIterator(options);
  result->RegisterCleanup(&UnrefEntry, cache_.get(), handle);
  if (tableptr != nullptr) {
    *tableptr = table;
  }
  return result;
}

Status TableCache::Get(const ReadOptions& options, uint64_t file_number,
                       uint64_t file_size, std::string_view k, void* arg,
                       void (*handle_result)(void* arg, std::string_view k,
                                             std::string_view v)) {
  Cache::Handle* handle = nullptr;
  Status s = FindTable(file_number, file_size, &handle);
  if (s.ok()) {
    Table* table =
        static_cast<TableAndFile*>(cache_->Value(handle))->table.get();
    s = table->InternalGet(options, k, arg, handle_result);
    cache_->Release(handle);
  }
  return s;
}

void TableCache::Evict(uint64_t file_number) {
  char buf[sizeof(file_number)];
  EncodeFixed64(buf, file_number);
  cache_->Erase(std::string_view(buf, sizeof(buf)));
}

}  // namespace forge
