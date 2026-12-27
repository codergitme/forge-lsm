#include "engine/db_iter.h"

#include <cassert>
#include <cstdint>
#include <string>
#include <string_view>

#include "forge/iterator.h"
#include "forge/status.h"

namespace forge {

namespace {

inline int CompareUserKey(std::string_view a, std::string_view b) {
  return a.compare(b);
}

/// Converts an internal-key iterator (user_key ASC, seq DESC, type DESC)
/// into a user-key iterator filtered by MVCC snapshot sequence number.
class DBIter final : public Iterator {
 public:
  enum Direction { kForward, kReverse };

  DBIter(DBImpl* db, const InternalKeyComparator* icmp, Iterator* iter,
         SequenceNumber s, uint32_t seed)
      : db_(db),
        icmp_(icmp),
        iter_(iter),
        sequence_(s),
        rnd_(seed) {
    (void)db_;
    (void)icmp_;
    (void)rnd_;
  }

  DBIter(const DBIter&) = delete;
  DBIter& operator=(const DBIter&) = delete;

  ~DBIter() override { delete iter_; }

  bool Valid() const override { return valid_; }

  std::string_view key() const override {
    assert(valid_);
    return (direction_ == kForward) ? ExtractUserKey(iter_->key()) : saved_key_;
  }

  std::string_view value() const override {
    assert(valid_);
    return (direction_ == kForward) ? iter_->value() : saved_value_;
  }

  Status status() const override {
    if (status_.ok()) {
      return iter_->status();
    }
    return status_;
  }

  void Next() override;
  void Prev() override;
  void Seek(std::string_view target) override;
  void SeekToFirst() override;
  void SeekToLast() override;

 private:
  void FindNextUserEntry(bool skipping, std::string* skip);
  void FindPrevUserEntry();
  bool ParseKey(ParsedInternalKey* key);

  static void SaveKey(std::string_view k, std::string* dst) {
    dst->assign(k.data(), k.size());
  }

  void ClearSavedValue() {
    if (saved_value_.capacity() > 1048576) {
      std::string empty;
      saved_value_.swap(empty);
    } else {
      saved_value_.clear();
    }
  }

  DBImpl* const db_;
  const InternalKeyComparator* const icmp_;
  Iterator* const iter_;
  SequenceNumber const sequence_;
  Status status_;
  std::string saved_key_;
  std::string saved_value_;
  Direction direction_ = kForward;
  bool valid_ = false;
  uint32_t rnd_;
};

bool DBIter::ParseKey(ParsedInternalKey* ikey) {
  std::string_view k = iter_->key();
  if (!ParseInternalKey(k, ikey)) {
    status_ = Status::Corruption("corrupted internal key in DBIter");
    return false;
  }
  return true;
}

void DBIter::Next() {
  assert(valid_);

  if (direction_ == kReverse) {
    direction_ = kForward;
    // iter_ is positioned just before the entries for this->key().
    // Move onto the first entry for this->key() and advance past it.
    if (!iter_->Valid()) {
      iter_->SeekToFirst();
    } else {
      iter_->Next();
    }
    if (!iter_->Valid()) {
      valid_ = false;
      saved_key_.clear();
      return;
    }
    // Fall through to skip saved_key_ (which holds the key we were just on).
  } else {
    // Store the current user key so we skip any older versions of it.
    SaveKey(ExtractUserKey(iter_->key()), &saved_key_);
    iter_->Next();
    if (!iter_->Valid()) {
      valid_ = false;
      saved_key_.clear();
      return;
    }
  }

  FindNextUserEntry(true, &saved_key_);
}

void DBIter::FindNextUserEntry(bool skipping, std::string* skip) {
  assert(iter_->Valid());
  assert(direction_ == kForward);

  do {
    ParsedInternalKey ikey;
    if (ParseKey(&ikey) && ikey.sequence <= sequence_) {
      switch (ikey.type) {
        case ValueType::kDeletion:
          // Hide all older entries for this deleted user key.
          SaveKey(ikey.user_key, skip);
          skipping = true;
          break;
        case ValueType::kValue:
          if (skipping && CompareUserKey(ikey.user_key, *skip) <= 0) {
            // Entry is hidden by a newer deletion or already-returned version.
          } else {
            valid_ = true;
            saved_key_.clear();
            return;
          }
          break;
      }
    }
    iter_->Next();
  } while (iter_->Valid());

  saved_key_.clear();
  valid_ = false;
}

void DBIter::Prev() {
  assert(valid_);

  if (direction_ == kForward) {
    assert(iter_->Valid());
    SaveKey(ExtractUserKey(iter_->key()), &saved_key_);
    while (true) {
      iter_->Prev();
      if (!iter_->Valid()) {
        valid_ = false;
        saved_key_.clear();
        ClearSavedValue();
        return;
      }
      if (CompareUserKey(ExtractUserKey(iter_->key()), saved_key_) < 0) {
        break;
      }
    }
    direction_ = kReverse;
  }

  FindPrevUserEntry();
}

void DBIter::FindPrevUserEntry() {
  assert(direction_ == kReverse);

  ValueType value_type = ValueType::kDeletion;
  if (iter_->Valid()) {
    do {
      ParsedInternalKey ikey;
      if (ParseKey(&ikey) && ikey.sequence <= sequence_) {
        if ((value_type != ValueType::kDeletion) &&
            CompareUserKey(ikey.user_key, saved_key_) < 0) {
          // We encountered a non-deleted value in entries for previous keys.
          break;
        }
        value_type = ikey.type;
        if (value_type == ValueType::kDeletion) {
          saved_key_.clear();
          ClearSavedValue();
        } else {
          std::string_view raw_value = iter_->value();
          if (saved_value_.capacity() > raw_value.size() + 1048576) {
            std::string empty;
            saved_value_.swap(empty);
          }
          SaveKey(ExtractUserKey(iter_->key()), &saved_key_);
          saved_value_.assign(raw_value.data(), raw_value.size());
        }
      }
      iter_->Prev();
    } while (iter_->Valid());
  }

  if (value_type == ValueType::kDeletion) {
    valid_ = false;
    saved_key_.clear();
    ClearSavedValue();
    direction_ = kForward;
  } else {
    valid_ = true;
  }
}

void DBIter::Seek(std::string_view target) {
  direction_ = kForward;
  ClearSavedValue();
  saved_key_.clear();
  AppendInternalKey(&saved_key_,
                    ParsedInternalKey(target, sequence_, kValueTypeForSeek));
  iter_->Seek(saved_key_);
  if (iter_->Valid()) {
    FindNextUserEntry(false, &saved_key_);
  } else {
    valid_ = false;
  }
}

void DBIter::SeekToFirst() {
  direction_ = kForward;
  ClearSavedValue();
  iter_->SeekToFirst();
  if (iter_->Valid()) {
    FindNextUserEntry(false, &saved_key_);
  } else {
    valid_ = false;
  }
}

void DBIter::SeekToLast() {
  direction_ = kReverse;
  ClearSavedValue();
  iter_->SeekToLast();
  FindPrevUserEntry();
}

}  // namespace

Iterator* NewDBIterator(DBImpl* db, const InternalKeyComparator* icmp,
                        Iterator* internal_iter, SequenceNumber sequence,
                        uint32_t seed) {
  return new DBIter(db, icmp, internal_iter, sequence, seed);
}

}  // namespace forge
