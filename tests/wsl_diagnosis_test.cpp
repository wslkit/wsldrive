#include "core/wsl_diagnosis.hpp"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

namespace {

// What WSL 3.1.0 printed when the vmcompute service lost its logon right.
constexpr std::string_view kLogonTypeFailure =
    "Logon failure: the user has not been granted the requested logon type at this computer. \r\n"
    "Error code: Wsl/Service/CreateInstance/CreateVm/HCS/ERROR_LOGON_TYPE_NOT_GRANTED\r\n";

// The same text as wsl.exe writes it without WSL_UTF8 (UTF-16LE), read as bytes.
std::string as_utf16le_bytes(std::string_view ascii) {
  std::string out;
  for (const char c : ascii) {
    out.push_back(c);
    out.push_back('\0');
  }
  return out;
}

TEST(WslDiagnosis, ExtractsTheErrorCode) {
  EXPECT_EQ(wsld::wsl_error_code(kLogonTypeFailure),
            "Wsl/Service/CreateInstance/CreateVm/HCS/ERROR_LOGON_TYPE_NOT_GRANTED");
  EXPECT_EQ(wsld::wsl_error_code(as_utf16le_bytes(kLogonTypeFailure)),
            "Wsl/Service/CreateInstance/CreateVm/HCS/ERROR_LOGON_TYPE_NOT_GRANTED");
  EXPECT_EQ(wsld::wsl_error_code("Error code:   X/Y  "), "X/Y");
  EXPECT_EQ(wsld::wsl_error_code("hi\n"), "");
  EXPECT_EQ(wsld::wsl_error_code(""), "");
}

TEST(WslDiagnosis, SuggestsRestartingVmcomputeForTheLogonTypeError) {
  for (const std::string& out : {std::string(kLogonTypeFailure), as_utf16le_bytes(kLogonTypeFailure)}) {
    const auto hint = wsld::diagnose_wsl_failure(out);
    ASSERT_TRUE(hint.has_value());
    EXPECT_EQ(hint->code, "ERROR_LOGON_TYPE_NOT_GRANTED");
    EXPECT_NE(hint->advice.find("Restart-Service vmcompute"), std::string_view::npos);
  }
}

TEST(WslDiagnosis, NoHintForOtherFailures) {
  EXPECT_FALSE(wsld::diagnose_wsl_failure(
      "There is no distribution with the supplied name.\r\n"
      "Error code: Wsl/Service/WSL_E_DISTRO_NOT_FOUND\r\n"));
  EXPECT_FALSE(wsld::diagnose_wsl_failure(""));
}

}  // namespace
