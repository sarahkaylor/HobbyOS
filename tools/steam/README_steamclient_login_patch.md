# steamclient_login_patch — keep the Steam Linux client alive through login

`steamclient_login_patch.c` is an `LD_PRELOAD` shared object that patches one
byte in memory in `steamclient.so` after it is mapped, so the Steam client
survives its login flow on HobbyOS instead of aborting with
`std::bad_function_call` / `CCrossProcessPipe::BWrite 32 (Broken pipe)` during
`WaitingForLibraryReady`.

Used by the Clair Obscur: Expedition 33 lane
(`evidence/games/1903340/20261224T1911Z`, VERDICT PASS) and the Horizon Zero
Dawn lane (`evidence/games/1151640/20261223T2130Z`, VERDICT PASS).

## How the auto-scanner works

By default the patcher does **not** hardcode an offset. It watches loaded ELF
modules via `dl_iterate_phdr` for an exact basename match `steamclient.so`
(deliberately ignoring Wine's `lsteamclient.so`), scans all `PT_LOAD`
executable (`PF_X`) segments for the relocation-free 25-byte `CThread::Run()`
signature:

```
48 83 7b 58 00          cmpq  $0x0, 0x58(%rbx)   ; std::function::_M_manager == NULL?
74 2f                   je    +0x2f              ; -> call std::__throw_bad_function_call()
48 89 ef                mov   %rbp, %rdi
ff 53 60                call  *0x60(%rbx)        ; invoke std::function
48 8d bb d8 00 00 00    lea   0xd8(%rbx), %rdi
be 01 00 00 00          mov   $0x1, %esi
```

Before patching `0x2f -> 0x20` (redirecting the jump to the clean worker
epilogue `pop %rbx; xor %eax,%eax; pop %rbp; pop %r12; ret`), it verifies:

1. `+0x20` after `je` starts with `5b 31 c0 5d 41 5c c3` (the clean epilogue),
2. `+0x2f` after `je` starts with `0xe8` (`call rel32`), and
3. the signature occurs **exactly once** in the module's executable segments.

Verified single-hit matches across Steam client builds:

| Steam client | module | matched vaddr of `0x2f` byte |
|---|---|---|
| build `1797451042` | `steamrt64/steamclient.so` | `0x14ff653` |
| build `1797451042` | `linux64/steamclient.so` | `0x1429813` |
| build `1797911173` | `steamrt64/steamclient.so` | `0x14ffe53` |
| 32-bit clients | `{linux32,steamrt32,ubuntu12_32}/steamclient.so` | 0 hits (untouched) |

## Process scoping (CEF / `steamwebhelper` safety)

`patch_init()` checks `readlink("/proc/self/exe", ...)` (stripping any
`" (deleted)"` suffix, with `program_invocation_short_name` fallback) and
activates **only** when the executable basename is `"steam"`. Child processes
that inherit `LD_PRELOAD` — notably `steamwebhelper` (Chromium/CEF zygote and
gpu-process, which assert `sandbox::ThreadHelpers::IsSingleThreaded()` before
`main()` spawns threads), `srt-bwrap`, `pv-adverb`, `wine`, and games — return
immediately from `.init_array` with zero threads spawned.

## Manual override / environment variables

- `STEAMCLIENT_PATCH_OFF=0x...` (env or `-DSTEAMCLIENT_PATCH_OFF=0x...`):
  override auto-scanning and patch a specific virtual offset instead.
- `STEAMCLIENT_PATCH_LOG=/path/to/log`: override the log path
  (default `/tmp/steamclient_patch.log`).
- `STEAMCLIENT_PATCH_DISABLE=1`: disable the constructor entirely.
- `STEAMCLIENT_PATCH_FORCE=1`: activate even in non-`"steam"` binaries (used by
  synthetic unit/integration test harnesses).

## Build, test and use

```sh
# Build the shared library (host or guest):
gcc -std=gnu11 -shared -fPIC -O1 -Wall -Wextra -Werror \
    -o /usr/local/lib/hobbyos/steamclient_login_patch.so \
    tools/steam/steamclient_login_patch.c -lpthread

# Run the host unit + live dlopen/LD_PRELOAD test:
bash tools/steam/test_steamclient_login_patch.sh

# Launch Steam (hobbyos-launch-steam automatically preloads the .so if installed):
/usr/local/bin/hobbyos-launch-steam
```

Expect `STEAM_PATCH patched 0x2f->0x20` in `/tmp/steamclient_patch.log` once
`steamclient.so` loads.

## Integration with the HobbyOS Steam compatibility tool

`/usr/local/bin/hobbyos-launch-steam` automatically preloads
`/usr/local/lib/hobbyos/steamclient_login_patch.so` (or
`~/.local/lib/hobbyos/steamclient_login_patch.so`) when present, and
`tools/steam/compat-tool/` (`hobbyos-wine`) provides a generic Steam
compatibility tool that launches Windows x64 games via HobbyOS Wine 11,
vkd3d-proton, DXVK and the Proton `lsteamclient` builtin bridge.

This is a client stability workaround, not a game DRM bypass.
