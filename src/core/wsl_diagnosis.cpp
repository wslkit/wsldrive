#include "core/wsl_diagnosis.hpp"

#include <array>

namespace wsld {
namespace {

// wsl.exe writes UTF-16 unless WSL_UTF8 is set; read as bytes, the ASCII text
// has a NUL after every character.
std::string without_nuls(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s)
    if (c != '\0') out.push_back(c);
  return out;
}

constexpr std::array kHints{
    // The Hyper-V compute service could not log on to create the WSL VM. Seen on
    // domain-joined machines when a group policy refresh rewrites "Log on as a
    // service" without NT VIRTUAL MACHINE\Virtual Machines.
    WslFailureHint{
        "ERROR_LOGON_TYPE_NOT_GRANTED",
        "The Hyper-V compute service was refused the logon it needs to start the WSL VM.\n"
        "From an elevated PowerShell:  Restart-Service vmcompute   then try again.\n"
        "If it keeps coming back, a group policy is removing 'NT VIRTUAL MACHINE\\Virtual Machines'\n"
        "from 'Log on as a service' (secpol.msc > User Rights Assignment); ask your IT to keep it."},
};

}  // namespace

std::string wsl_error_code(std::string_view output) {
  const std::string text = without_nuls(output);
  constexpr std::string_view kLabel = "Error code:";
  const std::size_t at = text.find(kLabel);
  if (at == std::string::npos) return {};
  std::size_t begin = at + kLabel.size();
  std::size_t end = text.find_first_of("\r\n", begin);
  if (end == std::string::npos) end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t')) ++begin;
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
  return text.substr(begin, end - begin);
}

std::optional<WslFailureHint> diagnose_wsl_failure(std::string_view output) {
  const std::string text = without_nuls(output);
  for (const WslFailureHint& h : kHints)
    if (text.find(h.code) != std::string::npos) return h;
  return std::nullopt;
}

}  // namespace wsld
