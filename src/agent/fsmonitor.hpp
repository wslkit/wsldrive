#pragma once

#include "core/change_journal.hpp"
#include "core/error.hpp"
#include "net/socket.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace wsld::agent {

/// A running mount's answer to git's fsmonitor hook (#127): serves its change
/// journal on a loopback port, to callers that present the mount's key. The
/// endpoint and key are published in the mount's record, which only its user
/// can read.
class FsmonitorServer {
 public:
  /// Starts serving `journal`, which must outlive the server.
  [[nodiscard]] static Result<std::unique_ptr<FsmonitorServer>> start(const ChangeJournal& journal, std::string key);
  ~FsmonitorServer();
  FsmonitorServer(const FsmonitorServer&) = delete;
  FsmonitorServer& operator=(const FsmonitorServer&) = delete;

  [[nodiscard]] const net::Endpoint& endpoint() const noexcept { return listener_.local(); }

 private:
  FsmonitorServer(const ChangeJournal& journal, std::string key, net::Listener listener);
  void run();
  void serve(net::Socket sock);

  const ChangeJournal& journal_;
  const std::string key_;
  net::Listener listener_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

/// Asks the mount at `ep` what changed since `token` under `prefix` (the
/// repository's directory relative to the mount root, as the far side spells
/// it). The hook's side of FsmonitorServer.
[[nodiscard]] Result<ChangeJournal::Changes> query_fsmonitor(const net::Endpoint& ep, std::string_view key,
                                                             std::string_view token, std::string_view prefix,
                                                             std::chrono::milliseconds timeout = std::chrono::seconds(5));

}  // namespace wsld::agent
