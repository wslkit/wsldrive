#pragma once

#include "core/coalescer.hpp"
#include "core/error.hpp"
#include "core/ignore.hpp"
#include "net/frame_channel.hpp"
#include "platform/watcher.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace wsld::agent {

/// Serves one directory tree to any number of connected peers: answers
/// snapshot and read requests, and pushes coalesced invalidations produced by
/// the platform watcher.
class RootServer {
 public:
  struct Options {
    std::filesystem::path root;
    bool watch = true;
    Coalescer::Options coalescer{};
    // Snapshot replies are split into frames of about this many payload bytes so
    // arbitrarily large trees are not bound by the single-frame limit.
    std::size_t snapshot_chunk_bytes = 4u << 20;
    // Stay on the root's filesystem: mount points (pseudo-filesystems like
    // /proc and /sys, and foreign mounts like /mnt/c) are reported but not
    // descended into. Turn off only to deliberately serve across mounts.
    bool one_file_system = true;
    // Windows: keep POSIX permission bits in the DrvFs-compatible $LXMOD
    // attribute (read in scans, written by chmod and by create/mkdir with a
    // non-default mode). See agent::set_ntfs_metadata. Ignored on Linux.
    bool ntfs_metadata = false;
    // Shared secret a peer must present in its Hello. Empty disables the check
    // (only when the operator passes --insecure-no-auth).
    std::string token;
    // How long a connected peer may stay silent before authenticating. The
    // gate in handle() only fires on an incoming frame, so without this a peer
    // that connects and sends nothing would hold a session slot forever — 32 of
    // them lock every legitimate client out of a --listen agent.
    std::chrono::milliseconds handshake_timeout = std::chrono::seconds(10);
    /// How long a single broadcast send may block on one peer. A peer that
    /// authenticates and then stops reading fills its socket buffer; without a
    /// bound the flusher blocks in that send forever, no other peer receives
    /// another invalidation, and stop() hangs joining the flusher.
    std::chrono::milliseconds broadcast_timeout = std::chrono::seconds(5);
    // A directory that appears by rename is enumerated into the invalidation
    // batch so peers see its contents. Past this many entries the enumeration
    // stops and the peers are told to Rescan instead: bounded work on the
    // flusher thread, and a bounded batch.
    std::size_t max_expanded_entries = 100000;
  };

  explicit RootServer(Options opts);
  ~RootServer();
  RootServer(const RootServer&) = delete;
  RootServer& operator=(const RootServer&) = delete;

  /// Starts the watcher/flusher threads. Without a watcher (Unsupported) the
  /// server still works, only without live invalidations.
  [[nodiscard]] Result<void> start();
  void stop();

  /// Handles frames on `ch` until the peer disconnects. Blocking; call from a
  /// per-connection thread. The channel must outlive the call.
  void serve(net::FrameChannel& ch);

  /// Feeds one filesystem event into the coalescer as if the platform watcher
  /// had reported it. Lets an external notifier (or a test) drive invalidations
  /// — including an Overflow, which becomes a Rescan for every peer.
  void notify(const FsEvent& ev) { on_event(ev); }

  [[nodiscard]] bool watching() const noexcept { return watcher_ != nullptr; }
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_.load(); }
  [[nodiscard]] const std::filesystem::path& root() const noexcept { return opts_.root; }

 private:
  // `authed` is this session's authentication state, owned by serve(). Every
  // request type other than Hello is refused until it is true, so presenting the
  // token cannot be skipped by simply not sending a Hello.
  /// Per-session state for the mutual handshake. Lives for one session: the
  /// nonces bind a proof to this connection and nothing else.
  struct Handshake {
    bool greeted = false;  // our HelloAck, carrying our proof, has gone out
    std::string client_nonce;
    std::string server_nonce;
  };
  Result<void> handle(const net::Frame& f, net::FrameChannel& ch, bool& authed, Handshake& hs);
  Result<void> send_snapshot(std::uint64_t request_id, net::FrameChannel& ch);
  Result<void> send_read(const net::Frame& f, net::FrameChannel& ch);
  Result<void> send_read_many(const net::Frame& f, net::FrameChannel& ch);
  Result<void> send_readlink(const net::Frame& f, net::FrameChannel& ch);
  Result<void> handle_mutation(const net::Frame& f, net::FrameChannel& ch);
  Result<void> send_error(std::uint64_t request_id, Errc code, std::string_view detail, net::FrameChannel& ch);

  // Resolves a client-supplied relative path against the root, rejecting escapes.
  [[nodiscard]] Result<std::filesystem::path> resolve(std::string_view rel) const;

  void on_event(const FsEvent& ev);
  void flush_loop();
  // Appends an Upsert for every entry below each directory in `dirs` (which have
  // just appeared, typically by rename) so the peers' mirrors do not show them
  // empty. Paths already in `ops` are not repeated; nested dirs are enumerated
  // once via their topmost ancestor; past Options::max_expanded_entries the
  // expansion is replaced by a single Rescan.
  void append_subtrees(std::vector<std::string> dirs, std::vector<proto::InvalidationOp>& ops);
  // Encodes and broadcasts a batch, split into frames of about
  // snapshot_chunk_bytes each (same generation) so no batch can exceed the
  // frame limit and kill every peer's connection.
  void broadcast_batch(const proto::InvalidationBatch& batch);
  // Adds a session to the invalidation broadcast set. Returns false when the
  // server is stopping, in which case the caller must not serve the session.
  bool add_peer(net::FrameChannel& ch);
  void broadcast(const std::vector<std::byte>& frame);

  Options opts_;
  std::atomic<std::uint64_t> generation_{1};

  IgnoreRules ignore_;
  std::unique_ptr<platform::Watcher> watcher_;
  std::mutex coalescer_mu_;
  std::condition_variable coalescer_cv_;
  Coalescer coalescer_;
  std::thread flusher_;
  std::atomic<bool> stopping_{false};

  std::mutex peers_mu_;
  std::vector<net::FrameChannel*> peers_;
  // broadcast() sends outside peers_mu_ so a slow peer cannot stall everyone;
  // this counter lets a departing session wait until no send still holds its
  // channel pointer.
  std::condition_variable peers_cv_;
  std::size_t broadcasts_in_flight_ = 0;
};

}  // namespace wsld::agent
