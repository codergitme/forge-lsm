#include "sstable/merger.h"

#include <cassert>
#include <memory>
#include <vector>

#include "forge/iterator.h"
#include "util/internal_key.h"

namespace forge {

namespace {

class MergingIterator : public Iterator {
 public:
  MergingIterator(const InternalKeyComparator* comparator,
                  Iterator** children, int n)
      : comparator_(comparator) {
    children_.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
      children_.emplace_back(children[i]);
    }
  }

  ~MergingIterator() override = default;

  bool Valid() const override { return current_ != nullptr; }

  void SeekToFirst() override {
    for (auto& child : children_) {
      child->SeekToFirst();
    }
    FindSmallest();
    direction_ = Direction::kForward;
  }

  void SeekToLast() override {
    for (auto& child : children_) {
      child->SeekToLast();
    }
    FindLargest();
    direction_ = Direction::kReverse;
  }

  void Seek(std::string_view target) override {
    for (auto& child : children_) {
      child->Seek(target);
    }
    FindSmallest();
    direction_ = Direction::kForward;
  }

  void Next() override {
    assert(Valid());

    if (direction_ != Direction::kForward) {
      const std::string_view cur_key = key();
      for (auto& child : children_) {
        if (child.get() != current_) {
          child->Seek(cur_key);
          if (child->Valid() &&
              comparator_->Compare(cur_key, child->key()) == 0) {
            child->Next();
          }
        }
      }
      direction_ = Direction::kForward;
    }

    current_->Next();
    FindSmallest();
  }

  void Prev() override {
    assert(Valid());

    if (direction_ != Direction::kReverse) {
      const std::string_view cur_key = key();
      for (auto& child : children_) {
        if (child.get() != current_) {
          child->Seek(cur_key);
          if (child->Valid()) {
            child->Prev();
          } else {
            child->SeekToLast();
          }
        }
      }
      direction_ = Direction::kReverse;
    }

    current_->Prev();
    FindLargest();
  }

  std::string_view key() const override {
    assert(Valid());
    return current_->key();
  }

  std::string_view value() const override {
    assert(Valid());
    return current_->value();
  }

  Status status() const override {
    Status status;
    for (const auto& child : children_) {
      status = child->status();
      if (!status.ok()) {
        break;
      }
    }
    return status;
  }

 private:
  enum class Direction { kForward, kReverse };

  void FindSmallest() {
    Iterator* smallest = nullptr;
    for (auto& child : children_) {
      if (child->Valid()) {
        if (smallest == nullptr ||
            comparator_->Compare(child->key(), smallest->key()) < 0) {
          smallest = child.get();
        }
      }
    }
    current_ = smallest;
  }

  void FindLargest() {
    Iterator* largest = nullptr;
    for (auto it = children_.rbegin(); it != children_.rend(); ++it) {
      if ((*it)->Valid()) {
        if (largest == nullptr ||
            comparator_->Compare((*it)->key(), largest->key()) > 0) {
          largest = it->get();
        }
      }
    }
    current_ = largest;
  }

  const InternalKeyComparator* comparator_;
  std::vector<std::unique_ptr<Iterator>> children_;
  Iterator* current_ = nullptr;
  Direction direction_ = Direction::kForward;
};

}  // namespace

Iterator* NewMergingIterator(const InternalKeyComparator* comparator,
                             Iterator** children, int n) {
  assert(n >= 0);
  if (n == 0) {
    return NewEmptyIterator();
  }
  if (n == 1) {
    return children[0];
  }
  return new MergingIterator(comparator, children, n);
}

}  // namespace forge
