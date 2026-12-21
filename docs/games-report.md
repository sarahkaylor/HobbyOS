# HobbyOS Steam Games Program — report (in progress)

Generated from `tools/games/gate_all.sh` at 2026-12-21 04:06 UTC

**Status: 5 / 24 full PASS, 1 BLOCKED (external); 15 PARTIAL; 3 INCOMPLETE (out-of-scope PE32).

## Evidence
- 294100 RimWorld: `evidence/games/294100/20261220T0252Z`
- 1169040 Necesse: `evidence/games/1169040/20261219T231017Z`
- 246620 Plague Inc: Evolved: `evidence/games/246620/20261220T0708Z`
- 945360 Among Us (first Windows title via default Wine 11.0 + DXVK + lavapipe): `evidence/games/945360/20261220T0800Z`

## Platform changes proven
- Wine 11.0 is now a default required HobbyOS component (commit 4d3b56c9): `/CP/WINE` + `/usr/local/bin` wrappers in every x86_64 rootfs and USB image, `hobbyos-wine` apt package seeded; ARM64 skips the x86_64 payload.
- Kernel preadv/pwritev; Linux-ABI SIGSEGV-handler fault-dump suppression; RimWorld audio shim + dlopen redirector; session-services Zink export and portal-gtk wrapper.
- Plague: Zink/NVK + webhelper-disable BAR1 workaround; appmanifest pins avoid logged-out Steam crashes.
- Among Us: Wine fresh prefix + DXVK x64 native d3d11/dxgi/d3d10core overrides + lavapipe Vulkan; first full PASS for a Windows PE game; Local host currently stalls in InnerNetClient.GetConnectionData while menus/settings work.
- PA Titans: 3D + CEF JS render with Steam, but CEF menu UI is not composited (blocker).
- Cyberpunk 2077 PASS: `/CP/WINE` + lavapipe + vkd3d-proton; startup dialogs driven with xdotool; EULA accepted with Sarah's permission, telemetry+marketing declined, account skipped; play PASS and save/reboot PASS incl. offline `e2fsck -fy` cleanup and read-only host e2fsck.

# HobbyOS Steam games — acceptance matrix

Generated: 2026-12-21T04:06:42Z  
NAS: `/mnt/fast/games`  
Inventory: `evidence/games/inventory.json` (24 games + 6 tools)  
Verdicts: **5 PASS**, **1 BLOCKED (external)**, 15 PARTIAL, 3 INCOMPLETE, 0 INVALID — of 24  
Program gate: **NOT PASSED**

## NAS / inventory errors
- manifest sha256 mismatch appid 1366540: 7c75862048b0207e != d2828386f0241c79

| AppID | Game | Track | Install | Launch | Visible | Interactive | Save | Audio | Perf | Verdict | Evidence | Notes |
|---:|---|---|---|---|---|---|---|---|---|---|---|---|
| 9350 | Supreme Commander | windows | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | MISSING | MISSING | INCOMPLETE | `-` | no evidence directory/verdict.json |
| 9420 | Supreme Commander: Forged Alliance | windows | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | MISSING | MISSING | INCOMPLETE | `-` | no evidence directory/verdict.json |
| 203160 | Tomb Raider | native | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | MISSING | PARTIAL | `evidence/games/203160/20261220T2130Z` | launch: launch failed: no non-black changed frame with game process within 120.0s; game process not alive |
| 246620 | Plague Inc: Evolved | native | PASS | PASS | PASS | PASS | PASS | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | PASS (3.96s) | PASS | `evidence/games/246620/20261220T0708Z` |  |
| 275850 | No Man's Sky | windows | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | MISSING | PARTIAL | `evidence/games/275850/20261220T2120Z` | launch: launch failed: no non-black changed frame with game process within 150.0s; game process not alive |
| 294100 | RimWorld | native | PASS | PASS | PASS | PASS | PASS | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | PASS (26.8s) | PASS | `evidence/games/294100/20261220T0252Z` |  |
| 382900 | FINAL FANTASY VI | windows | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | MISSING | MISSING | INCOMPLETE | `-` | no evidence directory/verdict.json |
| 386070 | Planetary Annihilation: TITANS | native | PASS | PASS | PASS* | NOT_RUN | NOT_RUN | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | PASS (11.9s) | PARTIAL | `evidence/games/386070/20261220T2155Z` | *play gate PASS is a false positive: live screenshot is the fatal "Could not contact Steam client" error dialog (error code sage); not playable |
| 403190 | Planetbase | windows | PASS | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | MISSING | MISSING | PARTIAL | `evidence/games/403190/20261220T2210Z` |  |
| 526870 | Satisfactory | windows | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | MISSING | PARTIAL | `evidence/games/526870/20261221T0306Z` | launch: launch failed: no non-black changed frame with game process within 240.0s; game process not alive |
| 945360 | Among Us | windows | PASS | PASS | PASS | PASS | PASS | PULSE_STREAM_PRESENT (sink-inputs: 13	0	10	protocol-native.c	s16le 2ch 48000Hz) | PASS (7.32s) | PASS | `evidence/games/945360/20261220T0800Z` |  |
| 1062090 | Timberborn | windows | PASS | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | MISSING | MISSING | PARTIAL | `evidence/games/1062090/20261220T1915Z` |  |
| 1091500 | Cyberpunk 2077 | windows | PASS | PASS | PASS | PASS | PASS | PULSE_STREAM_PRESENT (sink-inputs: 7	0	9	protocol-native.c	float32le 2ch 48000Hz) | PASS (14.53s) | PASS | `evidence/games/1091500/20261221T0026Z` |  |
| 1151640 | Horizon Zero Dawn™ Complete Edition | windows | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | MISSING | PARTIAL | `evidence/games/1151640/20261221T0425Z` | launch: launch failed: no non-black changed frame with game process within 180.0s; game process not alive |
| 1169040 | Necesse | native | PASS | PASS | PASS | PASS | PASS | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | PASS (71.9s) | PASS | `evidence/games/1169040/20261219T231017Z` |  |
| 1244090 | Sea of Stars: Sunset Edition | windows | PASS | PASS | PASS | NOT_RUN | NOT_RUN | PULSE_STREAM_PRESENT (sink-inputs: 42	0	37	protocol-native.c	s16le 2ch 48000Hz) | PASS (28.5s) | PARTIAL | `evidence/games/1244090/20261220T2000Z` |  |
| 1366540 | Dyson Sphere Program | windows | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | PULSE_STREAM_PRESENT (sink-inputs: 78	0	55	protocol-native.c	s16le 2ch 48000Hz) | MISSING | PARTIAL | `evidence/games/1366540/20261220T1940Z` | launch: launch failed: no non-black changed frame with game process within 90.0s; game process not alive |
| 1689620 | BLEACH Rebirth of Souls | windows | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | PULSE_STREAM_PRESENT (sink-inputs: 95	0	52	protocol-native.c	s16le 2ch 48000Hz) | MISSING | BLOCKED (external) | `evidence/games/1689620/20261220T2225Z` | EasyAntiCheat CDN rejects the Linux module request with HTTP 403 (Curl code 403); bootstrapper falls back to launching with null client, result code 506, and no |
| 1716740 | Starfield | windows | PASS | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | MISSING | MISSING | PARTIAL | `evidence/games/1716740/20261221T1757Z` |  |
| 1767750 | Wild Life Demo | windows | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | MISSING | PARTIAL | `evidence/games/1767750/20261220T2040Z` | launch: launch failed: no non-black changed frame with game process within 120.0s; game process not alive |
| 1903340 | Clair Obscur: Expedition 33 | windows | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | MISSING | PARTIAL | `evidence/games/1903340/20261221T0354Z` | launch: launch failed: no non-black changed frame with game process within 240.0s; game process not alive |
| 1983260 | Dungeons of Hinterberg | windows | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | PULSE_STREAM_PRESENT (sink-inputs: 147	0	55	protocol-native.c	s16le 2ch 48000Hz) | MISSING | PARTIAL | `evidence/games/1983260/20261220T2025Z` | launch: launch failed: no non-black changed frame with game process within 120.0s; game process not alive |
| 2457220 | Avowed | windows | PASS | FAIL | FAIL | NOT_RUN | NOT_RUN | SILENT (PulseAudio running with null sink only; QEMU audiodev none) | MISSING | PARTIAL | `evidence/games/2457220/20261221T0440Z` | launch: launch failed: no non-black changed frame with game process within 180.0s; game process not alive |
| 2623190 | The Elder Scrolls IV: Oblivion Remastered | windows | PASS | NOT_RUN | NOT_RUN | NOT_RUN | NOT_RUN | MISSING | MISSING | PARTIAL | `evidence/games/2623190/20261221T1804Z` |  |

Exact evidence paths are listed in the evidence column and in `evidence/games/acceptance.json`.

## Notes
- 1903340 Clair Obscur: Expedition 33 PARTIAL: `evidence/games/1903340/20261221T0354Z` (install PASS 16 checks, 44 GiB tree staged offline; launch FAIL after ~230 s PSO compile/Sentry crash before frame; LVP exits immediately).
- 1091500 Cyberpunk 2077 PASS: `evidence/games/1091500/20261221T0026Z` (install+launch+play+save PASS; EULA accepted with Sarah's permission, telemetry+marketing declined, account skipped).
- 1151640 Horizon Zero Dawn PARTIAL: `evidence/games/1151640/20261221T0425Z` (install PASS 16 checks; launch FAIL before frame).