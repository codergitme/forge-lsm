#ifndef FORGE_MEMTABLE_MEMTABLE_H_
#define FORGE_MEMTABLE_MEMTABLE_H_

#include <atomic>
#include <cassert>
#include <cstddef>
#include <string>
#include <string_view>

#include "forge/iterator.h"
#include "forge/status.h"
#include "memtable/skiplist.h"
#include "util/arena.h"
#include "util/internal_key.h"

namespace forge {

class MemTableIterator;

/// In-memory write buffer backed by a lock-free Arena-allocated SkipList.
///
/// Entries are encoded as:
///   varint32(internal_key_size) | user_key | fixed64(PackSequenceAndType) |
///   varint32(value_size) | value
///
/// Reference-counted: call Ref() to retain ownership and Unref() to release.
/// The MemTable is destroyed when its reference count drops to zero.
class MemTable {
 public:
  /// Creates a MemTable ordering internal keys with `comparator`.
  /// Starts with reference count 0; callers must invoke Ref() after creation.
  explicit MemTable(const InternalKeyComparator& comparator);

  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  /// Increments the reference count.
  void Ref() noexcept { refs_.fetch_add(1, std::memory_order_relaxed); }

  /// Decrements the reference count and deletes `this` if it reaches zero.
  void Unref() noexcept {
    int prev = refs_.fetch_sub(1, std::memory_order_acq_rel);
    assert(prev >= 1);
    if (prev == 1) {
      delete this;
    }
  }

  /// Returns an estimate of the memory (in bytes) currently used by this
  /// MemTable. Safe to call concurrently with writes.
  size_t ApproximateMemoryUsage() const noexcept;

  /// Returns an iterator that yields the contents of the MemTable.
  ///
  /// The caller must keep this MemTable live while the returned iterator is in
  /// use. Keys yielded by the iterator are encoded internal keys.
  Iterator* NewIterator();

  /// Adds an entry mapping `key` to `value` at the specified sequence number
  /// and mutation type.
  ///
  /// Requires external synchronization against concurrent Add() calls.
  void Add(SequenceNumber seq, ValueType type, std::string_view key,
           std::string_view value);

  /// Looks up the value for `key`.
  ///
  /// If a value entry is found, stores it in `*value` and returns true.
  /// If a deletion tombstone is found, sets `*s = Status::NotFound("")` and
  /// returns true.
  /// Otherwise leaves `*value` and `*s` unchanged and returns false.
  bool Get(const LookupKey& key, std::string* value, Status* s);

 private:
  friend class MemTableIterator;

  struct KeyComparator {
    InternalKeyComparator comparator;
    explicit KeyComparator(const InternalKeyComparator& c) : comparator(c) {}
    int operator()(const char* a, const char* b) const;
  };

  using Table = SkipList<const char*, KeyComparator>;

  ~MemTable();  // Private since only Unref() should delete a MemTable.

  KeyComparator comparator_;
  std::atomic<int> refs_;
  Arena arena_;
  Table table_;
};

}  // namespace forge

#endif  // FORGE_MEMTABLE_MEMTABLE_H_
