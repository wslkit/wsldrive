#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace wsld {

/// What changed on a mount since a point in time, in the shape git's fsmonitor
/// protocol (v2) asks for: an opaque token naming "now", and the paths changed
/// since an earlier token (#127).
///
/// The mount records every path it changes itself and every change the agent
/// reports. A bounded ring keeps the most recent; a token too old for the ring,
/// from another mount instance, or older than a reset is answered with
/// "everything may have changed", which makes git scan as it would without a
/// monitor. Over-reporting is always safe; under-reporting is the bug to avoid.
///
/// Thread-safe.
class ChangeJournal {
 public:
  static constexpr std::size_t kDefaultCapacity = 1u << 16;

  /// `instance` must differ between mounts (and between runs of one), so a
  /// token from a previous run is never mistaken for one of this run.
  explicit ChangeJournal(std::string instance, std::size_t capacity = kDefaultCapacity);

  /// Records a change to `path` (relative to the mount root, '/'-separated, as
  /// the far side spells it). `subtree` marks a directory whose contents may
  /// all have changed: created, removed or moved as a whole.
  void record(std::string_view path, bool subtree = false);

  /// Anything may have changed (the mirror was rebuilt, the link was down):
  /// every token issued so far now answers "everything".
  void reset();

  /// The token for "now".
  [[nodiscard]] std::string token() const;

  struct Changes {
    std::string token;        // "now", to pass next time
    bool everything = false;  // report "/" to git: a full scan is needed
    // Changed paths under `prefix`, relative to it, each once, oldest first.
    // A subtree ends in '/'.
    std::vector<std::string> paths;
  };

  /// Changes since `since` among the paths under `prefix` (a directory
  /// relative to the mount root, '/'-separated, empty for the root): the
  /// repository's own place on the mount. A subtree change at or above
  /// `prefix` is "everything".
  [[nodiscard]] Changes since(std::string_view since, std::string_view prefix) const;

  /// Number of changes recorded so far (not the number retained).
  [[nodiscard]] std::uint64_t sequence() const;

 private:
  struct Entry {
    std::uint64_t seq = 0;
    std::string path;
    bool subtree = false;
  };
  [[nodiscard]] std::string token_locked() const;

  const std::string instance_;
  const std::size_t capacity_;
  mutable std::mutex mu_;
  std::deque<Entry> ring_;
  std::uint64_t seq_ = 0;       // sequence of the newest record (or reset)
  std::uint64_t complete_ = 0;  // tokens at or after this sequence can be answered from the ring
};

}  // namespace wsld
