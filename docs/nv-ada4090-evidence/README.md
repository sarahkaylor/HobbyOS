# Evidence: AD102 ADA driver on the RTX 4090 (`10de:2684`)

Three VM 300 boots on r1, 2026-11-29, all through the lane harness
(`sec2-lane-remote.sh`: flock on `/root/hobbyos-nv/.vm300.lock`, private image
name, sha256 verified on upload *and* in place, private serial inode, capture
refused unless the record's bytes/inode/image all belong to that run).

| log | run id | image sha256 (on-disk `disk.img`) | log sha256 (= `cap_sha`) | log inode | lock_wait | contaminated | outcome |
|---|---|---|---|---|---|---|---|
| `boot1-20261129T085016Z.log` | `ada4090-20261129T085016Z-1` | `1650fe09233d325c91c9000e16f6ec5b44a8f40d007f60cdf4c7e2886f6358c8` | `38db9a451e032d81de4ebaa79d7da2c11ef25ede41330b58b6e3c9a77ef37fce` | `64513:5769472` | 0 s | 0 | driver accepted `0x2684`, **GSP-RM READY**; board row `MISMATCH` (24564 vs 24576 in the table) → table fixed |
| `boot2-20261129T090029Z.log` | `ada4090-20261129T090029Z-2` | `82fd93591f03473a3c2809a482765f58ba497828beb02269893c36f798595ae9` | `fb749b5ed22abc5e1f2247d83295bdc64afe7e80e4f497df8d96722991b330bc` | `64513:5769483` | 0 s | 0 | **acceptance boot**: `dev=0x2684 (GeForce RTX 4090)`, board row `OK`, all stage rows through `[NV M4] GR … PASS` |
| `control-20261129T091500Z.log` | `ada4090ctl-20261129T091500Z-3` | `0bc958d7c975d48afa78115ed2e914990e636999b04a553ca6a66bbd07f04e8b` | `5a0d3ffe44eda026167a9c20054c8774d79b8081d37f9fa0ddb1de7cc4c17e6d` | `64513:5769487` | 0 s | 0 | control: same image recipe built from the **unmodified** `origin/main` tree — prints `[NV] PCI GPU candidate … dev=0x0x…2684`, **rejects it**, no `[NV] AD102 mapped`, no GSP-RM |

Reading the control: at `origin/main` the probe gate is
`if (dev == NV_DEV_AD102_RTX6000_ADA)` only, so the 4090 and its audio function
(`…22BA`) are seen and dropped. The unmodified image still wedges in the
MODE=test userland wave (`[BLKTOK] wait>2s … held_ms=7298`,
`[WATCHDOG] console silent for more than 20s`), which is why the wave wedge in
`boot2` is not attributed to the 4090 enablement.

Boot environment: VM 300 (`hostpci0: 0000:01:00`, pcie=1, 8 cores, 16 GiB,
q35 + OVMF), image = `disk.img` built with
`make ARCH=intel MODE=test LO_ON_DISK= TOOLS_SKIP=1 -j16 disk.img`, plus a
temporary `qm set 300 --args` that appends an ext2 data disk as NVMe **nsid=2**
so the kernel mounts `/EXT` and `nv_gsp_init()` can read
`/EXT/fw/nvidia/ad102/gsp/{booter_load,booter_unload,bootloader,gsp}-570.144.bin`
(taken from r1's `/lib/firmware/nvidia/ad102/gsp/`). The original `args:` line is
restored on every exit of the boot script, and the VM is left `stopped`.

Each log's sha256 above equals the `cap_sha` field of that run's `SEC2-RECORD`
line, i.e. these are the captured bytes the harness certified, not re-copied
files.

The only source change after `boot2` was comment text in the board table
(`src/kernel/nv/nv_pci.c`) plus these docs — no code, no constant. A rebuild
from this commit compiles the same statements that produced the rows quoted in
`docs/nv-ada4090-enablement.md`.
