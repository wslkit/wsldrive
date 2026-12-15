#include "core/change_journal.hpp"

#include <algorithm>
#include <charconv>
#include <unordered_set>
#include <utility>

namespace wsld {

namespace {
constexpr std::string_view kTokenTag = "wsldrive:";
}  // namespace

ChangeJournal::ChangeJournal(std::string instance, std::size_t capacity)
    : instance_(std::move(instance)), capacity_(std::max<std::size_t>(capacity, 1)) {}

void ChangeJournal::record(std::string_view path, bool subtree) {
  std::lock_guard lock(mu_);
  // A file written in a thousand chunks is one entry, moved to "now" each
  // time, not a thousand that push everything else out of the ring.
  if (!ring_.empty() && ring_.back().path == path && ring_.back().subtree == subtree) {
    ring_.back().seq = ++seq_;
    return;
  }
  ring_.push_back(Entry{++seq_, std::string(path), subtree});
  if (ring_.size() > capacity_) {
    // A token from before the dropped entry would miss it: those now answer "everything".
    complete_ = ring_.front().seq;
    ring_.pop_front();
  }
}

void ChangeJournal::reset() {
  std::lock_guard lock(mu_);
  complete_ = ++seq_;
  ring_.clear();
}

std::string ChangeJournal::token_locked() const {
  std::string t(kTokenTag);
  t += instance_;
  t += ':';
  t += std::to_string(seq_);
  return t;
}

std::string ChangeJournal::token() const {
  std::lock_guard lock(mu_);
  return token_locked();
}

std::uint64_t ChangeJournal::sequence() const {
  std::lock_guard lock(mu_);
  return seq_;
}

ChangeJournal::Changes ChangeJournal::since(std::string_view since, std::string_view prefix) const {
  while (!prefix.empty() && prefix.back() == '/') prefix.remove_suffix(1);
  std::lock_guard lock(mu_);
  Changes out;
  out.token = token_locked();

  // Only a token this instance issued, no older than what the ring still covers.
  std::uint64_t from = 0;
  bool known = since.starts_with(kTokenTag);
  if (known) {
    since.remove_prefix(kTokenTag.size());
    known = since.size() > instance_.size() && since.starts_with(instance_) && since[instance_.size()] == ':';
  }
  if (known) {
    since.remove_prefix(instance_.size() + 1);
    const auto [ptr, ec] = std::from_chars(since.data(), since.data() + since.size(), from);
    known = ec == std::errc{} && ptr == since.data() + since.size() && !since.empty();
  }
  if (!known || from > seq_ || from < complete_) {
    out.everything = true;
    return out;
  }

  const auto first = std::partition_point(ring_.begin(), ring_.end(), [&](const Entry& e) { return e.seq <= from; });
  std::unordered_set<std::string> seen;
  for (auto it = first; it != ring_.end(); ++it) {
    const std::string_view p = it->path;
    std::string_view rel;
    if (p.size() <= prefix.size() && prefix.starts_with(p) &&
        (p.size() == prefix.size() || p.empty() || prefix[p.size()] == '/')) {
      // The repository itself or a directory above it. Created, removed or
      // moved as a whole, everything in it may be different; only touched
      // (its own attributes), nothing in it is.
      if (it->subtree) {
        out.everything = true;
        out.paths.clear();
        return out;
      }
      continue;
    }
    if (prefix.empty())
      rel = p;
    else if (p.size() > prefix.size() && p.starts_with(prefix) && p[prefix.size()] == '/')
      rel = p.substr(prefix.size() + 1);
    else
      continue;  // outside the repository
    std::string entry(rel);
    if (it->subtree) entry.push_back('/');
    if (seen.insert(entry).second) out.paths.push_back(std::move(entry));
  }
  return out;
}

}  // namespace wsld
