#include "sstable/format.h"

#include <cassert>

#include "util/coding.h"
#include "util/crc32c.h"

namespace forge {

void BlockHandle::EncodeTo(std::string* dst) const {
  assert(offset_ != ~uint64_t{0});
  assert(size_ != ~uint64_t{0});
  PutVarint64(dst, offset_);
  PutVarint64(dst, size_);
}

Status BlockHandle::DecodeFrom(std::string_view* input) {
  if (GetVarint64(input, &offset_) && GetVarint64(input, &size_)) {
    return Status::OK();
  }
  return Status::Corruption("bad block handle");
}

void Footer::EncodeTo(std::string* dst) const {
  const size_t original_size = dst->size();
  metaindex_handle_.EncodeTo(dst);
  index_handle_.EncodeTo(dst);
  dst->resize(original_size + 2 * BlockHandle::kMaxEncodedLength);  // Zero-pad.
  PutFixed64(dst, kTableMagicNumber);
  assert(dst->size() == original_size + kEncodedLength);
}

Status Footer::DecodeFrom(std::string_view* input) {
  if (input->size() < kEncodedLength) {
    return Status::Corruption("not an sstable (footer too short)");
  }

  const char* magic_ptr = input->data() + kEncodedLength - 8;
  const uint64_t magic = DecodeFixed64(magic_ptr);
  if (magic != kTableMagicNumber) {
    return Status::Corruption("not an sstable (bad magic number)");
  }

  std::string_view handle_input(input->data(), 2 * BlockHandle::kMaxEncodedLength);
  Status s = metaindex_handle_.DecodeFrom(&handle_input);
  if (s.ok()) {
    s = index_handle_.DecodeFrom(&handle_input);
  }
  if (s.ok()) {
    input->remove_prefix(kEncodedLength);
  }
  return s;
}

Status ReadBlock(RandomAccessFile* file, const ReadOptions& options,
                 const BlockHandle& handle, BlockContents* result) {
  result->data = std::string_view();
  result->cachable = false;
  result->heap_allocated = false;

  const size_t n = static_cast<size_t>(handle.size());
  char* buf = new char[n + kBlockTrailerSize];
  std::string_view contents;
  Status s = file->Read(handle.offset(), n + kBlockTrailerSize, &contents, buf);
  if (!s.ok()) {
    delete[] buf;
    return s;
  }
  if (contents.size() != n + kBlockTrailerSize) {
    delete[] buf;
    return Status::Corruption("truncated block read");
  }

  const char* data = contents.data();
  if (options.verify_checksums) {
    const uint32_t expected_crc = crc32c::Unmask(DecodeFixed32(data + n + 1));
    const uint32_t actual_crc = crc32c::Value(data, n + 1);
    if (actual_crc != expected_crc) {
      delete[] buf;
      return Status::Corruption("block checksum mismatch");
    }
  }

  const auto compression_type = static_cast<CompressionType>(data[n]);
  switch (compression_type) {
    case CompressionType::kNoCompression:
      if (data != buf) {
        // File implementation returned a direct pointer (e.g. mmap).
        delete[] buf;
        result->data = std::string_view(data, n);
        result->heap_allocated = false;
        result->cachable = false;
      } else {
        result->data = std::string_view(buf, n);
        result->heap_allocated = true;
        result->cachable = true;
      }
      return Status::OK();
    case CompressionType::kSnappyCompression:
      delete[] buf;
      return Status::NotSupported("snappy compression is not supported");
    default:
      delete[] buf;
      return Status::Corruption("bad block compression type");
  }
}

}  // namespace forge
