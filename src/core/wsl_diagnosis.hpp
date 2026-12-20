#pragma once
// What `wsldrive doctor` says when wsl.exe itself fails. WSL prints its own
// error ("Error code: Wsl/Service/CreateInstance/.../ERROR_LOGON_TYPE_NOT_GRANTED");
// a few of those have a known fix worth spelling out.

#include <optional>
#include <string>
#include <string_view>

namespace wsld {

struct WslFailureHint {
  std::string_view code;    // the token matched in WSL's error code
  std::string_view advice;  // lines to print, '\n'-separated, no trailing newline
};

// The value after "Error code:" in wsl.exe's output, trimmed; empty if none.
// Tolerates UTF-16 output read as bytes (NULs between the characters).
[[nodiscard]] std::string wsl_error_code(std::string_view output);

// A known fix for the failure in wsl.exe's output, if there is one.
[[nodiscard]] std::optional<WslFailureHint> diagnose_wsl_failure(std::string_view output);

}  // namespace wsld
