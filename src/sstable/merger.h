#ifndef FORGE_SSTABLE_MERGER_H_
#define FORGE_SSTABLE_MERGER_H_

namespace forge {

class InternalKeyComparator;
class Iterator;

/// Returns an iterator that yields the merged union of the sorted sequences
/// produced by `children[0, n-1]`.
///
/// Takes ownership of all `children[i]` pointers; the `children` array itself
/// may be freed by the caller immediately after this call returns.
///
/// If `n == 0`, returns an empty iterator.
/// If `n == 1`, returns `children[0]`.
Iterator* NewMergingIterator(const InternalKeyComparator* comparator,
                             Iterator** children, int n);

}  // namespace forge

#endif  // FORGE_SSTABLE_MERGER_H_
