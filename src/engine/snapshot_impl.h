#ifndef FORGE_ENGINE_SNAPSHOT_IMPL_H_
#define FORGE_ENGINE_SNAPSHOT_IMPL_H_

#include <cassert>

#include "forge/snapshot.h"
#include "util/internal_key.h"

namespace forge {

class SnapshotList;

/// Concrete MVCC snapshot storing the sequence number visible to readers.
class SnapshotImpl final : public Snapshot {
 public:
  explicit SnapshotImpl(SequenceNumber sequence_number)
      : sequence_number_(sequence_number) {}

  SequenceNumber sequence_number() const noexcept { return sequence_number_; }

 private:
  friend class SnapshotList;

  SnapshotImpl* prev_ = nullptr;
  SnapshotImpl* next_ = nullptr;
  const SequenceNumber sequence_number_;

#ifndef NDEBUG
  SnapshotList* list_ = nullptr;
#endif
};

/// Doubly-linked circular intrusive list of active snapshots ordered by
/// ascending sequence number (oldest at head_.next_, newest at head_.prev_).
class SnapshotList {
 public:
  SnapshotList() : head_(0) {
    head_.prev_ = &head_;
    head_.next_ = &head_;
  }

  ~SnapshotList() { assert(empty()); }

  SnapshotList(const SnapshotList&) = delete;
  SnapshotList& operator=(const SnapshotList&) = delete;

  bool empty() const noexcept { return head_.next_ == &head_; }

  SnapshotImpl* oldest() const noexcept {
    assert(!empty());
    return head_.next_;
  }

  SnapshotImpl* newest() const noexcept {
    assert(!empty());
    return head_.prev_;
  }

  /// Creates a new snapshot with `sequence_number` and appends it as newest.
  SnapshotImpl* New(SequenceNumber sequence_number) {
    assert(empty() || newest()->sequence_number_ <= sequence_number);
    auto* snapshot = new SnapshotImpl(sequence_number);
#ifndef NDEBUG
    snapshot->list_ = this;
#endif
    snapshot->next_ = &head_;
    snapshot->prev_ = head_.prev_;
    snapshot->prev_->next_ = snapshot;
    snapshot->next_->prev_ = snapshot;
    return snapshot;
  }

  /// Removes `snapshot` from the list and frees it.
  void Delete(const SnapshotImpl* snapshot) {
#ifndef NDEBUG
    assert(snapshot->list_ == this);
#endif
    snapshot->prev_->next_ = snapshot->next_;
    snapshot->next_->prev_ = snapshot->prev_;
    delete snapshot;
  }

 private:
  // Dummy head node: head_.next_ is oldest, head_.prev_ is newest.
  SnapshotImpl head_;
};

}  // namespace forge

#endif  // FORGE_ENGINE_SNAPSHOT_IMPL_H_
