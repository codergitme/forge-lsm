#ifndef FORGE_SNAPSHOT_H_
#define FORGE_SNAPSHOT_H_

namespace forge {

/// Opaque handle representing a consistent point-in-time view of the database.
/// Obtain via DB::GetSnapshot() and release via DB::ReleaseSnapshot().
class Snapshot {
 protected:
  virtual ~Snapshot() = default;
};

}  // namespace forge

#endif  // FORGE_SNAPSHOT_H_
