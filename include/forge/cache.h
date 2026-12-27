#ifndef FORGE_CACHE_H_
#define FORGE_CACHE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace forge {

/// Thread-safe, charge-bounded cache mapping string keys to opaque values.
///
/// Entries are reference-counted via opaque Handle pointers. Every non-null
/// Handle returned by Insert() or Lookup() must eventually be released via
/// Release().
class Cache {
 public:
  struct Handle {};

  using Deleter = void (*)(std::string_view key, void* value);

  Cache() = default;
  virtual ~Cache() = default;

  Cache(const Cache&) = delete;
  Cache& operator=(const Cache&) = delete;

  /// Inserts (key -> value) with the given `charge`. Returns a Handle that
  /// must be passed to Release() when the caller is done with it.
  /// When the entry is evicted and all handles are released, `deleter` is
  /// invoked with the key and value.
  virtual Handle* Insert(std::string_view key, void* value, size_t charge,
                         Deleter deleter) = 0;

  /// Looks up `key`. Returns nullptr if absent; otherwise returns a Handle
  /// that must be passed to Release() when no longer needed.
  virtual Handle* Lookup(std::string_view key) = 0;

  /// Releases a handle previously returned by Insert() or Lookup().
  virtual void Release(Handle* handle) = 0;

  /// Returns the value pointer associated with a live handle.
  virtual void* Value(Handle* handle) = 0;

  /// Removes `key` from the cache if present. The underlying entry is kept
  /// alive until all external handles are released.
  virtual void Erase(std::string_view key) = 0;

  /// Returns a new numeric id for partitioning shared cache namespaces.
  virtual uint64_t NewId() = 0;

  /// Evicts all entries that are not currently held by any external handle.
  virtual void Prune() {}

  /// Returns the sum of charges of all entries currently in the cache.
  virtual size_t TotalCharge() const = 0;
};

/// Creates a thread-safe sharded LRU cache with the specified total capacity
/// (measured in the same units as `charge` passed to Insert()).
std::shared_ptr<Cache> NewLRUCache(size_t capacity);

}  // namespace forge

#endif  // FORGE_CACHE_H_
