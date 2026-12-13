# Steam on HobbyOS (x86_64 compat track) — the installer, and the road to the login prompt

Status: **lane open, 2026-12-12.** The real Steam installer (Valve's own
`steamrt64` bootstrapper) runs on HobbyOS x86_64: it creates its install tree,
loads its CA bundle, resolves and connects to Valve's CDN over TLS, downloads
the 505 MB client package and starts extracting it onto the `/EXT` volume.
Reaching the **login prompt** is a separate, larger step: that prompt is drawn
by `steamwebhelper` (CEF/Chromium), not by the native client — see §6.

Everything here is measured on `ARCH=intel` (x86_64). ARM has no compat track
(`docs/linux-abi.md` §2), so nothing in this document applies to `ARCH=arm`.

---

## 1. Which Steam binary, and why it matters

Steam ships **two** clients, and the difference decides whether HobbyOS's
x86_64-only compat track can run one at all:

| artefact | arch | note |
|---|---|---|
| `ubuntu12_32/steam`, `steamrt32/steamclient.so`, `webkit_ubuntu12` (CEF) | **i386** | the classic Linux client; needs 32-bit ELF loading, a 32-bit glibc, 32-bit X11/GL and a 32-bit CEF |
| `steamrt64/steam`, `steamrt64/steamclient.so`, `steamui.so`, `steamrt64/steamwebhelper` | **x86-64** | the SteamRT3 client (`steam.sh`: `$STEAMROOT/steamrt64/steam`, opt-in marker `.steam-enable-steamrt64-client`) |

The 64-bit client's highest required symbol version is **GLIBC_2.30**
(`readelf -V` on `steamclient.so`, `steamui.so`, `steamrt64/steam`), so the
**glibc 2.31 pin the tree already uses** (the M1 gate's `libc6_2.31` +
`libgcc-s1`) is sufficient — no newer runtime, and therefore **no i386 work**,
is required for this lane.

The bootstrapper's own dependency list is just `libdl libm libpthread libc`
`ld-linux-x86-64.so.2`; its TLS stack is built in (no libssl/libcurl edge), so
the only thing it needs from the host is a correct socket stack, a trust store
and a working name resolver.

## 2. The ladder (each row is a real boot, not a plan)

| step | evidence row in the serial log | state |
|---|---|---|
| loader accepts the 11.9 MB ET_DYN + `PT_INTERP /lib64/ld-linux-x86-64.so.2` | `elf loader: PT_INTERP mapped: interp_base=0x1008000000 exe_base=0x1000000000` | ✅ |
| ld.so enters it as a Linux-ABI process | `v2 loader: PID=7 ... abi=0x1 interp=0x1008000000` | ✅ |
| glibc 2.31 initialises it | `CProcessEnvironmentManager is ready, 5 preallocated environment variables.` | ✅ |
| Steam finds its install root and writes `~/.steam` | `Updating symlink: /EXT/HOME/.steam/steam -> /EXT/STEAM/` | ✅ |
| tier0 thread/semaphore layer comes up | (no more `semaphore creation failed` assertion after `semget/semop/semctl` landed) | ✅ |
| trust store loads | (no more `opensslconnection.cpp: unable to load trusted SSL root certificates`) | ✅ |
| DNS + TCP to the CDN | `[NET] getaddrinfo rc=0`, `[NET] connect=0`, `[NET] read=7` (a TLS record from 199.232.215.82) | ✅ |
| manifest fetch + package download | `Downloading update (505432 of 505432 KB)` | ✅ |
| package extraction + commit onto ext2 | `Download Complete.` → `Extracting package...` (~40 s) → `Installing update...` → **`Update complete, launching...`** | ✅ |
| the installed tree (Valve's layout) | `/EXT/STEAM/{steamrt32,steamrt64,linux64,ubuntu12_32,ubuntu12_64,graphics,public,package,...}`, 2.2 G used of the 8 G volume | ✅ |
| client startup + runtime re-exec | `Startup - Steam Client launched with: '/EXT/STEAM/steamrt64/steam'` → `ReexecToLauncher: steamrt3 client enabled` → `ReexecSteamLinux: re-launching steam in SteamRT runtime` | ✅ |
| the client's first missing DSO | `.../pv-runtime/steam-runtime-steamrt/bin/srt-logger: error while loading shared libraries: libglib-2.0.so.0` | ❌ §6 (GLib stack) |
| login window | `steamwebhelper` + `libcef.so` (CEF/Chromium) | ❌ §6 |

Two further rows from that same launch (they come after the pid/pipe cleanup,
i.e. from the client process itself):

| observation | row |
|---|---|
| the runtime wrapper asks for a process clone that shares the fd table | `[LCOMPAT] clone refused flags=0x800600 (process clone with CLONE_FILES)` |
| the client does not survive that refusal | `[KERNEL] pid=10 (steam) memory fault VA=0 PC=0 … ret=0x10801F0D24 -> killed` (plus `[LCOMPAT] fault sig=11 pid=10`) |

`flags=0x800600` is `CLONE_FS|CLONE_FILES|CLONE_UNTRACED`.  The refusal is
deliberate and documented in `linux_compat_thr.c`: fd tables are group-owned, so
"separate process, shared fd table" is not expressible today (`CLONE_FS` alone is
supported).  Supporting it means a per-process or shared fd-table object — a
structural change, not a table row.  Its practical effect here is the PC=0 crash
that follows, because the caller treats the -EINVAL as fatal in a path with no
check.

Reference for the end state: on a Linux box the same `steamrt64/steam`, run
headless under Xvfb, produces the **"SIGN IN WITH ACCOUNT NAME / OR SIGN IN
WITH QR"** window — drawn by `steamwebhelper` (CEF), i.e. by Chromium.

## 3. What this lane added to the compat layer

All of it lives in files that already own the relevant surface (the rule for
this work: no new compat file unless a subsystem has none).

| gap (measured) | fix | file |
|---|---|---|
| `semget` → `-ENOSYS`, then `tier0/threadtools.cpp (2121): Assertion Failed: semaphore creation failed` + `Thread synchronization object is unuseable`, and the client parks forever | SysV semaphores: `semget` 64, `semop` 65, `semctl` 66, `semtimedop` 220 — counter sets, atomic op vectors, `IPC_NOWAIT`→`EAGAIN`, block-through-the-scheduler | `src/kernel/linux_compat_shm.c` (next to SysV shm) |
| blocking primitive for a retried syscall | `linux_compat_park_retry()` — park with the syscall rewound, one implementation (the nanosleep one) | `src/kernel/linux_compat.c`, `src/include/linux_compat.h` |
| `mknod` → `-ENOSYS`, then `steamexe/steamglobalinstance.cpp (384): m_NamedPipe >= 0` (glibc's `mkfifo` goes through `__xmknod`) | `mknod` 133 / `mknodat` 259: `S_IFIFO` creates the node (a regular-file placeholder — this kernel has no named pipes; see the comment), other formats `-EPERM` | `src/kernel/linux_compat_misc.c` |
| `steamclient.so` needs six X extension sonames as **files** (DT_NEEDED), even though the server has none of the extensions | `libXrandr.so.2 libXrender.so.1 libXfixes.so.3 libXtst.so.6 libXcomposite.so.1 libXdamage.so.1` from one source, each answering "no such extension" honestly | `src/user/xcompat/xt_null.c` + `required-xt.txt` + `Makefile.inc` gate |
| `libXext.so.6` is also DT_NEEDED, but eight of its thirteen names are **already real** in the compat libX11 (MIT-SHM + shape queries) | `libXext.so.6` exports exactly the six names libX11 lacks and *nothing else*, with a gate that fails on any extra export — a stub `XShmAttach` there would win the global-scope lookup and silently disable shared memory for the session | `src/user/xcompat/xext_null.c` + `required-xext.txt` |
| name resolution: `getaddrinfo` → `EAI_SYSTEM` even with `/etc/resolv.conf` right (glibc 2.31 `dlopen`s `libnss_dns.so.2`) | stage `libnss_dns.so.2` / `libnss_files.so.2` / `libresolv.so.2` + `/etc/nsswitch.conf` (`hosts: files dns`) | `tools/steam/steam_boot.sh` (staging) |
| TLS trust store: `unable to load trusted SSL root certificates` → `http error 0` | `SSL_CERT_FILE=/CERTS/CA.PEM` (the bundle every image already ships) **and** the Debian path `/etc/ssl/certs/ca-certificates.crt` | `src/user/steamlaunch.c`, `tools/steam/steam_boot.sh` |

Storage: the client writes ~1.5 GB, and the boot image is 1 GiB, so the install
root lives on the Makefile's existing **`CPDATA`** ext2 volume (mounted at
`/EXT`, `tools/cp/mkcpdata.sh`).  The FAT/ext4 root only carries the glibc pin
(`/lib64`, `/lib/x86_64-linux-gnu`, `/LIB64`), `/etc`, `/CERTS` and the wave.

### 3a. The silent second run

After the installer completes, the next launch exited 0 without printing a
single row.  The cause was its own single-instance rendezvous: `steam.pid` +
`steam.pipe` from the killed run still existed, so it forwarded its command
line to a "running" client that was not there.  `steam.sh` validates that pair
through `/proc/<pid>/fd`, which this kernel does not expose, so the launcher
removes both files before spawning — and the client then starts and names its
first missing DSO (§6).

## 4. Running it

```bash
# build + boot (x86_64 MODE=test; the wave is STEAM.BIN, the launcher)
bash tools/steam/steam_boot.sh

# reuse the built image and the existing /EXT volume (resume an install)
bash tools/steam/steam_boot.sh --no-build --keep --timeout 1500

# the network question on its own, one boot, one process
bash tools/steam/steam_boot.sh --no-build --probe
```

`tools/steam/fetch_steam.sh` pulls the bootstrapper from the
`steam_client_steamrt64` manifest and verifies the sha256 the manifest itself
publishes (the package name carries Valve's git rev, so a pinned URL rots).

`src/user/steamlaunch.c` is the native launcher: it creates the install root
and `HOME`, writes the `steamrt64` opt-in marker, sets the environment
(`HOME`, `LD_LIBRARY_PATH`, `SSL_CERT_FILE`, `STEAM_RUNTIME=0`), spawns the
compat process with `spawn_ex`, honours Steam's `MAGIC_RESTART_EXITCODE` 42 by
re-running it, and finally **prints the client's own `logs/*.txt` to the serial
console** — the only way its evidence reaches a headless guest.

## 5. Measured pitfalls (each cost a boot)

1. **The root is ext4 now, and ext4 is case-sensitive.** Staging the pin at
   `/LIB64` (the FAT-era name) leaves `PT_INTERP /lib64/ld-linux-x86-64.so.2`
   unresolvable → `v2 loader: ELF load refused rc=-2`.  Stage `/lib64`,
   `/lib/x86_64-linux-gnu` **and** `/LIB64`.
2. **A reused OVMF `-pflash` file accumulates boot entries.** One run left an
   `UEFI HTTPv4` entry; the next boot spent the whole deadline on network-boot
   timeouts (`Could not retrieve NBP file size from HTTP server`).  Copy a
   fresh OVMF every run.
3. **`QEMU_ARGS` on the make command line replaces the makefile's
   `-display none`** (a command-line variable wins over `+=`), so a headless
   run must pass `-display none` itself or QEMU dies `gtk initialization
   failed`.
4. **`getaddrinfo` is not "the network is up".** DHCP can be complete, UDP DNS
   reachable and `/etc/resolv.conf` correct, and glibc still answers
   `EAI_SYSTEM` because `libnss_dns.so.2` is absent.  The `--probe` mode exists
   so this costs one boot, not one per attempt.
5. **Valve's platform directory must be spelled exactly `steamrt64`, lowercase.**
   Staged as `/EXT/STEAM/STEAMRT64/steam` the bootstrapper downloads and extracts
   fine and then reverts the whole update:
   `BCommitUpdatedFiles: failed to rename package/tmp/./steamrt64/chrome_100_percent.pak_
   -> ./steamrt64/chrome_100_percent.pak (error 2)` — ENOENT because the
   destination directory is not there (ext2 is case-sensitive).  With
   `/EXT/STEAM/steamrt64/steam` it prints `Update complete, launching...`.
6. **Firmware needs a real variable store.** A single `-pflash OVMF_CODE_4M.fd`
   is code with no valid var store: BdsDxe reports
   `failed to load Boot0002 "UEFI QEMU NVMe Ctrl 1234 1" ... Not Found` and falls
   through to PXE/HTTP boot.  Pass `-drive if=pflash,format=raw,unit=1,file=OVMF_VARS_4M.fd`
   (fresh per run) next to the Makefile's code unit.
7. **The 8.3/FAT habit hides long names.** The installer's own paths
   (`/EXT/STEAM/STEAMRT64/STEAM`) are long names resolved by the ext2 driver,
   not FAT; `tools/disk_inject.py` puts files on whichever root the image has.

## 5a. Scope: the IceWM desktop is the only desktop this lane targets

Two consequences, both encoded in `tools/steam/steam_boot.sh --desktop`.

**Build: `MODE=desktop DESKTOP=icewm MEDIA_SKIP=1`.**  IceWM needs the X stack's
`server` and `icewm` stages and nothing from the media apps; `MEDIA_SKIP=1` keeps
`GTK_BIN` (the GTK3 port demo) and `PAROLE_BIN` (the video player, and ffmpeg with
it) out of the image.

**The desktop build used to be blocked one stage earlier, by ONE flag.**  When the
X prefix lacks a required binary, `make disk.img` falls back to
`third_party/x11/build.sh --stage all`, whose stage list runs `gtk` *before*
`server` — so the GTK stage's failure took the whole IceWM image with it, even
with `MEDIA_SKIP=1`.  The failure was not really GTK's: the meson cross files
carried `-Wno-unused-but-set-global`, a **GCC 15** warning name, and meson runs
every compiler probe with `-Werror=unknown-warning-option`.  One unknown flag made
every `cc.compiles()` in the X stack fail, which surfaced as

- glib: `Compiler provides no native 16-bit integer type` (all `cc.sizeof()` = -1),
- pixman: `ssse3 Support unavailable, but required`,
- and a wall of `Compiler for C supports arguments -fvisibility=hidden: NO`.

Fixed in `third_party/x11/cross/meson-intel.ini` and `meson-arm.ini` (clang's
spelling is `-Wno-unused-but-set-variable`).  After it: `--stage server` produces
`XHOBBY.BIN`, `--stage icewm` produces `ICEWM.BIN`/`ICESH.BIN`/`ICEWMBG.BIN`/
`HBHOST.BIN`/`XCALCR.BIN`/`XEYESR.BIN`, and the IceWM disk builds.  The recipe to
get there without `--stage all`:

```bash
bash third_party/x11/build.sh --arch intel --stage server -j 40
bash third_party/x11/build.sh --arch intel --stage icewm  -j 40
make ARCH=intel MODE=desktop DESKTOP=icewm MEDIA_SKIP=1 TOOLS_SKIP=1 disk.img
```

**Launch: through the window host, not straight from the session.**  `/XSTART.TXT`
takes one program per line and the X session spawns it with its own fds, so the
line is

```
HBHOST.BIN STEAM.BIN
```

`HBHOST.BIN` opens a real X11 window under IceWM and plays the desktop's window
protocol for its child — the same `ESC ] X` / `ESC ] G` channel the compat
`libX11.so.6` speaks.  Running `STEAM.BIN` directly would put that protocol on the
session console and nothing would answer it.  The launcher sets `DISPLAY=:0`
**only** in this mode (`-DSTEAM_DISPLAY=":0"`): under `MODE=test` there is no
window host, and a DISPLAY there would park the client in a protocol read instead
of failing the way it does now.

The desktop image is also the one that can be *seen*: the lane boots it with
`-display none` plus a QMP socket, and `tools/steam/qmp_shot.py` takes the
screendumps (`obj/steam/desktop.ppm`), because a headless builder has no GTK
window to look at.

![IceWM session on HobbyOS: taskbar, xeyes, and the window HBHOST opened for
Steam](steam-icewm.png)

That is the measured result of `--desktop` on this lane: the IceWM taskbar and
`xeyes`, and the window `HBHOST.BIN` opened for `STEAM.BIN`
(`[X] [HBHOST] STEAM.BIN pid=18 window=0x800002`).  Steam's own text lands in
that window — currently the `srt-logger: libglib-2.0.so.0` line, because the
client is still blocked on the GLib stack (§6).

## 6. What still stands between this and the login prompt

The prompt is a **Chromium** window.  `steamrt64/steam` starts
`steamwebhelper` with `-uimode=7`, `--user-data-dir=.../config/htmlcache` and
`libcef.so` (219 MB) mapped — on Linux that process paints the sign-in panel,
the QR code and the account fields.

The client's DSO closure, measured from `DT_NEEDED`:

| group | sonames | HobbyOS today |
|---|---|---|
| X11 core + extensions | `libX11`, `libXi`, `libXext`, `libXrandr`, `libXrender`, `libXfixes`, `libXtst`, `libXcomposite`, `libXdamage`, `libX11-xcb`, `libxcb`, `libxkbcommon` | core, Xi, Randr, Render, Fixes, Tst, Composite, Damage ✅; Xext/X11-xcb/xcb/xkbcommon ❌ |
| GL | `libGL.so.1`, `libGLX.so.0`, `libgbm.so.1`, `libEGL` | libGL/libGLX ✅ (`tools/mesa/stage.sh`); gbm/EGL ❌ |
| GLib family | `libglib-2.0`, `libgobject-2.0`, `libgio-2.0` | ❌ — real implementations needed (CEF's Linux message loop is GLib), **sources are vendored** (`third_party/glib-2.88.3`, built statically today by the GTK3 stage) |
| crypto/identity | `libnss3`, `libnssutil3`, `libsmime3`, `libnspr4` | ❌ (Chromium's TLS/cert stack) |
| desktop toolkit bits | `libatk-1.0`, `libatk-bridge-2.0`, `libatspi`, `libdbus-1`, `libcups`, `libexpat`, `libdrm`, `libpango-1.0`, `libcairo.so.2` | ❌ (pango/cairo/freetype/fontconfig exist as vendored *static* trees for the GTK3 port) |
| media/audio/devices | `libasound` ✅, `libpulse` ✅, `libudev` ✅, `libpipewire-0.3`, `libopenal`, `libnm` | stubs or missing |
| Steam's own | `steamclient.so`, `steamui.so`, `libcef.so`, `steamwebhelper`, `libSDL3.so.0` | shipped by the client itself (once extraction completes) |

So the remaining work is not a handful of syscalls: it is **a Linux-ABI build
of the GLib/GObject/GIO stack (sources already vendored), NSS, the ATK/DBus/
CUPS/xkbcommon "desktop present" surface, and then a Chromium (CEF) runtime on
top of the compat track** — plus the syscalls a JIT engine adds (`mmap`
PROT_EXEC for V8, `mprotect` toggling, `memfd`, `/dev/shm`, `timerfd`,
`signalfd`, seccomp-free `--no-sandbox` operation).

A useful intermediate target that needs none of CEF: run
`steamrt64/steamclient.so`'s **console** front (`steamcmd`-style login) once the
GLib family is available — that reaches a text login prompt on the same 64-bit
runtime and exercises the same network/Steam-protocol code the GUI uses.
