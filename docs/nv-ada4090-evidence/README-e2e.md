# Evidence set for `docs/nv-ada4090-e2e.md` (card t_57782d60, 2026-11-29)

Every file here is a copy of a file produced by the card's own run on r1 VM 300
(`0000:01:00`, RTX 4090 `10de:2684`). The `-raw.log` copies are byte-identical to
r1's `serial.<runid>.log`; the `.log` copies are the same bytes with `\r`
translated to `\n` for reading. The sha256 in each run's `RECORD` line is over
the raw file.

| file | runid | what it is | sha256 (of the file as stored) |
|---|---|---|---|
| `20261129T184225Z-r1-r5-moded-test-raw.log` | `ada-base-20261129T184225Z` | merged `nv/ada-base` image, MODE=test: R1–R5 | `92489874…c405e7033` |
| `20261129T184225Z-r1-r5-moded-test.log` | same | same, LF | `a008e7c0…e4e7aeffc9` |
| `20261129T201409Z-r6-nvk-vkcube-raw.log` | `r6-nvk-20261129T201409Z` | desktop image, `renderer=NVK`: vkenum + vkcubex windowed/fullscreen | `8663ef37…2903ed1168` |
| `20261129T201409Z-r6-nvk-vkcube.log` | same | same, LF | `8f488828…cb37e8b1` |
| `20261129T203548Z-rimworld-serial.log` | `rw-20261129T203548Z` | RimWorld on `/EXT`, serial (raw bytes: CRLF) | `b54c47a8…e15528d3` |
| `20261129T203548Z-rimworld-Player.log` | same | Unity `Player.log`, extracted from the ext2 `/EXT` image with `debugfs -R "cat /Player.log"` | `57f97e3c…7cb6937e` |
| `r6-vkcube-windowed.png` | `r6art-20261129T202135Z` | QMP screendump of the X session during `VKCUBEX_WIN` (640×480 client area, cube) | `ec7b8810…7113cab3` |
| `r6-vkcube-window-crop.png` | same | the 640×480 client area cropped from the same shot | `c5afc181…6b090de0` |
| `r6-vkcube-fullscreen.png` | same | QMP screendump during `VKCUBEX_FS` (1920×1080 scanout, cube at an angle) | `53547d3d…dc82a85` |

Provenance of the images is stated in the card's run records: the image sha256
of the R1–R5 boot is `8132bc9a8ea5bb928830d7b5e29f74dd6727f99253aa8ee2064050f9f7e701ba`,
that of both R6 boots is `7d3bdc78381c98993fa2e1e83e4c86613f65fb81c3a0e544caebaed4fb31e35c`,
and that of the RimWorld boot is `b0d7b6da79e0b57b1314f5ebe6f9e144042e369135440a58e4b4687430af9ad4`.

The `boot*.log` / `control*.log` files beside these belong to the earlier
enablement card (t_c8690949) and are unchanged.
