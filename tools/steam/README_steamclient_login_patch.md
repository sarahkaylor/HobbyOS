# steamclient_login_patch — keep the Steam Linux client alive through login

`steamclient_login_patch.c` is an `LD_PRELOAD` shared object that patches one
byte in memory in `steamclient.so` after it is mapped, so the Steam client
survives its login flow on HobbyOS (it otherwise hits the "Run on empty" exit
during `WaitingForLibraryReady`).

Used successfully by the Clair Obscur: Expedition 33 lane
(`evidence/games/1903340/20261224T1911Z`, VERDICT PASS) and previously by the
Horizon Zero Dawn lane with the older offset.

## Offset (changes when Steam self-updates)

| Steam client | offset in `steamclient.so` | bytes at offset |
|---|---|---|
| build 1797911173 (2026-12-24) | `0x14ffe53` | `74 2f` (`je +0x2f`) at `0x14ffe52` |
| older client | `0x14ff653` | same instruction |

After every Steam update, re-derive by searching the ELF for the `74 2f`
pattern near the known offset and confirming the instruction disassembles as a
conditional jump whose taken branch leads to the early-exit path; then pass the
new byte offset with `-DSTEAMCLIENT_PATCH_OFF=0x...`.

## Build and use (inside the guest)

```sh
gcc -shared -fPIC -O1 -o /home/hobby/steamclient_login_patch.so \
    steamclient_login_patch.c -lpthread
LD_PRELOAD=/home/hobby/steamclient_login_patch.so /usr/local/bin/hobbyos-launch-steam
```

Log lines go to `/tmp/steamclient_patch.log` (`STEAMCLIENT_PATCH_LOG` overrides).
Expect one `STEAM_PATCH patched 0x2f->0x20` line per patched process; other
helper processes show `before=18` and are untouched.

## Notes for game gate wrappers

A gate `--direct` wrapper for Steam games on HobbyOS can (see the Clair Obscur
plan, rounds 12-15):

1. start Steam with the preload if no `steam` process exists, and wait until
   `~/.local/share/Steam/logs/steamui_login.txt` gains a new
   `SetLoginState: Success` line (first boot after reboot: ~2-4 min);
2. then launch the game through the Proton-style bridge
   (`wine 'C:\windows\system32\steam.exe' <game exe>` with `lsteamclient.dll`
   builtins and the Valve `SteamClientDll` registry keys in the prefix),
   because `SteamAPI_Init()` fails without a live logged-in Steam client and
   several titles then crash (Clair Obscur: `0xC0000005` at `exe+0x61ec5da`).

This is a client stability workaround, not a game DRM bypass.
