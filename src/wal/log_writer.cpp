#include "wal/log_writer.h"

#include <cassert>

#include "util/coding.h"
#include "util/crc32c.h"
#include "util/env.h"

namespace forge::wal {

namespace {

void InitTypeCrc(uint32_t* type_crc) {
  for (int i = 0; i <= kMaxRecordType; ++i) {
    char t = static_cast<char>(i);
    type_crc[i] = crc32c::Value(&t, 1);
  }
}

}  // namespace

Writer::Writer(WritableFile* dest) : dest_(dest), block_offset_(0) {
  InitTypeCrc(type_crc_);
}

Writer::Writer(WritableFile* dest, uint64_t dest_length)
    : dest_(dest), block_offset_(static_cast<size_t>(dest_length % kBlockSize)) {
  InitTypeCrc(type_crc_);
}

Status Writer::AddRecord(std::string_view slice) {
  const char* ptr = slice.data();
  size_t left = slice.size();

  // Fragment the record if necessary and emit it. Note that if slice is empty,
  // we still iterate once to emit a single zero-length record.
  Status s;
  bool begin = true;
  do {
    const size_t leftover = kBlockSize - block_offset_;
    assert(leftover <= kBlockSize);
    if (leftover < kHeaderSize) {
      // Switch to a new block after zero-padding the trailer.
      if (leftover > 0) {
        static_assert(kHeaderSize == 7, "Update trailer zero buffer size");
        static constexpr char kZeroPadding[kHeaderSize] = {0};
        s = dest_->Append(std::string_view(kZeroPadding, leftover));
        if (!s.ok()) {
          return s;
        }
      }
      block_offset_ = 0;
    }

    assert(kBlockSize - block_offset_ >= kHeaderSize);
    const size_t avail = kBlockSize - block_offset_ - kHeaderSize;
    const size_t fragment_length = (left < avail) ? left : avail;

    RecordType type;
    const bool end = (left == fragment_length);
    if (begin && end) {
      type = kFullType;
    } else if (begin) {
      type = kFirstType;
    } else if (end) {
      type = kLastType;
    } else {
      type = kMiddleType;
    }

    s = EmitPhysicalRecord(type, ptr, fragment_length);
    if (ptr != nullptr) {
      ptr += fragment_length;
    }
    left -= fragment_length;
    begin = false;
  } while (s.ok() && left > 0);
  return s;
}

Status Writer::EmitPhysicalRecord(RecordType type, const char* ptr,
                                  size_t length) {
  assert(length <= 0xffff);  // Must fit in two bytes.
  assert(block_offset_ + kHeaderSize + length <= kBlockSize);

  // Format the header:
  //   [0..3] masked CRC32C of type and payload
  //   [4..5] little-endian payload length
  //   [6]    record type
  char buf[kHeaderSize];
  buf[4] = static_cast<char>(length & 0xff);
  buf[5] = static_cast<char>(length >> 8);
  buf[6] = static_cast<char>(type);

  // Compute the CRC32C of the record type and payload.
  uint32_t crc = type_crc_[type];
  if (length > 0) {
    crc = crc32c::Extend(crc, ptr, length);
  }
  crc = crc32c::Mask(crc);
  EncodeFixed32(buf, crc);

  // Write the header and the payload.
  Status s = dest_->Append(std::string_view(buf, kHeaderSize));
  if (s.ok() && length > 0) {
    s = dest_->Append(std::string_view(ptr, length));
  }
  if (s.ok()) {
    s = dest_->Flush();
  }
  block_offset_ += kHeaderSize + length;
  return s;
}

}  // namespace forge::wal
