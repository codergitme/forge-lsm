#include "sstable/table_builder.h"

#include <cassert>
#include <string>

#include "forge/filter_policy.h"
#include "sstable/block_builder.h"
#include "sstable/filter_block.h"
#include "sstable/format.h"
#include "util/coding.h"
#include "util/crc32c.h"
#include "util/env.h"
#include "util/internal_key.h"

namespace forge {

struct TableBuilder::Rep {
  Rep(const Options& opt, WritableFile* f)
      : options(opt),
        index_block_options(opt),
        file(f),
        data_block(opt.block_restart_interval),
        index_block(1),
        filter_block(opt.filter_policy != nullptr
                         ? std::make_unique<FilterBlockBuilder>(opt.filter_policy.get())
                         : nullptr) {
    index_block_options.block_restart_interval = 1;
  }

  Options options;
  Options index_block_options;
  InternalKeyComparator comparator;
  WritableFile* file;
  uint64_t offset = 0;
  Status status;
  BlockBuilder data_block;
  BlockBuilder index_block;
  std::string last_key;
  uint64_t num_entries = 0;
  bool closed = false;
  std::unique_ptr<FilterBlockBuilder> filter_block;

  // We do not emit the index entry for a block until we see the first key
  // of the next data block, allowing us to compute shorter separator keys.
  bool pending_index_entry = false;
  BlockHandle pending_handle;
};

TableBuilder::TableBuilder(const Options& options, WritableFile* file)
    : rep_(std::make_unique<Rep>(options, file)) {
  if (rep_->filter_block != nullptr) {
    rep_->filter_block->StartBlock(0);
  }
}

TableBuilder::~TableBuilder() {
  assert(rep_->closed);
}

void TableBuilder::Add(std::string_view key, std::string_view value) {
  Rep* r = rep_.get();
  assert(!r->closed);
  if (!ok()) return;
  if (r->num_entries > 0) {
    assert(r->comparator.Compare(key, r->last_key) > 0);
  }

  if (r->pending_index_entry) {
    assert(r->data_block.empty());
    r->comparator.FindShortestSeparator(&r->last_key, key);
    std::string handle_encoding;
    r->pending_handle.EncodeTo(&handle_encoding);
    r->index_block.Add(r->last_key, handle_encoding);
    r->pending_index_entry = false;
  }

  if (r->filter_block != nullptr) {
    r->filter_block->AddKey(ExtractUserKey(key));
  }

  r->last_key.assign(key.data(), key.size());
  r->num_entries++;
  r->data_block.Add(key, value);

  const size_t estimated_block_size = r->data_block.CurrentSizeEstimate();
  if (estimated_block_size >= r->options.block_size) {
    Flush();
  }
}

void TableBuilder::Flush() {
  Rep* r = rep_.get();
  assert(!r->closed);
  if (!ok()) return;
  if (r->data_block.empty()) return;
  assert(!r->pending_index_entry);

  WriteBlock(&r->data_block, &r->pending_handle);
  if (ok()) {
    r->pending_index_entry = true;
    r->status = r->file->Flush();
  }
  if (r->filter_block != nullptr) {
    r->filter_block->StartBlock(r->offset);
  }
}

void TableBuilder::WriteBlock(BlockBuilder* block, BlockHandle* handle) {
  assert(ok());
  std::string_view raw = block->Finish();
  WriteRawBlock(raw, CompressionType::kNoCompression, handle);
  block->Reset();
}

void TableBuilder::WriteRawBlock(std::string_view block_contents,
                                 CompressionType type,
                                 BlockHandle* handle) {
  Rep* r = rep_.get();
  handle->set_offset(r->offset);
  handle->set_size(block_contents.size());

  r->status = r->file->Append(block_contents);
  if (r->status.ok()) {
    char trailer[kBlockTrailerSize];
    trailer[0] = static_cast<char>(type);
    uint32_t crc = crc32c::Value(block_contents.data(), block_contents.size());
    crc = crc32c::Extend(crc, trailer, 1);  // Include compression type byte.
    EncodeFixed32(trailer + 1, crc32c::Mask(crc));
    r->status = r->file->Append(std::string_view(trailer, kBlockTrailerSize));
    if (r->status.ok()) {
      r->offset += block_contents.size() + kBlockTrailerSize;
    }
  }
}

Status TableBuilder::Finish() {
  Rep* r = rep_.get();
  Flush();
  assert(!r->closed);
  r->closed = true;

  BlockHandle filter_block_handle;
  BlockHandle metaindex_block_handle;
  BlockHandle index_block_handle;

  // Write filter block.
  if (ok() && r->filter_block != nullptr) {
    WriteRawBlock(r->filter_block->Finish(),
                  CompressionType::kNoCompression,
                  &filter_block_handle);
  }

  // Write metaindex block.
  if (ok()) {
    BlockBuilder meta_index_block(1);
    if (r->filter_block != nullptr) {
      std::string key = "filter.";
      key.append(r->options.filter_policy->Name());
      std::string handle_encoding;
      filter_block_handle.EncodeTo(&handle_encoding);
      meta_index_block.Add(key, handle_encoding);
    }
    WriteBlock(&meta_index_block, &metaindex_block_handle);
  }

  // Write index block.
  if (ok()) {
    if (r->pending_index_entry) {
      r->comparator.FindShortSuccessor(&r->last_key);
      std::string handle_encoding;
      r->pending_handle.EncodeTo(&handle_encoding);
      r->index_block.Add(r->last_key, handle_encoding);
      r->pending_index_entry = false;
    }
    WriteBlock(&r->index_block, &index_block_handle);
  }

  // Write footer.
  if (ok()) {
    Footer footer;
    footer.set_metaindex_handle(metaindex_block_handle);
    footer.set_index_handle(index_block_handle);
    std::string footer_encoding;
    footer.EncodeTo(&footer_encoding);
    r->status = r->file->Append(footer_encoding);
    if (r->status.ok()) {
      r->offset += footer_encoding.size();
    }
  }

  return r->status;
}

void TableBuilder::Abandon() {
  Rep* r = rep_.get();
  assert(!r->closed);
  r->closed = true;
}

uint64_t TableBuilder::NumEntries() const {
  return rep_->num_entries;
}

uint64_t TableBuilder::FileSize() const {
  return rep_->offset;
}

Status TableBuilder::status() const {
  return rep_->status;
}

}  // namespace forge
