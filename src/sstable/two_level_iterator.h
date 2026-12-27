#ifndef FORGE_SSTABLE_TWO_LEVEL_ITERATOR_H_
#define FORGE_SSTABLE_TWO_LEVEL_ITERATOR_H_

#include <string_view>

#include "forge/options.h"

namespace forge {

class Iterator;

/// Callback converting an index entry value into an iterator over the
/// corresponding data block.
using BlockFunction = Iterator* (*)(void* arg, const ReadOptions& options,
                                    std::string_view index_value);

/// Returns a new iterator that traverses the index entries from `index_iter`
/// and lazily opens each underlying block via `block_function`.
/// Takes ownership of `index_iter`.
Iterator* NewTwoLevelIterator(Iterator* index_iter,
                              BlockFunction block_function,
                              void* arg,
                              const ReadOptions& options);

}  // namespace forge

#endif  // FORGE_SSTABLE_TWO_LEVEL_ITERATOR_H_
