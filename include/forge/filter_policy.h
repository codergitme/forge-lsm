#ifndef FORGE_FILTER_POLICY_H_
#define FORGE_FILTER_POLICY_H_

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace forge {

/// Interface for probabilistic set membership filters stored inside SSTables.
class FilterPolicy {
 public:
  virtual ~FilterPolicy() = default;

  /// Unique name identifying this filter encoding. Must be stable across
  /// releases because it is persisted in SSTable filter block names.
  virtual const char* Name() const = 0;

  /// Appends a filter covering `keys[0, n-1]` to `*dst`.
  /// Keys may contain duplicates and are not required to be sorted.
  virtual void CreateFilter(const std::string_view* keys, size_t n,
                            std::string* dst) const = 0;

  /// Returns true if `key` may be in the set encoded in `filter`.
  /// False negatives are never allowed; false positives are permitted.
  virtual bool KeyMayMatch(std::string_view key,
                           std::string_view filter) const = 0;
};

/// Returns a Bloom filter policy using approximately `bits_per_key` bits per
/// key (e.g. 10 bits/key yields ~1% false positive rate).
std::shared_ptr<const FilterPolicy> NewBloomFilterPolicy(int bits_per_key);

}  // namespace forge

#endif  // FORGE_FILTER_POLICY_H_
