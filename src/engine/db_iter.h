#ifndef FORGE_ENGINE_DB_ITER_H_
#define FORGE_ENGINE_DB_ITER_H_

#include <cstdint>

#include "util/internal_key.h"

namespace forge {

class DBImpl;
class Iterator;

/// Wraps an internal-key merging iterator into a user-facing DB iterator
/// visible at snapshot sequence number `sequence`.
Iterator* NewDBIterator(DBImpl* db, const InternalKeyComparator* icmp,
                        Iterator* internal_iter, SequenceNumber sequence,
                        uint32_t seed);

}  // namespace forge

#endif  // FORGE_ENGINE_DB_ITER_H_
