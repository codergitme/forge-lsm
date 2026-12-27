#ifndef FORGE_UTIL_ARENA_H_
#define FORGE_UTIL_ARENA_H_

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace forge {

/// Fast bump-pointer memory arena for memtable allocations.
/// Not thread-safe; callers must synchronize concurrent allocations.
/// MemoryUsage() is safe to call from any thread.
class Arena {
 public:
  Arena();
  ~Arena();

  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;

  /// Returns a pointer to a newly allocated memory block of `bytes` bytes.
  char* Allocate(size_t bytes);

  /// Returns a pointer to a newly allocated aligned memory block of `bytes`.
  char* AllocateAligned(size_t bytes);

  /// Returns an estimate of the total memory usage (bytes) held by the arena.
  size_t MemoryUsage() const noexcept {
    return memory_usage_.load(std::memory_order_relaxed);
  }

 private:
  char* AllocateFallback(size_t bytes);
  char* AllocateNewBlock(size_t block_bytes);

  char* alloc_ptr_ = nullptr;
  size_t alloc_bytes_remaining_ = 0;
  std::vector<char*> blocks_;
  std::atomic<size_t> memory_usage_{0};
};

inline char* Arena::Allocate(size_t bytes) {
  assert(bytes > 0);
  if (bytes <= alloc_bytes_remaining_) {
    char* result = alloc_ptr_;
    alloc_ptr_ += bytes;
    alloc_bytes_remaining_ -= bytes;
    return result;
  }
  return AllocateFallback(bytes);
}

}  // namespace forge

#endif  // FORGE_UTIL_ARENA_H_
