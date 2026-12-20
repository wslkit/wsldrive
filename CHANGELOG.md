# Changelog

## v0.10.0

Released 2026-12-16. Tested on WSL 3.1.0 (kernel 6.18.64). Benchmarks in `bench/RESULTS.md`,
"Re-measured for v0.10.0".

### Added

- **`git status` asks the mount what changed (`wsldrive fsmonitor --install`).** The mount is
  git's fsmonitor hook: it journals every path it changes and every change the agent reports, and
  git checks only those. On a Direction B mount a 10,000-file repository's `git status` went from
  **127 to 16 ms**. Output is identical, and any gap in what the mount knows makes it answer
  "everything", so git scans as before. On a Direction A drive it does not pay off at that size
  (77 → 111 ms: git for Windows' directory listing is already fast, and the hook's start-up costs
  more), and `--install` says so. The settings are included only for git that sees the repository
  through the mount, so git on the far side is unaffected. See README, "Faster `git status`" (#127).
- **File changes made on the Windows side now fire `inotify` inside WSL.** A Direction B mount
  delivers far-side changes to ordinary Linux watchers, so `vite`, `nodemon`, `tsc --watch`,
  `jest --watch`, `air` and `cargo-watch` react to an edit made from a Windows editor. Watchers need
  no cooperation of any kind. Create, write, delete and rename each raise the matching event type,
  and a rename arrives as a paired `IN_MOVED_FROM`/`IN_MOVED_TO` with one cookie rather than as an
  unrelated delete and create. This is [microsoft/WSL#4739](https://github.com/microsoft/WSL/issues/4739),
  which nothing has solved. Measured against a write made locally on the mount, it adds nothing:
  **4 ms either way**, including a write deep inside a 10,000-file tree, and read/write throughput is
  untouched because the bridge sits on the invalidation path rather than the data path. On by
  default; `wsldrive mount --no-inotify` turns it off. How it works, and what it does not cover, is
  in [`docs/inotify.md`](docs/inotify.md).
- **File changes made inside WSL now raise Windows change notifications.** On a Direction A drive,
  Explorer refreshes by itself and `ReadDirectoryChangesW` watchers (Visual Studio, VS Code,
  JetBrains IDEs, Gradle, `FileSystemWatcher`) fire for edits made on the Linux side, which
  `\\wsl.localhost` never does ([microsoft/WSL#7674](https://github.com/microsoft/WSL/issues/7674)).
  Create, modify, delete and directory changes each raise the matching action; a rename arrives as
  a removal and an addition. On by default; `wsldrive mount --no-notify` turns it off (#124).
- **`chmod` sticks on Windows files mounted inside WSL.** With `wsldrive mount … --metadata` (agent:
  `wsldrived --metadata`), a Direction B mount stores permission bits in the NTFS `$LXMOD` extended
  attribute, the format `/mnt/c` uses with `-o metadata`. `chmod +x build.sh` and
  `chmod 600 ~/.ssh/id_ed25519` survive a remount, and both mounts see the same modes
  ([microsoft/WSL#81](https://github.com/microsoft/WSL/issues/81)). Off by default, as in DrvFs,
  because the scan then makes one extra directory enumeration per directory to find the files that
  carry attributes; only those are opened. Without `--metadata`, `chmod` is still accepted and the
  mode does not change, so git's `core.filemode` probe concludes correctly that modes do not stick.
  A Linux agent applies `chmod` for real (#125).
- **A mount survives losing its agent.** When the connection drops, the mount stays up: cached
  metadata and file contents keep being served while the client re-dials with backoff,
  relaunching an agent it started. Once the link is back, a fresh snapshot brings in whatever
  changed meanwhile. Measured on Direction A after `pkill wsldrived`: the drive showed a file
  rewritten while the agent was down **777 ms** later, with no remount. Requests wait up to 30 s
  (`--reconnect-timeout`) and then fail with `EIO`; `--no-reconnect` restores the old behaviour
  (#128).
- **A mounted drive never starts WSL by itself.** If WSL stops under a `--distro` mount, the mount
  does not relaunch the agent, because `wsl.exe` would boot the VM again
  ([microsoft/WSL#42511](https://github.com/microsoft/WSL/issues/42511)). It keeps serving
  directory listings and cached files and fails other requests at once. When the distro is
  started by anything else, the drive comes back read-write by itself. `--wake-wsl` opts back in
  to relaunching. `wsldrive doctor` suggests a Microsoft Defender exclusion for the drive and for
  wsldrive's processes. Run elevated, it also reports whether one is already set (#129).
- `mknod` on a regular file now works on the mount, instead of failing with `ENOSYS`.
- **`wsldrive path` and `wsldrive shell`.** `wsldrive path [-w|-u] <path>` translates a path on a
  running mount to the same file on the other side and back, in both directions (`W:\src\x` ↔
  `/home/me/src/x`, `~/win/x` ↔ `C:\Users\me\x`). It decodes and re-escapes the names stored as
  U+F0xx on the Windows side, matches the Windows side without case, and resolves `..`. `wsldrive
  shell` on Windows starts `wsl.exe` in the mount's distro, in the directory matching the current one,
  which plain `wsl.exe` cannot do from a wsldrive drive
  ([microsoft/WSL#10387](https://github.com/microsoft/WSL/issues/10387)). Both read a small record
  that each mount now writes while it runs (`%LOCALAPPDATA%\wsldrive\mounts\` on Windows,
  `$XDG_RUNTIME_DIR/wsldrive/mounts` in WSL). A clean unmount removes the record, and one left by a
  dead process is ignored.

### Changed

- The wire protocol is at version 5. A new `ChmodRequest` carries `chmod` across, and every
  invalidation op carries what the watcher actually saw
  (created, modified, removed, or one half of a move) alongside what the mirror should do about it,
  plus a cookie pairing the two halves of a rename. A peer that ignores both fields stays correct.
  The agent and the client must be the same version, as before.

### Performance

- **Large files read 3x faster, in both directions.** Reading a 1 GiB file through a mounted drive
  over hvsocket went from **~330 to ~1,000 MiB/s** on a Direction A drive (`\\wsl.localhost`: ~200),
  and from **~180 to ~600 MB/s** on a Direction B mount. Small reads gain the most: Windows
  programs reading in 64 KiB pieces went from 294 to 1,027 MiB/s. Two changes:
  - The agent reads file data straight into the reply frame. The client copies it straight from
    the frame into the buffer of the program that asked. Before, a 1 MiB read allocated and
    zero-filled two buffers and copied the data three times along the way.
  - A file too big for the read cache that is read front to back gets up to eight 1 MiB requests
    in flight ahead of the reader. Its reads are served from data that has already arrived. Any
    other read pattern reads directly, and random 64 KiB reads also got faster, from 242 to 165 µs.

  Numbers and method are in `bench/RESULTS.md`. Over plain TCP the transport stays the limit
  (~75 MiB/s on this machine), so these gains need hvsocket (#131).
- **The mount lets the kernel cache file pages.** `auto_cache` replaces
  `kernel_cache = 0`, so repeat reads are served from the page cache instead of
  re-entering the daemon for bytes the client already holds in RAM; the pages
  are revalidated against `(mtime, size)` on the next open, and a background
  thread drops them as soon as an invalidation says the far side changed. The
  FUSE connection (`max_write`, `max_readahead`, `max_background`, splice and
  parallel-dirops capabilities) is now negotiated deliberately rather than left
  at its defaults. Measured on the Direction B mount with the boundary taken out
  of the picture: **warm reads 1.8× faster, eight parallel readers 1.8× faster**
  (`bench/RESULTS.md`). Direction A is unchanged — WinFsp was already caching.
- **Reads resolve the way the mount does.** The mount looks paths up
  case-insensitively but the client resolved them exactly, so a program opening
  `readme.md` for a stored `README.md` bypassed the read cache and the
  read-ahead entirely on every such open.

### Fixed

- **A Direction B mount is visible from terminals run as administrator.** WSL gives programs
  started from an elevated window a mount namespace of their own, copied once from the normal one.
  A mount made after that copy never appeared there, so a dev server in an administrator terminal
  saw an empty folder. The mount now goes under `/mnt/wsl`, which WSL shares across namespaces,
  and the mountpoint becomes a symlink to it. `/mnt/wsl` is world-writable, so wsldrive checks
  its directory there:
  - it must be yours, private and not a symlink;
  - it is only used to replace a missing or empty mountpoint.

  Otherwise the mount is made at the path itself, as before, with a note. `--direct-mount` asks
  for that outright. As a side effect, a mount that crashed is detached and replaced by the next
  one, instead of failing with "Transport endpoint is not connected" (#149).
- `SHA256SUMS.txt` in a release now has Unix line endings, so `sha256sum -c SHA256SUMS.txt` works
  on Linux. With Windows line endings it reported every file as missing.
- The setup window no longer shows garbled text such as `Review â€” this is everything...`. The GUI
  installer runs `install.ps1` with Windows PowerShell 5.1, which read the script's em dashes in the
  ANSI code page. The shipped scripts are now plain ASCII, and CI checks that and dry-runs the
  installer under 5.1 too.
- After the installer looked up a distro's home folder, the rest of the setup window was printed
  as a staircase, with each line starting where the previous one ended. Prompts in the interactive
  installer also stopped showing what you typed. The script cut `wsl.exe` off as soon as it had
  the first line of output, before `wsl.exe` could restore the console mode it had changed.
- Upgrading with the GUI installer while a drive was mounted could fail with
  `install.ps1 exited with code 1` (`cp: ... wsldrived: Text file busy`). The setup program
  stops the mount before the script runs, so the script found nothing to stop and left the agent
  running inside the distro. The script now always stops that agent. It also installs the Linux
  binaries by copying them to a temporary name and renaming that over the old file, which works
  even while the old binary is still running. If that step fails, it reports the real error;
  under Windows PowerShell 5.1 it used to stop on the first line of error output instead.
- **On WSL 3.1.0, the installer's Direction B mount failed at every logon.** WSL 3.1.0 keeps the
  quotes in `wsl.exe -d "Ubuntu"` and reports "There is no distribution with the supplied name".
  The logon task now passes the distro name without quotes, and the installer rejects a name that
  has characters WSL doesn't allow.
- `install.ps1 -Advanced` no longer accepts an empty answer for Direction B's Windows folder.
  Pressing Enter used to register a logon task with `--win-root ''`, which failed at every logon.
  The installer now asks again until the folder exists. A config file or unattended run with a
  missing folder stops with an error; a dry run warns.
- Uninstalling from Settings no longer leaves an empty `C:\Program Files\wsldrive` behind when
  that folder was first created by a script install. The uninstaller now removes the folder
  whenever it is empty. The script it runs no longer tries to delete the folder itself while the
  uninstaller still has a file open in it, which used to add errors to the log.
- The agent turns on TCP keepalive and a 30-second limit on unacknowledged data for every TCP
  connection. A client that disappears without closing its connection is noticed within about 30
  seconds, so `--exit-when-idle` frees the port. Before, an agent whose data kept being resent could
  hold the port for about 15 minutes, and one on an idle link could hold it indefinitely (#158).
- When WSL itself fails to start, `wsldrive doctor` now prints WSL's error code. For
  `ERROR_LOGON_TYPE_NOT_GRANTED` it also suggests the fix: `Restart-Service vmcompute` from an
  elevated prompt. That error appears when a group policy refresh takes the "Log on as a
  service" right away from the Hyper-V compute service.
- **A directory's mtime changes when an entry is added or removed through a mount.** The mirror
  left the parent's mtime alone until the watcher reported the real one, and gave a new directory
  mtime 0. git's untracked cache trusts an unchanged directory stat, so
  `git update-index --test-untracked-cache` failed on every mount and git kept the cache off. It now
  passes in both directions (#127).
- **git on a Direction B mount no longer fails at random under load.** About 1 git command in 4
  failed on a busy 2-core machine, with "unknown error occurred while reading the configuration
  files", "index file smaller than expected", "unable to get current working directory" or a missing
  object. The agent's watcher reports every change the mount itself makes, and two things went
  wrong with those reports. One resolved before a change but delivered ahead of its acknowledgement
  put stale attributes back in the mirror. And replaying the mount's own change through the inotify
  bridge acted on whatever had replaced the path since: re-renaming git's `index.lock` moved its
  next, still open, `index.lock` onto `index`. Changes now count as in flight from the moment they
  are sent, and the report of a change the mount made updates the mirror without being replayed. A
  git workload that failed 39 times in 150 runs now passes 450 of 450 (#139).
- A directory that is removed or renamed now takes its subtree's cached file
  contents with it, instead of leaving them resident and unreachable.
- `write()` and `truncate()` move the mirror's version on, so a read-ahead
  already in flight cannot cache pre-write bytes that then pass validation.
- A symlink reports its target's length as its size, not 0. The
  `malloc(st_size + 1)` + `readlink()` idiom was getting a zero-length buffer.
- A peer that authenticates and then stops reading can no longer stall
  invalidation delivery to every other peer, or hang the agent's shutdown.
- A watcher that keeps overflowing can no longer drive back-to-back
  re-snapshots; they are spaced by a doubling back-off and the replay buffer is
  bounded. The Windows watcher's own buffer grows from 64 KiB to 1 MiB, which
  is what decides how often an overflow happens at all.
- A listening socket inside WSL retries `bind()` and `listen()` when a signal
  interrupts them, instead of failing the mount. WSL fixed the same pattern in
  its own vsock code under mirrored networking (microsoft/WSL#42035).

### Known limitations

- **`fsync` on a mount does not reach the far side's disk.** It returns once the agent has written
  the data, which is then in the far side's page cache: safe from a crash of either wsldrive
  process, but not from power loss or a VM reset. `/mnt/c` behaves the same way (#145).
- Direction A cannot mark uncached files offline (`FILE_ATTRIBUTE_OFFLINE`) while WSL is stopped:
  WinFsp's FUSE layer does not pass that attribute through (#129).

## v0.9.0
 — first public release

Native-speed file access across the WSL2 boundary, in both directions, with an
installer that leaves you with a drive that comes back after every reboot.

### Highlights

- **Direction A — a WSL folder as a Windows drive letter** (WinFsp). Serve your
  home directory or the whole distro (`--wsl-root /`). ~2.7× faster metadata and
  ~5–8× faster reads than `\\wsl.localhost` on the reference workload; cold reads
  are close to warm thanks to prefetch-on-mount.
- **Direction B — a Windows folder mounted inside WSL** (libfuse3), over
  Hyper-V sockets: ~10× faster than `/mnt/c` on both 9P and virtiofs.
- **Installer.** A GUI wizard (`wsldrive-setup.exe`) and a PowerShell installer
  that it drives, so both routes do the same thing. It installs the binaries,
  checks for WinFsp (and can chain-install a downloaded MSI), registers the Hyper-V socket services,
  and creates an at-logon task — the drive is back after a reboot with nothing
  to click. Uninstall removes all of it.
- **Multiple mounts.** `install.ps1 -Config wsldrive.json` sets up several
  drives and distros side by side, each with its own port and logon task.
- **Tested end to end on both platforms.** CI mounts a real filesystem on Linux
  (libfuse3) and a real drive letter on Windows (WinFsp) and runs a conformance
  battery against each — file operations, metadata, names, data integrity, the
  write-back path, changes made behind the mount's back, and a git workload.

### Performance

- Whole-tree metadata mirrored in RAM: `stat`/`readdir`/negative lookups never
  cross the boundary. Kept current by pushed invalidations; when the agent's
  watcher overflows under heavy churn, the client re-fetches the snapshot in the
  background (replaying anything that changed meanwhile) instead of serving
  stale metadata until remount.
- Read cache with directory read-ahead and **prefetch-on-mount** (measured cold
  first-read 585 → 423 ms on the reference tree).
- O(1) LRU eviction, the cached-read copy taken outside the cache lock, and FUSE
  reads served straight into the kernel's buffer.

### Fixed before release (found by the mounted conformance batteries)

- **Renaming a directory lost its contents** in the mirror until remount: the
  client moved only the node, and a directory renamed behind the mount's back
  arrived as a single bare `Upsert`. The client now moves the whole subtree, and
  the agent enumerates a directory that has just appeared so peers see what it
  brought along.
- **`install.ps1 -Uninstall` removed nothing** (a helper was called before it was
  defined, so the script failed at once); the GUI uninstaller shares that path.
  Every `install.ps1` code path now runs in CI as a dry run, and the GUI installer
  is compiled there, so a regression of this kind cannot ship silently again.
- **`git init` on a Windows-served tree aborted about one run in three.** A
  just-written backing file is briefly held open by the search indexer or an
  antivirus scanner, so the rename right behind the write (git's lock-file
  dance) failed with a sharing violation. The agent now retries rename, delete,
  truncate and open on transient share errors for about a second, as Git for
  Windows itself does.

- **From the final pre-release review:** a renamed directory's expansion is now
  split into frames and capped (past 100 000 entries the peers are told to
  rescan) — one huge `mv` could previously produce a frame above the protocol
  limit and drop every mount; the share-violation retry no longer waits on a
  read-only file or directory (a permanent refusal fails fast, ~255 ms budget
  otherwise); snapshot fetches are serialised so a rescan during the initial
  fetch cannot lose invalidations; an unauthenticated peer's frames are capped
  at 4 KiB and must complete within the handshake window, so a half-sent frame
  can no longer pin a session thread and 64 MiB of buffer; a `Remove` event is
  resolved against the disk at flush time like an `Upsert`, so the watcher's
  late removal of a lock file git has already re-created no longer deletes the
  new one from the mirror (git's next `chmod` failed with ENOENT in CI); and
  every mutation reply now carries the agent's generation, so an invalidation
  the agent resolved *before* the client's own rename/delete (delivered just
  after it) is discarded instead of resurrecting the old name until remount.

- **Install routes, from the same review:** the release zip now keeps its
  `scripts\` folder (it was flattened, so the documented `scripts\install.ps1`
  did not exist and the Linux agent was not found); the Linux binaries are built
  on Ubuntu 22.04 with static libstdc++ and checked against a glibc ceiling, so
  they load on every distro the README lists; an unknown or stopped distro is
  refused with the list of installed ones instead of producing a task that can
  never mount; a staging copy that fails is an error, not a silent no-op; the
  wizard checks for WinFsp before copying anything and names the log
  (`%TEMP%\wsldrive-install.log`) when `install.ps1` fails; uninstall now ends
  running mounts and removes the staged copies from the distro and
  `%LOCALAPPDATA%\wsldrive`; Direction B warns when the distro lacks `fuse3`.

### Security

- **Peers authenticate** with a per-mount 128-bit shared secret from the platform
  CSPRNG, passed through the environment (never a command line) and compared in
  constant time. `wsldrived` refuses to run unauthenticated unless you pass
  `--insecure-no-auth`.
- Peer paths are confined to the served root: `..`, absolute and drive-letter
  paths are rejected and the resolved path is re-checked against the root.
- Wire-count-driven allocations are bounded, so a malformed frame cannot make
  either side commit gigabytes.
- Agent sessions are capped and reaped, and a peer that does not authenticate
  within 10 s is dropped, so idle connections cannot hold the session slots.
- Release binaries are **unsigned** (SmartScreen will warn); every release
  publishes `SHA256SUMS.txt`.

### Known limitations

- The mount follows a **symlink inside the tree** to its target, even outside the
  served root — so do not serve a tree containing links you would not expose.
- **Symlinks can be read but not created** through the mount: `readlink` and
  following a link work (a relative target resolves on the mount; an absolute
  target names a path on the *serving* side, so from the other OS it dangles),
  but `ln -s` on the mount is not supported yet.
- Hard links are reported as independent files (`st_nlink` is not preserved).
- Names the tree cannot represent — a backslash, which systemd uses in unit
  filenames — are dropped from the mount and reported as `N entries dropped`.
- Direction B needs a one-time elevated Hyper-V socket registration and a single
  `wsl --shutdown`; the installer does both.
- WSL2 only. WSL1 has no VM boundary and is unsupported by design.
