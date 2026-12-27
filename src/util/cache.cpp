#include "forge/cache.h"

#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>

#include "util/hash.h"

namespace forge {

namespace {

struct LRUHandle {
  void* value = nullptr;
  Cache::Deleter deleter = nullptr;
  LRUHandle* next_hash = nullptr;
  LRUHandle* next = nullptr;
  LRUHandle* prev = nullptr;
  size_t charge = 0;
  size_t key_length = 0;
  bool in_cache = false;
  uint32_t refs = 0;
  uint32_t hash = 0;
  char key_data[1];  // Flexible trailing key storage.

  std::string_view key() const {
    assert(next != this);
    return std::string_view(key_data, key_length);
  }
};

// Open-chained hash table with power-of-two bucket count that grows dynamically.
class HandleTable {
 public:
  HandleTable() { Resize(); }
  ~HandleTable() { delete[] list_; }

  LRUHandle* Lookup(std::string_view key, uint32_t hash) {
    return *FindPointer(key, hash);
  }

  LRUHandle* Insert(LRUHandle* h) {
    LRUHandle** ptr = FindPointer(h->key(), h->hash);
    LRUHandle* old = *ptr;
    h->next_hash = (old == nullptr ? nullptr : old->next_hash);
    *ptr = h;
    if (old == nullptr) {
      ++elems_;
      if (elems_ > length_) {
        Resize();
      }
    }
    return old;
  }

  LRUHandle* Remove(std::string_view key, uint32_t hash) {
    LRUHandle** ptr = FindPointer(key, hash);
    LRUHandle* result = *ptr;
    if (result != nullptr) {
      *ptr = result->next_hash;
      --elems_;
    }
    return result;
  }

 private:
  LRUHandle** FindPointer(std::string_view key, uint32_t hash) {
    LRUHandle** ptr = &list_[hash & (length_ - 1)];
    while (*ptr != nullptr &&
           ((*ptr)->hash != hash || (*ptr)->key() != key)) {
      ptr = &(*ptr)->next_hash;
    }
    return ptr;
  }

  void Resize() {
    uint32_t new_length = 4;
    while (new_length < elems_) {
      new_length *= 2;
    }
    LRUHandle** new_list = new LRUHandle*[new_length];
    std::memset(new_list, 0, sizeof(LRUHandle*) * new_length);
    uint32_t count = 0;
    for (uint32_t i = 0; i < length_; ++i) {
      LRUHandle* h = list_[i];
      while (h != nullptr) {
        LRUHandle* next = h->next_hash;
        LRUHandle** ptr = &new_list[h->hash & (new_length - 1)];
        h->next_hash = *ptr;
        *ptr = h;
        h = next;
        ++count;
      }
    }
    assert(elems_ == count);
    delete[] list_;
    list_ = new_list;
    length_ = new_length;
  }

  uint32_t length_ = 0;
  uint32_t elems_ = 0;
  LRUHandle** list_ = nullptr;
};

class LRUCache {
 public:
  LRUCache() {
    lru_.next = &lru_;
    lru_.prev = &lru_;
    in_use_.next = &in_use_;
    in_use_.prev = &in_use_;
  }

  ~LRUCache() {
    assert(in_use_.next == &in_use_);  // All external handles must be released.
    for (LRUHandle* e = lru_.next; e != &lru_;) {
      LRUHandle* next = e->next;
      assert(e->in_cache);
      e->in_cache = false;
      assert(e->refs == 1);
      Unref(e);
      e = next;
    }
  }

  void SetCapacity(size_t capacity) { capacity_ = capacity; }

  Cache::Handle* Insert(std::string_view key, uint32_t hash, void* value,
                        size_t charge, Cache::Deleter deleter) {
    std::unique_lock<std::mutex> lock(mutex_);

    LRUHandle* e = reinterpret_cast<LRUHandle*>(
        std::malloc(sizeof(LRUHandle) - 1 + key.size()));
    e->value = value;
    e->deleter = deleter;
    e->charge = charge;
    e->key_length = key.size();
    e->hash = hash;
    e->in_cache = false;
    e->refs = 1;  // One ref for the returned handle.
    if (!key.empty()) {
      std::memcpy(e->key_data, key.data(), key.size());
    }

    if (capacity_ > 0) {
      e->refs++;  // One ref for the cache itself.
      e->in_cache = true;
      LRUAppend(&in_use_, e);
      usage_ += charge;
      FinishErase(table_.Insert(e));
    } else {
      // Capacity 0 disables caching; handle is only owned by caller.
      e->next = nullptr;
    }

    while (usage_ > capacity_ && lru_.next != &lru_) {
      LRUHandle* old = lru_.next;
      assert(old->refs == 1);
      bool erased = FinishErase(table_.Remove(old->key(), old->hash));
      if (!erased) {
        assert(erased);
      }
    }

    return reinterpret_cast<Cache::Handle*>(e);
  }

  Cache::Handle* Lookup(std::string_view key, uint32_t hash) {
    std::lock_guard<std::mutex> lock(mutex_);
    LRUHandle* e = table_.Lookup(key, hash);
    if (e != nullptr) {
      Ref(e);
    }
    return reinterpret_cast<Cache::Handle*>(e);
  }

  void Release(Cache::Handle* handle) {
    LRUHandle* e = reinterpret_cast<LRUHandle*>(handle);
    LRUHandle* to_delete = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      to_delete = UnrefNoDelete(e);
    }
    if (to_delete != nullptr) {
      DestroyHandle(to_delete);
    }
  }

  void Erase(std::string_view key, uint32_t hash) {
    LRUHandle* to_delete = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      to_delete = FinishEraseNoDelete(table_.Remove(key, hash));
    }
    if (to_delete != nullptr) {
      DestroyHandle(to_delete);
    }
  }

  void Prune() {
    LRUHandle* head = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      while (lru_.next != &lru_) {
        LRUHandle* e = lru_.next;
        assert(e->refs == 1);
        LRUHandle* removed = FinishEraseNoDelete(table_.Remove(e->key(), e->hash));
        if (removed != nullptr) {
          removed->next_hash = head;
          head = removed;
        }
      }
    }
    while (head != nullptr) {
      LRUHandle* next = head->next_hash;
      DestroyHandle(head);
      head = next;
    }
  }

  size_t TotalCharge() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return usage_;
  }

 private:
  void LRURemove(LRUHandle* e) {
    e->next->prev = e->prev;
    e->prev->next = e->next;
  }

  void LRUAppend(LRUHandle* list, LRUHandle* e) {
    e->next = list;
    e->prev = list->prev;
    e->prev->next = e;
    e->next->prev = e;
  }

  void Ref(LRUHandle* e) {
    if (e->refs == 1 && e->in_cache) {
      LRURemove(e);
      LRUAppend(&in_use_, e);
    }
    e->refs++;
  }

  void Unref(LRUHandle* e) {
    LRUHandle* to_delete = UnrefNoDelete(e);
    if (to_delete != nullptr) {
      DestroyHandle(to_delete);
    }
  }

  LRUHandle* UnrefNoDelete(LRUHandle* e) {
    assert(e->refs > 0);
    e->refs--;
    if (e->refs == 0) {
      assert(!e->in_cache);
      return e;
    } else if (e->in_cache && e->refs == 1) {
      LRURemove(e);
      LRUAppend(&lru_, e);
    }
    return nullptr;
  }

  static void DestroyHandle(LRUHandle* e) {
    if (e->deleter != nullptr) {
      (*e->deleter)(std::string_view(e->key_data, e->key_length), e->value);
    }
    std::free(e);
  }

  bool FinishErase(LRUHandle* e) {
    LRUHandle* to_delete = FinishEraseNoDelete(e);
    if (to_delete != nullptr) {
      DestroyHandle(to_delete);
    }
    return e != nullptr;
  }

  LRUHandle* FinishEraseNoDelete(LRUHandle* e) {
    if (e != nullptr) {
      assert(e->in_cache);
      LRURemove(e);
      e->in_cache = false;
      usage_ -= e->charge;
      return UnrefNoDelete(e);
    }
    return nullptr;
  }

  size_t capacity_ = 0;
  mutable std::mutex mutex_;
  size_t usage_ = 0;
  LRUHandle lru_;
  LRUHandle in_use_;
  HandleTable table_;
};

static constexpr int kNumShardBits = 4;
static constexpr int kNumShards = 1 << kNumShardBits;  // 16 shards.

class ShardedLRUCache : public Cache {
 public:
  explicit ShardedLRUCache(size_t capacity) : last_id_(0) {
    const size_t per_shard = (capacity + (kNumShards - 1)) / kNumShards;
    for (int i = 0; i < kNumShards; ++i) {
      shards_[i].SetCapacity(per_shard);
    }
  }

  ~ShardedLRUCache() override = default;

  Handle* Insert(std::string_view key, void* value, size_t charge,
                 Deleter deleter) override {
    const uint32_t hash = HashKey(key);
    return shards_[Shard(hash)].Insert(key, hash, value, charge, deleter);
  }

  Handle* Lookup(std::string_view key) override {
    const uint32_t hash = HashKey(key);
    return shards_[Shard(hash)].Lookup(key, hash);
  }

  void Release(Handle* handle) override {
    LRUHandle* h = reinterpret_cast<LRUHandle*>(handle);
    shards_[Shard(h->hash)].Release(handle);
  }

  void* Value(Handle* handle) override {
    return reinterpret_cast<LRUHandle*>(handle)->value;
  }

  void Erase(std::string_view key) override {
    const uint32_t hash = HashKey(key);
    shards_[Shard(hash)].Erase(key, hash);
  }

  uint64_t NewId() override {
    return last_id_.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  void Prune() override {
    for (int i = 0; i < kNumShards; ++i) {
      shards_[i].Prune();
    }
  }

  size_t TotalCharge() const override {
    size_t total = 0;
    for (int i = 0; i < kNumShards; ++i) {
      total += shards_[i].TotalCharge();
    }
    return total;
  }

 private:
  static inline uint32_t HashKey(std::string_view key) {
    return Hash(key.data(), key.size(), 0);
  }

  static uint32_t Shard(uint32_t hash) {
    return hash >> (32 - kNumShardBits);
  }

  LRUCache shards_[kNumShards];
  std::atomic<uint64_t> last_id_;
};

}  // namespace

std::shared_ptr<Cache> NewLRUCache(size_t capacity) {
  return std::make_shared<ShardedLRUCache>(capacity);
}

}  // namespace forge
