#ifndef FORGE_MEMTABLE_SKIPLIST_H_
#define FORGE_MEMTABLE_SKIPLIST_H_

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>

#include "util/arena.h"

namespace forge {

/// Lock-free single-writer / multiple-reader ordered SkipList allocated from
/// an Arena.
///
/// Thread safety:
///   - Writes require external synchronization (single writer at a time).
///   - Reads require a guarantee that the SkipList will not be destroyed while
///     the read is in progress.
///   - Invariants:
///     (1) Allocated nodes are never deleted until the SkipList is destroyed.
///     (2) The contents of a Node except for its next/prev pointers are
///         immutable after the Node has been linked into the SkipList.
template <typename Key, class Comparator>
class SkipList {
 private:
  struct Node;

  static constexpr int kMaxHeight = 12;
  static constexpr unsigned int kBranching = 4;

  // Fast deterministic LCG PRNG (no global mutable state).
  class SimpleRng {
   public:
    explicit SimpleRng(uint32_t seed) : seed_(seed & 0x7fffffffu) {
      if (seed_ == 0 || seed_ == 2147483647u) {
        seed_ = 1;
      }
    }

    uint32_t Next() {
      static constexpr uint32_t kM = 2147483647u;  // 2^31 - 1
      static constexpr uint64_t kA = 16807;
      uint64_t product = seed_ * kA;
      seed_ = static_cast<uint32_t>((product >> 31) + (product & kM));
      if (seed_ > kM) {
        seed_ -= kM;
      }
      return seed_;
    }

    bool OneIn(unsigned int n) { return (Next() % n) == 0; }

   private:
    uint32_t seed_;
  };

 public:
  /// Creates a new SkipList that uses `cmp` for ordering and allocates nodes
  /// from `*arena`. Both must outlive this SkipList.
  explicit SkipList(Comparator cmp, Arena* arena);

  SkipList(const SkipList&) = delete;
  SkipList& operator=(const SkipList&) = delete;

  /// Inserts `key` into the list.
  /// REQUIRES: nothing equal to `key` is currently in the list.
  void Insert(const Key& key);

  /// Returns true iff an entry equal to `key` is in the list.
  bool Contains(const Key& key) const;

  /// Bidirectional iterator over the contents of a SkipList.
  class Iterator {
   public:
    explicit Iterator(const SkipList* list);

    /// Returns true iff the iterator is positioned at a valid node.
    bool Valid() const;

    /// Returns the key at the current position. REQUIRES: Valid().
    const Key& key() const;

    /// Advances to the next position. REQUIRES: Valid().
    void Next();

    /// Moves to the previous position. REQUIRES: Valid().
    void Prev();

    /// Advances to the first entry with a key >= `target`.
    void Seek(const Key& target);

    /// Positions at the first entry in the list.
    void SeekToFirst();

    /// Positions at the last entry in the list.
    void SeekToLast();

   private:
    const SkipList* list_;
    Node* node_;
  };

 private:
  int GetMaxHeight() const noexcept {
    return max_height_.load(std::memory_order_relaxed);
  }

  Node* NewNode(const Key& key, int height);
  int RandomHeight();
  bool Equal(const Key& a, const Key& b) const {
    return (compare_(a, b) == 0);
  }

  // Returns true if `key` is strictly greater than the data stored in `n`.
  bool KeyIsAfterNode(const Key& key, Node* n) const;

  // Returns the earliest node with a key >= `key`. If `prev` is non-null,
  // fills prev[level] with the pointer to the previous node at each level.
  Node* FindGreaterOrEqual(const Key& key, Node** prev) const;

  // Returns the latest node with a key < `key`, or head_ if none exists.
  Node* FindLessThan(const Key& key) const;

  // Returns the last node in the list, or head_ if the list is empty.
  Node* FindLast() const;

  Comparator const compare_;
  Arena* const arena_;
  Node* const head_;

  // Modified only by Insert(). Read racily by readers, but stale values are
  // safe because pointers at higher levels are initialized before publishing.
  std::atomic<int> max_height_;

  // Read/written only by Insert().
  SimpleRng rnd_;
};

template <typename Key, class Comparator>
struct SkipList<Key, Comparator>::Node {
  explicit Node(const Key& k) : key(k) {}

  Key const key;

  Node* Next(int n) {
    assert(n >= 0);
    return next_[n].load(std::memory_order_acquire);
  }

  void SetNext(int n, Node* x) {
    assert(n >= 0);
    next_[n].store(x, std::memory_order_release);
  }

  Node* NoBarrier_Next(int n) {
    assert(n >= 0);
    return next_[n].load(std::memory_order_relaxed);
  }

  void NoBarrier_SetNext(int n, Node* x) {
    assert(n >= 0);
    next_[n].store(x, std::memory_order_relaxed);
  }

 private:
  // Variable-length array of atomic forward pointers; allocated with
  // `height` slots (index 0 .. height-1).
  std::atomic<Node*> next_[1];
};

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node* SkipList<Key, Comparator>::NewNode(
    const Key& key, int height) {
  assert(height >= 1 && height <= kMaxHeight);
  char* const node_memory = arena_->AllocateAligned(
      sizeof(Node) + sizeof(std::atomic<Node*>) * static_cast<size_t>(height - 1));
  Node* node = new (node_memory) Node(key);
  for (int i = 0; i < height; ++i) {
    node->NoBarrier_SetNext(i, nullptr);
  }
  return node;
}

template <typename Key, class Comparator>
inline SkipList<Key, Comparator>::Iterator::Iterator(const SkipList* list)
    : list_(list), node_(nullptr) {}

template <typename Key, class Comparator>
inline bool SkipList<Key, Comparator>::Iterator::Valid() const {
  return node_ != nullptr;
}

template <typename Key, class Comparator>
inline const Key& SkipList<Key, Comparator>::Iterator::key() const {
  assert(Valid());
  return node_->key;
}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::Next() {
  assert(Valid());
  node_ = node_->Next(0);
}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::Prev() {
  assert(Valid());
  node_ = list_->FindLessThan(node_->key);
  if (node_ == list_->head_) {
    node_ = nullptr;
  }
}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::Seek(const Key& target) {
  node_ = list_->FindGreaterOrEqual(target, nullptr);
}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::SeekToFirst() {
  node_ = list_->head_->Next(0);
}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::SeekToLast() {
  node_ = list_->FindLast();
  if (node_ == list_->head_) {
    node_ = nullptr;
  }
}

template <typename Key, class Comparator>
int SkipList<Key, Comparator>::RandomHeight() {
  int height = 1;
  while (height < kMaxHeight && rnd_.OneIn(kBranching)) {
    ++height;
  }
  assert(height > 0 && height <= kMaxHeight);
  return height;
}

template <typename Key, class Comparator>
bool SkipList<Key, Comparator>::KeyIsAfterNode(const Key& key, Node* n) const {
  // Null n is considered infinite.
  return (n != nullptr) && (compare_(n->key, key) < 0);
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node*
SkipList<Key, Comparator>::FindGreaterOrEqual(const Key& key,
                                              Node** prev) const {
  Node* x = head_;
  int level = GetMaxHeight() - 1;
  while (true) {
    Node* next = x->Next(level);
    if (KeyIsAfterNode(key, next)) {
      x = next;
    } else {
      if (prev != nullptr) {
        prev[level] = x;
      }
      if (level == 0) {
        return next;
      }
      --level;
    }
  }
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node*
SkipList<Key, Comparator>::FindLessThan(const Key& key) const {
  Node* x = head_;
  int level = GetMaxHeight() - 1;
  while (true) {
    assert(x == head_ || compare_(x->key, key) < 0);
    Node* next = x->Next(level);
    if (next == nullptr || compare_(next->key, key) >= 0) {
      if (level == 0) {
        return x;
      }
      --level;
    } else {
      x = next;
    }
  }
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node* SkipList<Key, Comparator>::FindLast()
    const {
  Node* x = head_;
  int level = GetMaxHeight() - 1;
  while (true) {
    Node* next = x->Next(level);
    if (next == nullptr) {
      if (level == 0) {
        return x;
      }
      --level;
    } else {
      x = next;
    }
  }
}

template <typename Key, class Comparator>
SkipList<Key, Comparator>::SkipList(Comparator cmp, Arena* arena)
    : compare_(cmp),
      arena_(arena),
      head_(NewNode(Key{}, kMaxHeight)),
      max_height_(1),
      rnd_(0xdeadbeefu) {
  for (int i = 0; i < kMaxHeight; ++i) {
    head_->SetNext(i, nullptr);
  }
}

template <typename Key, class Comparator>
void SkipList<Key, Comparator>::Insert(const Key& key) {
  Node* prev[kMaxHeight];
  Node* x = FindGreaterOrEqual(key, prev);

  // Duplicate keys are forbidden.
  assert(x == nullptr || !Equal(key, x->key));

  int height = RandomHeight();
  if (height > GetMaxHeight()) {
    for (int i = GetMaxHeight(); i < height; ++i) {
      prev[i] = head_;
    }
    max_height_.store(height, std::memory_order_relaxed);
  }

  x = NewNode(key, height);
  for (int i = 0; i < height; ++i) {
    // NoBarrier_SetNext suffices because the release store in prev[i]->SetNext
    // synchronizes-with readers that acquire x.
    x->NoBarrier_SetNext(i, prev[i]->NoBarrier_Next(i));
    prev[i]->SetNext(i, x);
  }
}

template <typename Key, class Comparator>
bool SkipList<Key, Comparator>::Contains(const Key& key) const {
  Node* x = FindGreaterOrEqual(key, nullptr);
  return (x != nullptr && Equal(key, x->key));
}

}  // namespace forge

#endif  // FORGE_MEMTABLE_SKIPLIST_H_
