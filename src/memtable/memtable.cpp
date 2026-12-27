#include "memtable/memtable.h"

#include <cstdint>
#include <cstring>

#include "util/coding.h"

namespace forge {

namespace {

/// Decodes a length-prefixed string (`varint32(len) | bytes`) starting at `data`.
inline std::string_view GetLengthPrefixedView(const char* data) {
  uint32_t len = 0;
  const char* p = data;
  p = GetVarint32Ptr(p, p + 5, &len);
  return std::string_view(p, len);
}

/// Encodes a view into `*scratch` as a length-prefixed string and returns a
/// pointer to the encoded buffer.
inline const char* EncodeKey(std::string* scratch, std::string_view target) {
  scratch->clear();
  PutVarint32(scratch, static_cast<uint32_t>(target.size()));
  scratch->append(target.data(), target.size());
  return scratch->data();
}

}  // namespace

int MemTable::KeyComparator::operator()(const char* a, const char* b) const {
  // Internal keys are encoded as length-prefixed strings.
  std::string_view ka = GetLengthPrefixedView(a);
  std::string_view kb = GetLengthPrefixedView(b);
  return comparator.Compare(ka, kb);
}

class MemTableIterator : public Iterator {
 public:
  explicit MemTableIterator(MemTable::Table* table) : iter_(table) {}

  MemTableIterator(const MemTableIterator&) = delete;
  MemTableIterator& operator=(const MemTableIterator&) = delete;

  ~MemTableIterator() override = default;

  bool Valid() const override { return iter_.Valid(); }

  void Seek(std::string_view target) override {
    iter_.Seek(EncodeKey(&tmp_, target));
  }

  void SeekToFirst() override { iter_.SeekToFirst(); }

  void SeekToLast() override { iter_.SeekToLast(); }

  void Next() override { iter_.Next(); }

  void Prev() override { iter_.Prev(); }

  std::string_view key() const override {
    return GetLengthPrefixedView(iter_.key());
  }

  std::string_view value() const override {
    std::string_view key_view = GetLengthPrefixedView(iter_.key());
    return GetLengthPrefixedView(key_view.data() + key_view.size());
  }

  Status status() const override { return Status::OK(); }

 private:
  MemTable::Table::Iterator iter_;
  std::string tmp_;  // Scratch buffer for Seek().
};

MemTable::MemTable(const InternalKeyComparator& comparator)
    : comparator_(comparator), refs_(0), table_(comparator_, &arena_) {}

MemTable::~MemTable() { assert(refs_.load(std::memory_order_relaxed) == 0); }

size_t MemTable::ApproximateMemoryUsage() const noexcept {
  return arena_.MemoryUsage();
}

Iterator* MemTable::NewIterator() { return new MemTableIterator(&table_); }

void MemTable::Add(SequenceNumber seq, ValueType type, std::string_view key,
                   std::string_view value) {
  // Entry format:
  //   klength  : varint32(internal_key_size)
  //   userkey  : char[key.size()]
  //   tag      : uint64(PackSequenceAndType(seq, type))
  //   vlength  : varint32(value.size())
  //   value    : char[value.size()]
  const size_t key_size = key.size();
  const size_t val_size = value.size();
  const size_t internal_key_size = key_size + 8;
  const size_t encoded_len =
      static_cast<size_t>(VarintLength(internal_key_size)) + internal_key_size +
      static_cast<size_t>(VarintLength(val_size)) + val_size;

  char* buf = arena_.Allocate(encoded_len);
  char* p = EncodeVarint32(buf, static_cast<uint32_t>(internal_key_size));
  if (key_size > 0) {
    std::memcpy(p, key.data(), key_size);
    p += key_size;
  }
  EncodeFixed64(p, PackSequenceAndType(seq, type));
  p += 8;
  p = EncodeVarint32(p, static_cast<uint32_t>(val_size));
  if (val_size > 0) {
    std::memcpy(p, value.data(), val_size);
    p += val_size;
  }
  assert(static_cast<size_t>(p - buf) == encoded_len);
  table_.Insert(buf);
}

bool MemTable::Get(const LookupKey& key, std::string* value, Status* s) {
  std::string_view memkey = key.memtable_key();
  Table::Iterator iter(&table_);
  iter.Seek(memkey.data());
  if (iter.Valid()) {
    const char* entry = iter.key();
    uint32_t key_length = 0;
    const char* key_ptr = GetVarint32Ptr(entry, entry + 5, &key_length);
    if (key_length >= 8 &&
        std::string_view(key_ptr, key_length - 8) == key.user_key()) {
      const uint64_t tag = DecodeFixed64(key_ptr + key_length - 8);
      switch (static_cast<ValueType>(tag & 0xff)) {
        case ValueType::kValue: {
          std::string_view v = GetLengthPrefixedView(key_ptr + key_length);
          value->assign(v.data(), v.size());
          return true;
        }
        case ValueType::kDeletion:
          *s = Status::NotFound("");
          return true;
      }
    }
  }
  return false;
}

}  // namespace forge
