#include "agent/fsmonitor.hpp"

#include "core/protocol.hpp"
#include "net/frame_channel.hpp"

#include <utility>
#include <vector>

namespace wsld::agent {

namespace {

using namespace std::chrono_literals;

// A query is a key, a token and a path; nothing legitimate comes near this.
constexpr std::uint32_t kMaxQuery = 64u << 10;
// git waits on the hook for every `git status`: answer or give up quickly.
constexpr std::chrono::milliseconds kQueryTimeout = 2s;
// Paths in one reply. Past this the answer is "everything": git rescans, which
// is what it would do anyway, and the reply stays well inside one frame.
constexpr std::size_t kMaxReplyPaths = 100'000;

// Compares without stopping at the first difference.
bool same_key(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i)
    diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i])));
  return diff == 0;
}

}  // namespace

FsmonitorServer::FsmonitorServer(const ChangeJournal& journal, std::string key, net::Listener listener)
    : journal_(journal), key_(std::move(key)), listener_(std::move(listener)) {}

Result<std::unique_ptr<FsmonitorServer>> FsmonitorServer::start(const ChangeJournal& journal, std::string key) {
  if (key.empty()) return fail(Errc::InvalidArgument);  // an empty key would let anyone in
  auto ep = net::Endpoint::parse("tcp://127.0.0.1:0");
  if (!ep) return fail(ep.error());
  auto l = net::Listener::bind(*ep);
  if (!l) return fail(l.error());
  std::unique_ptr<FsmonitorServer> s(new FsmonitorServer(journal, std::move(key), std::move(*l)));
  s->thread_ = std::thread([p = s.get()] { p->run(); });
  return s;
}

FsmonitorServer::~FsmonitorServer() {
  stop_.store(true);
  if (thread_.joinable()) thread_.join();
}

void FsmonitorServer::run() {
  while (!stop_.load()) {
    auto s = listener_.accept(200ms);  // polls stop_; see Listener::accept
    if (!s) continue;
    serve(std::move(*s));  // one at a time: an answer takes microseconds
  }
}

void FsmonitorServer::serve(net::Socket sock) {
  net::FrameChannel ch(std::move(sock));
  ch.set_receive_limits(kMaxQuery, kQueryTimeout);
  ch.set_send_timeout(kQueryTimeout);
  auto f = ch.receive(kQueryTimeout);
  if (!f || f->header.type != proto::MsgType::FsmonitorQuery) return;
  proto::Reader r(f->payload);
  auto key = r.string();
  auto token = r.string();
  auto prefix = r.string();
  if (!key || !token || !prefix || !same_key(*key, key_)) return;  // no answer at all to a wrong key

  ChangeJournal::Changes c = journal_.since(*token, *prefix);
  if (c.paths.size() > kMaxReplyPaths) {
    c.everything = true;
    c.paths.clear();
  }
  (void)ch.send_with(proto::MsgType::FsmonitorReply, f->header.request_id, [&](proto::Writer& w) {
    w.string(c.token);
    w.u8(c.everything ? 1 : 0);
    w.varint(c.paths.size());
    for (const std::string& p : c.paths) w.string(p);
  });
}

Result<ChangeJournal::Changes> query_fsmonitor(const net::Endpoint& ep, std::string_view key, std::string_view token,
                                               std::string_view prefix, std::chrono::milliseconds timeout) {
  auto s = net::connect(ep);
  if (!s) return fail(s.error());
  net::FrameChannel ch(std::move(*s));
  ch.set_send_timeout(timeout);
  if (auto r = ch.send_with(proto::MsgType::FsmonitorQuery, 1, [&](proto::Writer& w) {
        w.string(key);
        w.string(token);
        w.string(prefix);
      });
      !r)
    return fail(r.error());
  auto f = ch.receive(timeout);
  if (!f) return fail(f.error());
  if (f->header.type != proto::MsgType::FsmonitorReply) return fail(Errc::ProtocolError);
  proto::Reader r(f->payload);
  ChangeJournal::Changes c;
  auto tok = r.string();
  auto all = r.u8();
  auto n = r.varint();
  if (!tok || !all || !n) return fail(Errc::Corrupt);
  c.token = *tok;
  c.everything = *all != 0;
  if (*n > r.remaining()) return fail(Errc::Corrupt);  // each path takes at least a byte
  c.paths.reserve(static_cast<std::size_t>(*n));
  for (std::uint64_t i = 0; i < *n; ++i) {
    auto p = r.string();
    if (!p) return fail(Errc::Corrupt);
    c.paths.emplace_back(*p);
  }
  return c;
}

}  // namespace wsld::agent
