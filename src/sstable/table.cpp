#include "sstable/table.h"

#include <memory>
#include <string>

#include "forge/cache.h"
#include "forge/filter_policy.h"
#include "forge/iterator.h"
#include "sstable/block.h"
#include "sstable/filter_block.h"
#include "sstable/format.h"
#include "sstable/two_level_iterator.h"
#include "util/coding.h"
#include "util/env.h"
#include "util/internal_key.h"

namespace forge {

struct Table::Rep {
  Options options;
  InternalKeyComparator comparator;
  RandomAccessFile* file = nullptr;
  uint64_t cache_id = 0;
  std::unique_ptr<FilterBlockReader> filter;
  const char* filter_data = nullptr;
  BlockHandle metaindex_handle;
  std::unique_ptr<Block> index_block;

  ~Rep() { delete[] filter_data; }
};

Table::Table(std::unique_ptr<Rep> rep) : rep_(std::move(rep)) {}

Table::~Table() = default;

Status Table::Open(const Options& options, RandomAccessFile* file,
                   uint64_t file_size, std::unique_ptr<Table>* table) {
  table->reset();
  if (file_size < Footer::kEncodedLength) {
    return Status::Corruption("file is too short to be an sstable");
  }

  char footer_space[Footer::kEncodedLength];
  std::string_view footer_input;
  Status s = file->Read(file_size - Footer::kEncodedLength,
                        Footer::kEncodedLength, &footer_input, footer_space);
  if (!s.ok()) return s;

  Footer footer;
  s = footer.DecodeFrom(&footer_input);
  if (!s.ok()) return s;

  BlockContents index_block_contents;
  ReadOptions opt;
  if (options.paranoid_checks) {
    opt.verify_checksums = true;
  }
  s = ReadBlock(file, opt, footer.index_handle(), &index_block_contents);
  if (!s.ok()) return s;

  auto rep = std::make_unique<Rep>();
  rep->options = options;
  rep->file = file;
  rep->metaindex_handle = footer.metaindex_handle();
  rep->index_block = std::make_unique<Block>(index_block_contents);
  rep->cache_id =
      options.block_cache != nullptr ? options.block_cache->NewId() : 0;

  std::unique_ptr<Table> result(new Table(std::move(rep)));
  result->ReadMeta(footer);
  *table = std::move(result);
  return Status::OK();
}

void Table::ReadMeta(const Footer& footer) {
  if (rep_->options.filter_policy == nullptr) {
    return;
  }

  ReadOptions opt;
  if (rep_->options.paranoid_checks) {
    opt.verify_checksums = true;
  }
  BlockContents contents;
  if (!ReadBlock(rep_->file, opt, footer.metaindex_handle(), &contents).ok()) {
    return;
  }

  Block meta(contents);
  std::unique_ptr<Iterator> iter(meta.NewIterator(nullptr));
  std::string key = "filter.";
  key.append(rep_->options.filter_policy->Name());
  iter->Seek(key);
  if (iter->Valid() && iter->key() == key) {
    ReadFilter(iter->value());
  }
}

void Table::ReadFilter(std::string_view filter_handle_value) {
  BlockHandle filter_handle;
  if (!filter_handle.DecodeFrom(&filter_handle_value).ok()) {
    return;
  }

  ReadOptions opt;
  if (rep_->options.paranoid_checks) {
    opt.verify_checksums = true;
  }
  BlockContents block;
  if (!ReadBlock(rep_->file, opt, filter_handle, &block).ok()) {
    return;
  }

  if (block.heap_allocated) {
    rep_->filter_data = block.data.data();
  }
  rep_->filter = std::make_unique<FilterBlockReader>(
      rep_->options.filter_policy.get(), block.data);
}

namespace {

void DeleteBlock(void* arg, void* /*ignored*/) {
  delete static_cast<Block*>(arg);
}

void DeleteCachedBlock(std::string_view /*key*/, void* value) {
  delete static_cast<Block*>(value);
}

void ReleaseBlock(void* arg, void* h) {
  auto* cache = static_cast<Cache*>(arg);
  auto* handle = static_cast<Cache::Handle*>(h);
  cache->Release(handle);
}

}  // namespace

Iterator* Table::BlockReader(void* arg, const ReadOptions& options,
                             std::string_view index_value) {
  Table* table = static_cast<Table*>(arg);
  Cache* block_cache = table->rep_->options.block_cache.get();
  Block* block = nullptr;
  Cache::Handle* cache_handle = nullptr;

  BlockHandle handle;
  std::string_view input = index_value;
  Status s = handle.DecodeFrom(&input);

  if (s.ok()) {
    BlockContents contents;
    if (block_cache != nullptr) {
      char cache_key_buffer[16];
      EncodeFixed64(cache_key_buffer, table->rep_->cache_id);
      EncodeFixed64(cache_key_buffer + 8, handle.offset());
      std::string_view key(cache_key_buffer, sizeof(cache_key_buffer));
      cache_handle = block_cache->Lookup(key);
      if (cache_handle != nullptr) {
        block = static_cast<Block*>(block_cache->Value(cache_handle));
      } else {
        s = ReadBlock(table->rep_->file, options, handle, &contents);
        if (s.ok()) {
          block = new Block(contents);
          if (contents.cachable && options.fill_cache) {
            cache_handle = block_cache->Insert(key, block, block->size(),
                                               &DeleteCachedBlock);
          }
        }
      }
    } else {
      s = ReadBlock(table->rep_->file, options, handle, &contents);
      if (s.ok()) {
        block = new Block(contents);
      }
    }
  }

  Iterator* iter = nullptr;
  if (block != nullptr) {
    iter = block->NewIterator(&table->rep_->comparator);
    if (cache_handle == nullptr) {
      iter->RegisterCleanup(&DeleteBlock, block, nullptr);
    } else {
      iter->RegisterCleanup(&ReleaseBlock, block_cache, cache_handle);
    }
  } else {
    iter = NewErrorIterator(s);
  }
  return iter;
}

Iterator* Table::NewIterator(const ReadOptions& options) const {
  return NewTwoLevelIterator(
      rep_->index_block->NewIterator(&rep_->comparator),
      &Table::BlockReader,
      const_cast<Table*>(this),
      options);
}

Status Table::InternalGet(const ReadOptions& options, std::string_view key,
                          void* arg,
                          void (*handle_result)(void* arg, std::string_view k,
                                                std::string_view v)) {
  Status s;
  std::unique_ptr<Iterator> iiter(
      rep_->index_block->NewIterator(&rep_->comparator));
  iiter->Seek(key);
  if (iiter->Valid()) {
    std::string_view handle_value = iiter->value();
    FilterBlockReader* filter = rep_->filter.get();
    BlockHandle handle;
    if (filter != nullptr &&
        handle.DecodeFrom(&handle_value).ok() &&
        !filter->KeyMayMatch(handle.offset(), ExtractUserKey(key))) {
      // Bloom filter guarantees key is not present in this data block.
    } else {
      std::unique_ptr<Iterator> block_iter(
          BlockReader(this, options, iiter->value()));
      block_iter->Seek(key);
      if (block_iter->Valid()) {
        (*handle_result)(arg, block_iter->key(), block_iter->value());
      }
      s = block_iter->status();
    }
  }
  if (s.ok()) {
    s = iiter->status();
  }
  return s;
}

uint64_t Table::ApproximateOffsetOf(std::string_view key) const {
  std::unique_ptr<Iterator> index_iter(
      rep_->index_block->NewIterator(&rep_->comparator));
  index_iter->Seek(key);
  uint64_t result = 0;
  if (index_iter->Valid()) {
    BlockHandle handle;
    std::string_view input = index_iter->value();
    Status s = handle.DecodeFrom(&input);
    if (s.ok()) {
      result = handle.offset();
    } else {
      result = rep_->metaindex_handle.offset();
    }
  } else {
    result = rep_->metaindex_handle.offset();
  }
  return result;
}

}  // namespace forge
