<p align="center">
  <img src="assets/logo.svg" alt="wsldrive logo" width="120" height="120">
</p>

# wsldrive

[![CI](https://github.com/wslkit/wsldrive/actions/workflows/ci.yml/badge.svg)](https://github.com/wslkit/wsldrive/actions/workflows/ci.yml)

**Cross the WSL2 filesystem boundary at native speed — in both directions.**

Anyone doing real work in WSL2 hits the same wall: files on the *other* side of the VM boundary are
slow. Opening a WSL source tree from Visual Studio or Explorer crawls over `\\wsl.localhost`; a Linux
build reading `/mnt/c` stalls on every file. It's the single most common WSL2 complaint, and it taxes
every edit-build-test loop that spans the two worlds.

`wsldrive` makes that boundary disappear. It keeps the whole directory tree's metadata in RAM on the
side that's reading, caches file contents, and lets the kernel keep those pages warm behind it — so
cross-boundary access runs **6–20× faster on reads** (more on metadata) than the paths Windows and WSL
ship:

|   | today (OS path) | with wsldrive | speedup |
| **Windows reading WSL files** (read 3000 files) | 1920 ms (`\\wsl.localhost`) | 295 ms | **~6.5×** |
| **Windows reading WSL files** (read 3000 files) | 2132 ms (`\\wsl.localhost`) | 259 ms | **~8×** |
| **WSL reading Windows files** (read 3000 files) | 4842 ms or more (`/mnt/c`) | 230 ms | **~20× or more** |
| directory walk, either direction | 41–137 ms or more | 10–18 ms | **~4–10×** |

Both directions are read-write and mount *alongside* the built-in paths — nothing to replace, no kernel
driver of its own (WinFsp on Windows, libfuse3 in WSL). Measured 2026-12-16 on WSL 3.1.0; full numbers in
[`bench/RESULTS.md`](bench/RESULTS.md).

- **Direction A — WSL2 ext4 as a Windows drive letter.** Windows-only tools (Visual Studio, GitHub
  Desktop, Explorer/Search, Unity, Office) reach a WSL source tree without paying the `\\wsl.localhost`
  Plan 9 tax. Explorer and file watchers see changes made inside WSL, and the drive survives a
  dropped connection: it reconnects by itself, and while WSL is stopped it keeps listing and
  serving cached files without starting the VM again.
- **Direction B — a Windows drive mounted inside WSL2.** Linux tools read/write an NTFS tree without the
  `/mnt/c` 9P/virtiofs tax — and a Windows-side edit fires `inotify`, so
  [watch mode works](#watch-mode-works-inotify-across-the-boundary). `chmod` and `chown` persist.
- **Both directions:** `wsldrive path` / `wsldrive shell` translate paths and open a shell across a
  mount, and [`wsldrive fsmonitor`](#faster-git-status-wsldrive-fsmonitor) lets `git status` ask the
  mount what changed.

WSL2 only. WSL1 has no VM boundary (DrvFs runs in the NT kernel, `\\wsl$` is served in-process), so it
has neither problem and is unsupported by design.

## Install

The installer confirms each choice with you first, then does *everything else itself* — installs the
binaries, checks that [WinFsp](https://winfsp.dev) is present (it tells you where to get it if not;
`install.ps1 -WinFspMsi <path>` chain-installs a downloaded MSI), creates an at-logon task that mounts on
every boot, and removes all of it on uninstall (tasks, running mounts, binaries, the copies staged into
your distro). The only thing you supply is what to mount where.

**Two modes:**

- **Easy (default) — Direction A only.** Mounts a WSL folder as a Windows drive letter over loopback TCP.
  No elevation for the mount, no registry changes, no WSL restart; the drive is visible to your normal
  apps and comes back on every reboot. This is the common case and the biggest WSL2 pain.
- **Advanced — Direction A *and* B, side by side.** Adds a Windows folder mounted *inside* WSL
  (a Linux path, not a drive letter). The installer **measures** the loopback round-trip to your
  distro and picks Direction B's transport from that (see [Transports](#transports)); on current WSL
  that means plain TCP, with no registry changes and no `wsl --shutdown`.

### 1. Download the installer (easiest — no build)

Grab **`wsldrive-setup.exe`** from the [latest release](https://github.com/wslkit/wsldrive/releases/latest)
and run it. The wizard sets up Direction A by default; tick **Advanced** to also add Direction B.

Each release also ships `wsldrive-windows-x64.zip` (everything the script route needs: the Windows and
Linux binaries plus `install.ps1`), the standalone Linux binaries `wsldrive-linux-x64` /
`wsldrived-linux-x64`, and `SHA256SUMS.txt` to verify the downloads (the binaries are unsigned, so
SmartScreen will warn on first run).

### 2. Run the script (no packaging — for CI, locked-down machines, or preference)

Download `wsldrive-windows-x64.zip` from the [latest release](https://github.com/wslkit/wsldrive/releases/latest)
(or clone the repo), then from an **elevated** PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1   # interactive: Direction A (easy)
scripts\install.ps1 -Advanced        # also offer Direction B
scripts\install.ps1 -DryRun          # print the full plan, change nothing
scripts\install.ps1 -Unattended -DriveLetter W -Distro Ubuntu -WslRoot '~' -Yes          # Direction A
scripts\install.ps1 -Unattended -DriveLetter W -WinRoot C:\projects -Mountpoint '~/win' -Yes  # A + B
scripts\install.ps1 -Uninstall       # remove tasks + registration + binaries
```

### Several mounts at once (multiple distros)

Pass a config file and each entry becomes its own mount, with its own port and its own
logon task — so multiple drives and multiple distros coexist:

```powershell
scripts\install.ps1 -Config wsldrive.json
```
```json
{ "mounts": [
    { "drive": "W", "distro": "Ubuntu", "wslRoot": "~" },
    { "drive": "Y", "distro": "Debian", "wslRoot": "~/work" },
    { "winRoot": "C:/projects", "mountpoint": "~/win", "distro": "Ubuntu" }
] }
```

`direction` is inferred (`drive` → A, `winRoot` → B) and `port` is auto-assigned unless you set
it. Colliding drive letters, ports, or task names are rejected up front. See
[`wsldrive.example.json`](wsldrive.example.json). Re-running the installer stops the old mounts,
replaces the binaries, removes tasks the new config no longer defines, and starts the new set.

### 3. Build the installer from source

```powershell
.\scripts\build.ps1                       # build wsldrive.exe / wsldrived.exe first
.\scripts\build-installer.ps1             # compile the wizard -> installer\dist\wsldrive-setup.exe
```

`build-installer.ps1` needs [Inno Setup](https://jrsoftware.org/isdl.php) (pass `-InstallInno` to fetch
it via winget). The GUI wizard is a thin front-end that drives `install.ps1`, so routes 1–3 all do
exactly the same thing. CI dry-runs every `install.ps1` code path and compiles the wizard on each
change; the elevated, real-WSL pass is a short [manual checklist](docs/release-checklist.md) per release. Releases (and their `wsldrive-setup.exe`) are produced automatically by the
`Release` workflow on each `v*` tag. To run wsldrive manually without installing, see [Usage](#usage).

## How it works

Two small user-space binaries, no kernel drivers of wsldrive's own:

- **`wsldrived`** — the *agent*: serves a directory tree (snapshot, file contents, writes) and watches
  it for changes (`ReadDirectoryChangesW`+IOCP on Windows, inotify on Linux), pushing coalesced
  invalidations.
- **`wsldrive`** — the *client*: mounts the served tree as a filesystem (WinFsp on Windows, libfuse3 in
  WSL, one FUSE3 implementation) backed by an in-RAM metadata mirror and a content cache. In WSL it
  also turns each invalidation into a real `inotify` event, so watch-mode tools see far-side changes.

Either binary can host either role, so the same code serves both directions — the direction is just
which side runs the agent and which runs the mount.

**Metadata in RAM.** The whole tree (names, sizes, mtimes, mode→attributes) loads on mount and stays
coherent via pushed invalidations, so `stat`/`readdir`/`open`/negative lookups never cross the boundary.

**Content cache + read-ahead.** Small files (≤ 8 MiB) are cached whole in RAM, keyed by path and
validated against the mirror's (mtime, size); the cache is LRU-evicted to a byte budget (256 MiB by
default) and dropped on invalidation. On a read miss the file's directory is bulk-fetched in one `ReadMany` round-trip, so a
sequential reader pays one request per directory, not per file. On mount the client also **warms the
cache in the background** — it queues every directory whose small files fit the cache budget, so the
first reads a tool makes are already hot and cold-read latency is avoided (disable with `--no-prefetch`).

**Writes** are write-through by default (durability = the source filesystem); `--writeback` coalesces a
file's writes and flushes on `fsync`/close for write-heavy work.

### Transport

The wire protocol is a small framed binary protocol (24-byte little-endian header + payload) over a
stream socket. Two transports:

- **Hyper-V sockets** (`AF_HYPERV` on Windows, `AF_VSOCK` in WSL). WSL2 routes hvsocket
  host→guest, so the **WSL side listens** (`vsock://any:<port>`) and the **Windows side connects**
  (`hv://{<wsl-vm-guid>}:<port>`). Not IP, so no firewall involvement. Needed for Direction B only on
  machines where the loopback relay is slow; see [Enabling hvsocket](#enabling-the-hyper-v-socket-transport).
- **Loopback TCP** — works in NAT and mirrored WSL networking, and needs no setup at all. Always
  used for Windows→WSL (Direction A). Whether it is fast enough for WSL→Windows (Direction B)
  depends on the machine, so wsldrive measures rather than assumes.

#### Which one you get, and why it is measured

hvsocket exists because the WSL localhost relay used to cost **seconds** per round-trip, which made
Direction B unusable over TCP. On current WSL it costs a fraction of a millisecond, and where that
holds plain TCP is the better choice: no `HKLM` registration, no `wsl --shutdown` during install, no
Hyper-V admin at run time — and so no elevated logon task, which means the write-capable Windows
agent no longer runs as Administrator.

This **cannot be decided from your WSL version**. A running WSL2 VM keeps the kernel it booted with,
so a machine whose WSL updated months ago can still be on the old kernel until the VM next restarts —
and two machines reporting the same `wsl --version` can behave differently. So the installer probes:

```powershell
wsldrive probe-transport --distro Ubuntu   # prints the median round-trip in ms
                                           # exit 0 = TCP is fine, 1 = use hvsocket, 2 = could not measure
wsldrive doctor --probe-transport          # the same measurement, in doctor's report
```

Under ~5 ms the installer picks TCP; above it, hvsocket (and then does the registration and the WSL
restart). Pass `-NoHvsocket` to force TCP, or `-Advanced` with hvsocket left on to force that; an
explicit flag always wins over the probe.

### Semantics (ext4 ↔ Windows)

| ext4 | Windows view |
|---|---|
| case-sensitive names | case-preserving; case-colliding siblings flagged, the shadowed one hidden |
| symlinks | readable (`readlink`, following); relative targets resolve on the mount, absolute ones name the serving side; creating links is not supported |
| mode bits | Direction A (drive letter): fixed `0644` files / `0755` directories, and `chmod` from Windows is accepted but not forwarded, so ACL edits never rewrite Linux permissions. Direction B (inside WSL): `chmod` reaches the Windows agent. With `wsldrive mount … --metadata` it is stored in the `$LXMOD` extended attribute, the format `/mnt/c` uses with `-o metadata`, so `chmod +x` and `chmod 600 ~/.ssh/id_*` survive a remount and both mounts see the same modes. Without `--metadata` the mount reports a mode derived from the read-only attribute and accepts `chmod` without changing it, so `git` probes `core.filemode` correctly. Owner and group are always the mounting user. No ACL emulation. |
| ns mtime | truncated to 100 ns |
| hard links | reported as independent files (`st_nlink` not preserved) — known limitation |
| names illegal on Windows (`: ? * < > \| "`, control chars, trailing dot/space) | mapped to U+F0xx (WSL/Cygwin convention), round-tripping |
| sockets / fifos / devices | hidden |

A `.wsldriveignore` at the served root (gitignore-style: `node_modules/`, `*.log`, `/build`, …) excludes
paths from the mount and from sync.

### Watch mode works (`inotify` across the boundary)

Edit a file from a Windows editor and `vite`, `nodemon`, `tsc --watch`, `jest --watch`, `air` and
`cargo-watch` reload — on a Direction B mount, with no plugin, no preload and no polling.

They do not, on `/mnt/c` or anywhere else. A change made by a Windows application raises no `inotify`
event inside WSL2, so a Linux watcher never fires. Nothing errors; the tooling just quietly stops
reacting, which is why people lose an afternoon to it before finding
[microsoft/WSL#4739](https://github.com/microsoft/WSL/issues/4739).

wsldrive already carries every far-side change across as an invalidation, so the mount knows what
happened within milliseconds. It turns each one into a real kernel event by replaying the operation
on the mount itself — a write becomes an mtime-only `utimensat` (`IN_MODIFY`), a creation a `mknodat`
(`IN_CREATE`), a rename a `renameat`, so the two halves arrive paired under one cookie rather than as
an unrelated delete and create. The events are the kernel's own, so any watcher sees them.

On by default. `wsldrive mount --no-inotify` turns it off. Mechanism, guarantees and the two things
it does not cover: [`docs/inotify.md`](docs/inotify.md).

The other way round works too. On a Direction A drive, a change made inside WSL raises a Windows
change notification, so Explorer refreshes by itself and `ReadDirectoryChangesW` watchers (Visual
Studio, VS Code, JetBrains IDEs, Gradle, .NET `FileSystemWatcher`) fire. `\\wsl.localhost` raises none
([microsoft/WSL#7674](https://github.com/microsoft/WSL/issues/7674)). A rename arrives as a removal
followed by an addition, because WinFsp's FUSE layer has no rename notification. `--no-notify` turns
it off.

### What gets served (and what doesn't)

The default root is your **home directory** (`~`) — that is where the work is, and it keeps the tree
small. You can serve any path, including the whole distro:

```powershell
wsldrive mount W: --distro Ubuntu --wsl-root /          # the entire root filesystem
```

The scan **stays on the root's filesystem**. A directory that is a mount point for another filesystem
is still listed, but appears **empty** rather than being descended into. That is what makes `/`
practical: `/proc`, `/sys`, `/dev` and `/run` show up as empty directories instead of adding ~43k
entries of churn, and `/mnt/c` is not pulled back across the boundary (which would otherwise mirror
your whole Windows drive through WSL and back). On this machine `/` is ~80k entries, which the in-RAM
mirror handles comfortably. Pass `wsldrived --cross-filesystems` to descend into mount points anyway.

**Names the tree cannot represent are dropped, not fatal.** A backslash is a path separator here, but a
legal filename character on Linux — systemd writes `system-systemd\x2dcryptsetup.slice`, so `/usr`
contains such names. Those entries (and anything beneath them) are skipped and reported
(`N entries dropped`), so one odd name never costs you the whole mount.

**Non-goals:** replacing `/mnt/c` (wsldrive mounts alongside it); general-purpose bidirectional sync;
kernel drivers or signing beyond WinFsp's.

## Usage

### Direction A — mount a WSL ext4 tree as a Windows drive

Requires the [WinFsp](https://winfsp.dev) runtime (the Developer/SDK feature is only needed to *build*
wsldrive). From any PowerShell:

```powershell
wsldrive doctor                                            # check WinFsp + WSL
wsldrive mount W: --distro Ubuntu --wsl-root ~/project     # launches the agent in the distro, mounts W:
wsldrive mount W: --distro Ubuntu --wsl-root ~/project --hvsocket   # ... over Hyper-V sockets
```

`--distro` auto-launches `wsldrived` in the distro over `wsl.exe`, mounts, and tears it down on exit
(the agent self-terminates if the Windows side goes away). Ctrl+C unmounts cleanly. To attach to an
agent you started yourself: `wsldrive mount W: --connect tcp://127.0.0.1:7788`.

**A lost connection is a pause, not the end of the mount.** If the agent goes away (it crashed, was
killed, or the transport dropped), the mount stays up: directory listings and cached files keep
working, and other requests wait while the client re-dials with backoff from 100 ms to 5 s. An agent
the mount launched is relaunched; a Direction B mount waits for the agent to dial in again. Once the
link is back, the client re-runs the handshake and fetches a fresh snapshot, so anything that changed
meanwhile shows up, and watchers get the same "tree was replaced" signal a watcher overflow produces.
A request that waits longer than 30 s fails with `EIO`; `--reconnect-timeout S` changes that, and
`--no-reconnect` restores the old behaviour of unmounting when the connection drops. Read-only
requests cut off mid-flight are retried. A write in flight at that moment fails, because the client
cannot tell whether it reached the disk.

**A mounted drive never starts WSL by itself.** If the agent went away because WSL itself stopped
(`wsl --shutdown`, the idle timeout, an update), a `--distro` mount does not relaunch it. Relaunching
goes through `wsl.exe`, which would boot the VM again, and a scanner or indexer touching the drive
would then keep WSL running for good ([microsoft/WSL#42511](https://github.com/microsoft/WSL/issues/42511)).
Until something else starts the distro, the drive keeps listing directories and serving files it has
cached, and everything else fails at once instead of after the 30 s wait. The client checks with
`wsl -l --running`, which does not start the VM. When the distro is running again, the agent is
relaunched and the drive is back to read-write. `--wake-wsl` restores relaunching right away.

### Direction B — mount a Windows drive inside WSL

One command, run in WSL (launches the Windows agent via interop and mounts over hvsocket):

```bash
wsldrive mount /tmp/win --win-root 'C:/project' \
  --win-agent /mnt/c/path/to/wsldrived.exe --hvsocket
```

Or attach to an agent started on Windows yourself:

```bash
# on Windows:  wsldrived.exe --root C:\project --listen tcp://127.0.0.1:7788
# in WSL:      wsldrive mount /tmp/win --connect tcp://127.0.0.1:7788
# Keep the agent on loopback: WSL2 forwards localhost, so binding 0.0.0.0 buys
# nothing and would expose a read-write file server to the whole network.
```

#### Terminals run as administrator see the mount too

WSL runs programs started from an administrator window in a separate mount namespace, copied once
from the normal one. A mount made at an ordinary path after that copy is invisible there, so a dev
server in an administrator terminal would see an empty folder. A mount under `/mnt/wsl` reaches
both, because WSL shares that folder across namespaces.

So a Direction B mount goes to `/mnt/wsl/wsldrive-<uid>/<name>`, and the mountpoint you give
(`~/win`) becomes a symlink to it. Paths through `~/win` work as before.
- `pwd -P` and anything else that resolves links shows the `/mnt/wsl` path.
- `wsldrive path` and `wsldrive fsmonitor` accept either spelling.
- On unmount, `~/win` is an empty directory again.
- After a crash or `wsl --shutdown`, the symlink is left dangling until the next mount, which
  reuses it.

`/mnt/wsl` is writable by every user in every distro, so nothing found there is trusted:
- `wsldrive-<uid>` must be a real directory (not a symlink), owned by you, with mode 0700, and
  `/mnt/wsl` must be sticky.
- Only a missing or empty directory is turned into a symlink; anything with content is left alone.

If any check fails, the mount is made at the path itself, as before, with a one-line note saying
why. `--direct-mount` asks for that layout outright.

The mount is also reachable from your other distros at the `/mnt/wsl` path. Only your own uid can
open it, because wsldrive does not mount with `allow_other`, so even root in another distro is
refused.

### Paths across a mount: `wsldrive path` and `wsldrive shell`

`wslpath` does not know about wsldrive drive letters, and `wsl.exe` started from `W:\proj` does not
land in `/home/me/proj`. `wsldrive path` translates between a path on a running mount and the same
file on the other side, in either direction:

```powershell
wsldrive path W:\src\main.cpp             # /home/me/proj/src/main.cpp
wsldrive path -w /home/me/proj/src        # W:\src
wsldrive shell                            # wsl.exe in the mount's distro, in the matching directory
wsldrive shell make test                  # ... or run one command there
```

```bash
wsldrive path ~/win/docs/a.txt            # C:\Users\me\docs\a.txt   (Direction B, in WSL)
wsldrive path -u 'C:\Users\me\docs'       # /home/me/win/docs
```

`-w` asks for the Windows path and `-u` for the Linux one; without either, you get the side the input
is not on. Relative paths are taken from the current directory, `..` is resolved lexically, the
Windows side matches without case, and names stored escaped on the Windows side (a `:` or `?` in an
ext4 name; see [Semantics](#semantics-ext4--windows)) are decoded on the way to Linux and escaped on
the way back. The longest matching mount wins.

Each mount records itself while it runs: mountpoint, far-side root, distro and pid, in
`%LOCALAPPDATA%\wsldrive\mounts\` on Windows and `$XDG_RUNTIME_DIR/wsldrive/mounts` (or
`~/.local/state/wsldrive/mounts`) in WSL. A clean unmount removes the record, and one left by a
process that is gone is ignored and cleaned up. So `wsldrive path` sees the mounts made on the side
it runs on: Direction A mounts on Windows, Direction B mounts in WSL. Only a mount that launched its
own agent (`--distro` / `--win-root`) knows the far side's root. A bare `--connect` or `--listen`
mount is not recorded.

### Faster `git status`: `wsldrive fsmonitor`

`git status` normally checks every tracked file for changes. A mount already knows every change:
its own, and every one the agent reports from the far side. Installed in a repository on a mount,
`wsldrive fsmonitor` is git's [fsmonitor hook](https://git-scm.com/docs/githooks#_fsmonitor_watchman):
git asks the mount what changed since its last call and checks only those paths.

```bash
cd ~/win/repo                 # a repository on a Direction B mount
wsldrive fsmonitor --install  # --uninstall undoes it
```

Measured on a 10,000-file repository, with `git status` run two seconds apart (the way people run it,
so the kernel's one-second attribute cache has expired):

| | no hook | hook |
|---|--:|--:|
| Direction B (Linux git on a Windows folder) | 127 ms | **16 ms** |
| Direction A (git for Windows on a WSL drive) | 77 ms | 111 ms |

On a Direction A drive the hook does not pay off at this size. git for Windows already lists each
directory in one call, so the hook's own start-up, about 35 ms, costs more than the checks it saves.
`--install` says so there.

The output is identical with and without the hook. The hook never makes `git status` wrong:
- Changes the mount does not know (a token from before a reconnect, a watcher overflow, a gap
  longer than its 65,536-entry ring) make it answer "everything".
- So does a mount that is not running.

git then checks every file, as it does without the hook.

The settings go into `.git/wsldrive-fsmonitor.config`. That file is included only for git that
reaches the repository through the mount, so git on the far side never runs a program of the other
OS. `--install` also turns on git's untracked cache.

This also fixed a mount bug: adding or removing an entry through a mount now updates the directory's
mtime at once, as POSIX requires. git's untracked cache relies on that, and
`git update-index --test-untracked-cache` used to fail on a mount and now passes.

### Enabling the Hyper-V socket transport

WSL2 only routes registered hvsocket services, so once per machine:

1. `powershell -ExecutionPolicy Bypass -File scripts\register-hvsocket.ps1` **(elevated)** — registers
   the vsock service GUIDs (ports 5700–5709).
2. `wsl --shutdown` so the VM picks them up.
3. The WSL VM GUID is discovered automatically via `hcsdiag` (needs Hyper-V admin) or passed with
   `--vm-guid <guid>`.

## Benchmarks

Real-world cross-boundary numbers from `scripts/bench-real.ps1` on this dev machine, measured
2026-12-16 on WSL 3.1.0 (kernel 6.18.64): 3000 small files across 60 directories, median of five
warm runs, in ms. "native" is the same workload run locally on the owning OS, the floor. Full
methodology and history in [`bench/RESULTS.md`](bench/RESULTS.md).

**Direction A — Windows reading a WSL2 ext4 tree:**

| scenario | walk (enumerate) | read (all bytes) |
|---|--:|--:|
| native (in WSL, reference) | 4–6 ms | 30–32 ms |
| `\\wsl.localhost` (Plan 9) | 41 ms | 1890–1950 ms |
| **wsldrive drive** | **10–12 ms** | **293–297 ms** |

**Direction B — WSL reading a Windows NTFS tree:**

| scenario | walk (enumerate) | read (all bytes) |
|---|--:|--:|
| native (on Windows, reference) | 4 ms | 102 ms |
| `/mnt/c` | 137–532 ms | 4842–10436 ms |
| **wsldrive mount** | **13–18 ms** | **227–232 ms** |

So ~4× walk and ~6.5× read against `\\wsl.localhost` (Direction A), and 10× or more on metadata and
20–45× on reads against `/mnt/c` (Direction B), whose times swing widely from run to run. Large
files stream at about 1 GiB/s through a drive and 600 MB/s on a Direction B mount (see RESULTS.md,
"Large files"). Core micro-benchmarks (`core_bench`,
RelWithDebInfo):

| operation | time |
|---|---|
| path lookup, 3 components | ~150 ns |
| readdir, 100 entries | ~150 ns |
| (parent,name)→node probe, 1M entries, hit / miss | 15 ns / 14 ns (`std::unordered_map`: 44 ns) |
| snapshot encode / decode, 100k entries | 2.5 ms / 3.2 ms (36 bytes/entry) |
| coalesce 30k watcher events (10k-file checkout) | ~7 ms |
| BLAKE3 | 4.4 GiB/s |

Run them with `.\scripts\build.ps1 -Bench`, or the end-to-end suite with `.\scripts\bench-real.ps1`.

## Build

Modern C++23, CMake ≥ 3.28 + presets; dependencies (GoogleTest, Google Benchmark, BLAKE3) are fetched by
CMake with pinned hashes. Builds warning-clean under `/W4` (MSVC) and `-Wall -Wextra -Wpedantic
-Wconversion …` (GCC), warnings-as-errors including the linker.

Windows (Visual Studio 2022):

```powershell
.\scripts\build.ps1            # configure + build + unit tests (RelWithDebInfo)
.\scripts\build.ps1 -Bench     # ... and run the micro-benchmarks
```

WSL2 (Ubuntu 22.04+ / Debian 12+):

```bash
sudo ./scripts/wsl-setup.sh    # build-essential, cmake, ninja, libfuse3-dev
cmake --preset linux-release && cmake --build --preset linux-release && ctest --preset linux-release
```

The WinFsp mount builds only when WinFsp is detected (Windows); the libfuse3 mount only when libfuse3 is
detected (Linux) — so CI and minimal builds are unaffected.

## Layout

`src/core` — platform-independent library (metadata tree, string pool, framed protocol, coalescer,
auth token, ignore rules, name escaping, path utils, mount path translation), all unit-tested. `src/net` — sockets
(TCP/vsock/hvsocket) and the framed channel. `src/platform` — watchers and process launchers per OS.
`src/agent` — the scanner, `RootServer`, and the `RemoteRoot` client. `src/mount` — the FUSE3 mount
and the `inotify` bridge.
`src/tools` — the `wsldrive` and `wsldrived` binaries. `tests`, `bench`, `scripts` as named.

## Security

`wsldrived` serves reads *and* write-through mutations (write, create, mkdir, unlink, rmdir, rename,
truncate), so a peer that gets past the handshake can modify the served tree with your permissions.

**Peers authenticate with a per-mount shared secret.** The launcher generates a 128-bit token from the
platform CSPRNG and passes it to both ends through the *environment* (forwarded across the WSL boundary
with `WSLENV`, so it never appears in a command line, which any local process can read). The agent
compares it in constant time during the `Hello` handshake and drops the session on mismatch. This is
automatic for `wsldrive mount` — you never see the token.

Running the agent by hand requires the same: set `WSLDRIVE_TOKEN` in its environment and in the
client's. `wsldrived` **refuses to start** without one unless you pass `--insecure-no-auth`, which
accepts any local peer — only do that on a machine where you trust every process.

Paths from a peer are confined to the served root: `..`, absolute and drive-letter paths are rejected
and the resolved path is re-checked against the root. Note that a **symlink inside the tree is
followed**, so a link pointing outside the root resolves to its target — don't serve a tree containing
links you would not expose.

Release binaries are **unsigned** (Windows SmartScreen will warn); each release publishes
`SHA256SUMS.txt` so downloads can be verified.

## Changelog

Release notes and known limitations: [CHANGELOG.md](CHANGELOG.md).

## License

[MIT](LICENSE). WinFsp (a runtime dependency for Direction A) is licensed separately under GPLv3 or a
commercial license and is **not** bundled — install it from winfsp.dev (the installer checks for it and
points you there).
