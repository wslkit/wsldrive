#include "platform/win/ntfs_ea.hpp"

#include "core/lx_metadata.hpp"

#include <windows.h>
#include <winternl.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <vector>

namespace wsld::platform::win {

namespace {

// Not in the SDK's user-mode headers; exported by ntdll since NT 3.x.
using NtQueryEaFileFn = LONG(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, BOOLEAN, PVOID, ULONG, PULONG, BOOLEAN);
using NtSetEaFileFn = LONG(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);

struct NtEa {
  NtQueryEaFileFn query = nullptr;
  NtSetEaFileFn set = nullptr;
};

const NtEa& nt() noexcept {
  static const NtEa fns = [] {
    NtEa f;
    if (const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll")) {
      f.query = reinterpret_cast<NtQueryEaFileFn>(reinterpret_cast<void*>(::GetProcAddress(ntdll, "NtQueryEaFile")));
      f.set = reinterpret_cast<NtSetEaFileFn>(reinterpret_cast<void*>(::GetProcAddress(ntdll, "NtSetEaFile")));
    }
    return f;
  }();
  return fns;
}

class Handle {
 public:
  explicit Handle(HANDLE h) noexcept : h_(h) {}
  ~Handle() {
    if (h_ != INVALID_HANDLE_VALUE) ::CloseHandle(h_);
  }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  [[nodiscard]] HANDLE get() const noexcept { return h_; }
  [[nodiscard]] bool valid() const noexcept { return h_ != INVALID_HANDLE_VALUE; }

 private:
  HANDLE h_;
};

HANDLE open_for(const std::filesystem::path& p, DWORD access) noexcept {
  return ::CreateFileW(p.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
}

}  // namespace

std::optional<std::uint32_t> read_u32_ea(const std::filesystem::path& p, const char* name) noexcept {
  const NtEa& f = nt();
  if (f.query == nullptr) return std::nullopt;
  Handle h(open_for(p, FILE_READ_EA));
  if (!h.valid()) return std::nullopt;

  // FILE_GET_EA_INFORMATION: ULONG NextEntryOffset; UCHAR EaNameLength; CHAR EaName[1].
  const std::size_t name_len = std::strlen(name);
  if (name_len > 255) return std::nullopt;
  std::array<std::byte, 4 + 1 + 256> want{};
  want[4] = static_cast<std::byte>(name_len);
  std::memcpy(want.data() + 5, name, name_len);

  std::array<std::byte, 128> buf{};
  IO_STATUS_BLOCK io{};
  const LONG st = f.query(h.get(), &io, buf.data(), static_cast<ULONG>(buf.size()), TRUE, want.data(),
                          static_cast<ULONG>(5 + name_len + 1), nullptr, TRUE);
  if (st < 0) return std::nullopt;  // includes STATUS_NO_EAS_ON_FILE (an NT error)
  return lx::find_u32_ea(std::span<const std::byte>(buf.data(), static_cast<std::size_t>(io.Information)), name);
}

Result<void> write_u32_ea(const std::filesystem::path& p, const char* name, std::uint32_t value) noexcept {
  const NtEa& f = nt();
  if (f.set == nullptr) return fail(Errc::Unsupported);
  Handle h(open_for(p, FILE_WRITE_EA));
  if (!h.valid()) {
    const DWORD e = ::GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return fail(Errc::NotFound);
    return fail(Errc::IoError);
  }
  std::vector<std::byte> ea = lx::encode_u32_ea(name, value);
  IO_STATUS_BLOCK io{};
  const LONG st = f.set(h.get(), &io, ea.data(), static_cast<ULONG>(ea.size()));
  // STATUS_EAS_NOT_SUPPORTED (FAT, exFAT, some network shares).
  if (st == static_cast<LONG>(0xC000004F)) return fail(Errc::Unsupported);
  if (st < 0) return fail(Errc::IoError);
  return {};
}

std::unordered_set<std::wstring> entries_with_eas(const std::filesystem::path& dir) {
  std::unordered_set<std::wstring> out;
  Handle h(::CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  if (!h.valid()) return out;
  // 64 KiB per call: a few hundred entries, the same batch size FindNextFile
  // uses internally.
  std::vector<std::byte> buf(64 * 1024);
  FILE_INFO_BY_HANDLE_CLASS cls = FileFullDirectoryRestartInfo;
  for (;;) {
    if (!::GetFileInformationByHandleEx(h.get(), cls, buf.data(), static_cast<DWORD>(buf.size()))) break;
    cls = FileFullDirectoryInfo;
    std::size_t pos = 0;
    for (;;) {
      const auto* e = reinterpret_cast<const FILE_FULL_DIR_INFO*>(buf.data() + pos);
      if (e->EaSize != 0) out.emplace(e->FileName, e->FileNameLength / sizeof(wchar_t));
      if (e->NextEntryOffset == 0) break;
      pos += e->NextEntryOffset;
    }
  }
  return out;
}

}  // namespace wsld::platform::win
