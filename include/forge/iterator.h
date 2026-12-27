#ifndef FORGE_ITERATOR_H_
#define FORGE_ITERATOR_H_

#include <cassert>
#include <string_view>

#include "forge/status.h"

namespace forge {

/// Abstract bidirectional iterator over sorted key-value pairs.
///
/// Multiple threads may invoke const methods without external synchronization,
/// but non-const methods require external synchronization.
class Iterator {
 public:
  using CleanupFunction = void (*)(void* arg1, void* arg2);

  Iterator() = default;
  virtual ~Iterator();

  Iterator(const Iterator&) = delete;
  Iterator& operator=(const Iterator&) = delete;

  /// Returns true if the iterator is positioned at a valid entry.
  virtual bool Valid() const = 0;

  /// Positions at the first key in the source.
  virtual void SeekToFirst() = 0;

  /// Positions at the last key in the source.
  virtual void SeekToLast() = 0;

  /// Positions at the first key >= `target`.
  virtual void Seek(std::string_view target) = 0;

  /// Advances to the next entry. REQUIRES: Valid().
  virtual void Next() = 0;

  /// Moves to the previous entry. REQUIRES: Valid().
  virtual void Prev() = 0;

  /// Returns the key for the current entry. REQUIRES: Valid().
  /// The returned view is valid only until the next modification of the iterator.
  virtual std::string_view key() const = 0;

  /// Returns the value for the current entry. REQUIRES: Valid().
  /// The returned view is valid only until the next modification of the iterator.
  virtual std::string_view value() const = 0;

  /// Returns OK if no error occurred during iteration, or the error status.
  virtual Status status() const = 0;

  /// Registers a callback to be invoked when this iterator is destroyed.
  void RegisterCleanup(CleanupFunction function, void* arg1, void* arg2);

 private:
  struct CleanupNode {
    bool IsEmpty() const { return function == nullptr; }
    void Run() const {
      assert(function != nullptr);
      (*function)(arg1, arg2);
    }

    CleanupFunction function = nullptr;
    void* arg1 = nullptr;
    void* arg2 = nullptr;
    CleanupNode* next = nullptr;
  };

  CleanupNode cleanup_head_;
};

/// Returns an iterator that yields no entries and has OK status.
Iterator* NewEmptyIterator();

/// Returns an empty iterator that reports `status` from status().
Iterator* NewErrorIterator(const Status& status);

}  // namespace forge

#endif  // FORGE_ITERATOR_H_
