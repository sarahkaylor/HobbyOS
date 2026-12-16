#!/usr/bin/env python3
"""Automated two-disk QEMU end-to-end test for the HobbyOS USB Installer.

Phase 1: Create a blank 512 MiB target.img, boot QEMU from hobbyos-usb.img
         (disk 0) with target.img attached as disk 1, run the unattended serial
         installer against the auto-detected non-boot target disk, and wait for
         clean completion & poweroff (strictly < 30s per boot step per GEMINI.md).
Phase 2: Verify target.img on the host (Protective MBR, Primary/Backup GPT
         CRCs, FAT16 ESP via fsck.fat/mtools, installed clean limine.conf,
         Partition 2 ext4 via e2fsck -fn, and /etc/hostname +
         /etc/hobbyos-install.conf via debugfs).
Phase 3: Detach hobbyos-usb.img completely and boot QEMU directly from
         target.img alone (< 30s), verifying installed HobbyOS boots cleanly,
         passes boot-time ext4_fsck, and mounts /.
"""

from __future__ import annotations

import argparse
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

SECTOR_SIZE = 512
GUID_ESP = bytes([
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B,
])
GUID_LINUX_FS = bytes([
    0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
    0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4,
])


def find_tool(names: list[str]) -> str | None:
    extra = [
        "/opt/homebrew/opt/e2fsprogs/sbin",
        "/opt/homebrew/opt/e2fsprogs/bin",
        "/usr/local/opt/e2fsprogs/sbin",
        "/opt/homebrew/bin",
        "/opt/homebrew/sbin",
        "/usr/local/bin",
        "/usr/sbin",
        "/sbin",
        "/usr/bin",
        "/bin",
    ]
    search_path = os.pathsep.join(extra + [os.environ.get("PATH", "")])
    for n in names:
        hit = shutil.which(n, path=search_path)
        if hit:
            return hit
    return None


def find_edk2(arch: str) -> str | None:
    if arch == "arm":
        cands = [
            os.environ.get("EDK2_AARCH64", ""),
            "/opt/homebrew/share/qemu/edk2-aarch64-code.fd",
            "/usr/local/share/qemu/edk2-aarch64-code.fd",
            "/usr/share/AAVMF/AAVMF_CODE.fd",
            "/usr/share/qemu-efi-aarch64/QEMU_EFI.fd",
            "/usr/share/edk2/aarch64/QEMU_EFI.fd",
        ]
    else:
        cands = [
            os.environ.get("EDK2_X86_64", ""),
            "/opt/homebrew/share/qemu/edk2-x86_64-code.fd",
            "/usr/local/share/qemu/edk2-x86_64-code.fd",
            "/usr/share/OVMF/OVMF_CODE_4M.fd",
            "/usr/share/OVMF/OVMF_CODE.fd",
            os.path.expanduser("~/.local/share/OVMF/OVMF_CODE_4M.fd"),
        ]
    for p in cands:
        if p and os.path.isfile(p):
            return p
    return None


def parse_gpt(img_path: str) -> dict:
    """Validate Protective MBR, Primary/Backup GPT headers & entries, return parsed info."""
    file_sz = os.path.getsize(img_path)
    total_sectors = file_sz // SECTOR_SIZE
    with open(img_path, "rb") as f:
        mbr = f.read(SECTOR_SIZE)
        if len(mbr) < 512 or mbr[510] != 0x55 or mbr[511] != 0xAA:
            raise RuntimeError(f"{img_path}: invalid MBR boot signature 0x55AA")
        if mbr[446 + 4] != 0xEE:
            raise RuntimeError(f"{img_path}: missing protective MBR 0xEE entry (got 0x{mbr[450]:02x})")

        def check_hdr(lba: int) -> tuple[int, int, int, int, int, int]:
            f.seek(lba * SECTOR_SIZE)
            hdr = bytearray(f.read(SECTOR_SIZE))
            if hdr[:8] != b"EFI PART":
                raise RuntimeError(f"{img_path}: missing EFI PART signature at LBA {lba}")
            hdr_sz = struct.unpack_from("<I", hdr, 12)[0]
            if hdr_sz < 92 or hdr_sz > 512:
                raise RuntimeError(f"{img_path}: invalid GPT header size {hdr_sz} at LBA {lba}")
            want_crc = struct.unpack_from("<I", hdr, 16)[0]
            hdr[16:20] = b"\x00\x00\x00\x00"
            got_crc = zlib.crc32(hdr[:hdr_sz]) & 0xFFFFFFFF
            if got_crc != want_crc:
                raise RuntimeError(
                    f"{img_path}: GPT header CRC mismatch at LBA {lba} "
                    f"(got 0x{got_crc:08x}, want 0x{want_crc:08x})"
                )
            my_lba, alt_lba, first_u, last_u = struct.unpack_from("<QQQQ", hdr, 24)
            part_lba, num_ent, ent_sz, arr_crc = struct.unpack_from("<QIII", hdr, 72)
            if my_lba != lba:
                raise RuntimeError(f"{img_path}: GPT my_lba={my_lba} != {lba}")
            return alt_lba, part_lba, num_ent, ent_sz, arr_crc, last_u

        alt_lba, part_lba, num_ent, ent_sz, arr_crc, last_u = check_hdr(1)
        bak_alt, bak_part, bak_num, bak_ent_sz, bak_arr_crc, _ = check_hdr(alt_lba)
        if bak_alt != 1 or bak_arr_crc != arr_crc:
            raise RuntimeError(f"{img_path}: backup GPT header disagrees with primary")
        if alt_lba != total_sectors - 1:
            raise RuntimeError(f"{img_path}: backup GPT at LBA {alt_lba}, expected {total_sectors - 1}")

        f.seek(part_lba * SECTOR_SIZE)
        entries_raw = f.read(num_ent * ent_sz)
        got_arr_crc = zlib.crc32(entries_raw) & 0xFFFFFFFF
        if got_arr_crc != arr_crc:
            raise RuntimeError(
                f"{img_path}: GPT partition array CRC mismatch "
                f"(got 0x{got_arr_crc:08x}, want 0x{arr_crc:08x})"
            )

    parts = []
    for i in range(num_ent):
        e = entries_raw[i * ent_sz : (i + 1) * ent_sz]
        tguid = e[:16]
        if tguid == b"\x00" * 16:
            continue
        first_lba, last_lba, attrs = struct.unpack_from("<QQQ", e, 32)
        name = e[56:128].decode("utf-16-le", errors="ignore").rstrip("\x00")
        parts.append({
            "index": i + 1,
            "type_guid": tguid,
            "first_lba": first_lba,
            "last_lba": last_lba,
            "sectors": last_lba - first_lba + 1,
            "name": name,
        })

    return {"total_sectors": total_sectors, "last_usable": last_u, "parts": parts}


def prepare_auto_installer_usb(src_usb: str, dst_usb: str, arch: str, limine_cmdline: str, install_mode_text: str) -> None:
    """Clone src_usb and inject /boot/INSTALL.MODE + fast timeout into Partition 1 ESP."""
    shutil.copy2(src_usb, dst_usb)
    gpt = parse_gpt(dst_usb)
    esp = next((p for p in gpt["parts"] if p["type_guid"] == GUID_ESP), None)
    if esp is None:
        raise RuntimeError(f"{src_usb}: no ESP partition found")

    mcopy = find_tool(["mcopy"])
    mtype = find_tool(["mtype"])
    if not mcopy:
        raise RuntimeError("mcopy is required to inject /boot/INSTALL.MODE for E2E test")

    esp_off = esp["first_lba"] * SECTOR_SIZE
    esp_len = esp["sectors"] * SECTOR_SIZE

    with tempfile.TemporaryDirectory(prefix="usb_e2e_esp_") as td:
        esp_img = os.path.join(td, "esp.img")
        with open(dst_usb, "rb") as sf:
            sf.seek(esp_off)
            with open(esp_img, "wb") as ef:
                rem = esp_len
                while rem > 0:
                    chunk = sf.read(min(rem, 4 * 1024 * 1024))
                    if not chunk:
                        break
                    ef.write(chunk)
                    rem -= len(chunk)

        env = os.environ.copy()
        env["MTOOLS_SKIP_CHECK"] = "1"

        mode_file = os.path.join(td, "INSTALL.MODE")
        with open(mode_file, "w", encoding="utf-8") as mf:
            mf.write(install_mode_text.strip() + "\n")
        subprocess.run([mcopy, "-o", "-i", esp_img, mode_file, "::/boot/INSTALL.MODE"], check=True, env=env)
        subprocess.run([mcopy, "-o", "-i", esp_img, mode_file, "::/INSTALL.MODE"], check=True, env=env)

        # Rewrite limine.conf with timeout: 0 and entry 1 matching auto-installer cmdline
        if arch == "arm":
            lcfg = (
                "timeout: 0\n"
                "default_entry: 1\n\n"
                "/Install HobbyOS (Auto E2E)\n"
                "protocol: linux\n"
                "path: boot():/boot/hobbyos.bin\n"
                f"cmdline: {limine_cmdline}\n"
            )
        else:
            lcfg = (
                "timeout: 0\n"
                "default_entry: 1\n\n"
                "/Install HobbyOS (Auto E2E)\n"
                "protocol: multiboot1\n"
                "path: boot():/boot/hobbyos.elf\n"
                f"cmdline: {limine_cmdline}\n"
            )
        lcfg_file = os.path.join(td, "limine.conf")
        with open(lcfg_file, "w", encoding="utf-8") as lf:
            lf.write(lcfg)
        subprocess.run([mcopy, "-o", "-i", esp_img, lcfg_file, "::/boot/limine.conf"], check=True, env=env)

        if mtype:
            subprocess.run([mtype, "-i", esp_img, "::/boot/INSTALL.MODE"], check=True, env=env, stdout=subprocess.DEVNULL)

        with open(dst_usb, "r+b") as df:
            df.seek(esp_off)
            with open(esp_img, "rb") as ef:
                while True:
                    chunk = ef.read(4 * 1024 * 1024)
                    if not chunk:
                        break
                    df.write(chunk)


def build_qemu_cmd(
    arch: str,
    edk2: str,
    disks: list[tuple[str, str]],  # [(bus, path), ...]
    smp: int,
    mem_mb: int,
    accel: str,
) -> list[str]:
    if arch == "arm":
        qemu = find_tool(["qemu-system-aarch64"]) or "qemu-system-aarch64"
        if accel == "hvf":
            mach = ["-M", "virt,gic-version=3,highmem=on", "-cpu", "host", "-accel", "hvf"]
        else:
            mach = ["-M", "virt", "-cpu", "cortex-a53", "-accel", "tcg,thread=multi", "-semihosting"]
        cmd = [
            qemu,
            *mach,
            "-smp", str(smp),
            "-m", f"{mem_mb}M",
            "-bios", edk2,
            "-display", "none",
            "-serial", "stdio",
            "-device", "virtio-gpu-device",
            "-device", "virtio-keyboard-device",
            "-device", "virtio-tablet-device",
            "-netdev", "user,id=net0",
            "-device", "virtio-net-device,netdev=net0,mac=52:54:00:12:34:56",
            "-action", "shutdown=poweroff",
        ]
        for idx, (_, path) in enumerate(disks):
            cmd.extend([
                "-drive", f"if=none,file={path},format=raw,id=hd{idx}",
                "-device", f"virtio-blk-device,drive=hd{idx},bootindex={idx}",
            ])
        return cmd

    # x86_64 (q35)
    qemu = find_tool(["qemu-system-x86_64"]) or "qemu-system-x86_64"
    mach_extra = ["-accel", "kvm", "-cpu", "host"] if accel == "kvm" else ["-accel", "tcg", "-cpu", "qemu64"]
    cmd = [
        qemu,
        "-M", "q35,vmport=on",
        *mach_extra,
        "-smp", str(smp),
        "-m", f"{mem_mb}M",
        "-drive", f"if=pflash,format=raw,readonly=on,file={edk2}",
        "-display", "none",
        "-serial", "stdio",
        "-netdev", "user,id=net0",
        "-device", "virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56",
        "-device", "virtio-tablet-pci",
        "-action", "shutdown=poweroff",
    ]

    need_xhci = any(bus == "xhci" for bus, _ in disks)
    need_ahci = any(bus == "ahci" for bus, _ in disks)
    nvme_count = sum(1 for bus, _ in disks if bus == "nvme")

    if need_xhci:
        cmd.extend(["-device", "qemu-xhci,id=xhci"])
    if need_ahci:
        cmd.extend(["-device", "ich9-ahci,id=ahci"])
    for slot_i in range(nvme_count):
        cmd.extend(["-device", f"pcie-root-port,id=pcie.{slot_i + 1},bus=pcie.0,slot={slot_i + 1}"])

    nvme_idx = 0
    ahci_idx = 0
    xhci_idx = 0
    for idx, (bus, path) in enumerate(disks):
        drv_id = f"disk{idx}"
        cmd.extend(["-drive", f"if=none,file={path},format=raw,id={drv_id}"])
        if bus == "xhci":
            cmd.extend(["-device", f"usb-storage,bus=xhci.0,drive={drv_id},bootindex={idx}"])
            xhci_idx += 1
        elif bus == "ahci":
            cmd.extend(["-device", f"ide-hd,drive={drv_id},bus=ahci.{ahci_idx},bootindex={idx}"])
            ahci_idx += 1
        else:
            cmd.extend(["-device", f"nvme,drive={drv_id},serial=123{idx},bus=pcie.{nvme_idx + 1},bootindex={idx}"])
            nvme_idx += 1
    return cmd


def run_qemu_boot(
    cmd: list[str],
    timeout_s: float,
    stop_markers: list[str] | None = None,
) -> tuple[str, bool, float]:
    """Run headless QEMU bounded strictly by timeout_s; return (serial_log, exited_cleanly, elapsed)."""
    t0 = time.monotonic()
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        stdin=subprocess.DEVNULL,
        bufsize=0,
    )
    chunks: list[bytes] = []
    exited_cleanly = False
    try:
        assert proc.stdout is not None
        os.set_blocking(proc.stdout.fileno(), False)
        while True:
            elapsed = time.monotonic() - t0
            if elapsed >= timeout_s:
                break
            while True:
                try:
                    data = proc.stdout.read(8192)
                    if not data:
                        break
                    chunks.append(data)
                except BlockingIOError:
                    break
            if proc.poll() is not None:
                while True:
                    try:
                        more = proc.stdout.read(8192)
                        if not more:
                            break
                        chunks.append(more)
                    except BlockingIOError:
                        break
                exited_cleanly = proc.returncode == 0
                break
            if stop_markers:
                text = b"".join(chunks).decode("utf-8", errors="replace")
                if all(m in text for m in stop_markers):
                    time.sleep(0.2)
                    if proc.poll() is not None:
                        exited_cleanly = proc.returncode == 0
                    break
            time.sleep(0.05)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=1)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=1)
        if proc.stdout is not None:
            try:
                rem = proc.stdout.read()
                if rem:
                    chunks.append(rem)
            except Exception:
                pass
    log = b"".join(chunks).decode("utf-8", errors="replace")
    return log, exited_cleanly, time.monotonic() - t0


def verify_target_host(target_img: str, tmpdir: str, expected_hostname: str) -> None:
    """Phase 2: Host-side verification of GPT, ESP, ext4 e2fsck -fn, and installed /etc files."""
    gpt = parse_gpt(target_img)
    parts = gpt["parts"]
    esp = next((p for p in parts if p["type_guid"] == GUID_ESP), None)
    root = next((p for p in parts if p["type_guid"] == GUID_LINUX_FS), None)
    if esp is None:
        raise RuntimeError("Phase 2: target.img missing GPT ESP partition (Partition 1)")
    if root is None:
        raise RuntimeError("Phase 2: target.img missing GPT Linux FS partition (Partition 2)")

    print(
        f"[Phase 2] GPT valid: p1 ESP LBA {esp['first_lba']}..{esp['last_lba']}, "
        f"p2 Linux FS LBA {root['first_lba']}..{root['last_lba']}"
    )

    # Check Partition 1 FAT16 ESP
    esp_raw = os.path.join(tmpdir, "target_p1.fat")
    with open(target_img, "rb") as tf, open(esp_raw, "wb") as ef:
        tf.seek(esp["first_lba"] * SECTOR_SIZE)
        rem = esp["sectors"] * SECTOR_SIZE
        while rem > 0:
            chunk = tf.read(min(rem, 4 * 1024 * 1024))
            if not chunk:
                break
            ef.write(chunk)
            rem -= len(chunk)

    fsck_fat = find_tool(["fsck.fat", "dosfsck"])
    if fsck_fat:
        subprocess.run([fsck_fat, "-n", esp_raw], check=True)
        print("[Phase 2] Partition 1 FAT16 fsck.fat -n: PASS")

    mtype = find_tool(["mtype"])
    mdir = find_tool(["mdir"])
    if mdir and mtype:
        env = os.environ.copy()
        env["MTOOLS_SKIP_CHECK"] = "1"
        limine_txt = subprocess.check_output(
            [mtype, "-i", esp_raw, "::/boot/limine.conf"], env=env, text=True
        )
        if "hobbyos.installer=1" in limine_txt:
            raise RuntimeError("Phase 2: installed /boot/limine.conf still contains hobbyos.installer=1!")
        boot_ls = subprocess.check_output([mdir, "-i", esp_raw, "::/EFI/BOOT"], env=env, text=True)
        if "BOOT" not in boot_ls.upper():
            raise RuntimeError("Phase 2: /EFI/BOOT missing EFI loader on target ESP")
        print("[Phase 2] Target ESP /boot/limine.conf & /EFI/BOOT: PASS")

    # Check Partition 2 ext4 rootfs
    p2_raw = os.path.join(tmpdir, "target_p2.ext4")
    with open(target_img, "rb") as tf, open(p2_raw, "wb") as pf:
        tf.seek(root["first_lba"] * SECTOR_SIZE)
        rem = root["sectors"] * SECTOR_SIZE
        while rem > 0:
            chunk = tf.read(min(rem, 4 * 1024 * 1024))
            if not chunk:
                break
            pf.write(chunk)
            rem -= len(chunk)

    e2fsck = find_tool(["e2fsck", "fsck.ext4"])
    if not e2fsck:
        raise RuntimeError("Phase 2: e2fsck not found (install e2fsprogs)")
    res = subprocess.run([e2fsck, "-fn", p2_raw], capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"Phase 2: e2fsck -fn failed (rc={res.returncode}):\n{res.stdout}\n{res.stderr}"
        )
    print("[Phase 2] Partition 2 ext4 e2fsck -fn: PASS")

    debugfs = find_tool(["debugfs"])
    if debugfs:
        def cat_file(path: str) -> str:
            out = subprocess.check_output([debugfs, "-R", f"cat {path}", p2_raw], text=True, stderr=subprocess.PIPE)
            return out

        hostname_val = cat_file("/etc/hostname").strip()
        if not hostname_val or (expected_hostname and hostname_val != expected_hostname):
            raise RuntimeError(f"Phase 2: /etc/hostname mismatch: got {hostname_val!r}, expected {expected_hostname!r}")
        inst_conf = cat_file("/etc/hobbyos-install.conf")
        if "HOSTNAME=" not in inst_conf and "hostname" not in inst_conf.lower():
            raise RuntimeError(f"Phase 2: /etc/hobbyos-install.conf looks empty/invalid:\n{inst_conf}")
        if "DESKTOP=icewm" not in inst_conf:
            raise RuntimeError(f"Phase 2: expected DESKTOP=icewm in /etc/hobbyos-install.conf:\n{inst_conf}")
        root_ls = subprocess.check_output([debugfs, "-R", "ls -l /", p2_raw], text=True, stderr=subprocess.PIPE)
        for req_bin in ("XSESSION.BIN", "ICEWM.BIN", "XHOBBY.BIN"):
            if req_bin not in root_ls:
                raise RuntimeError(f"Phase 2: missing {req_bin} on installed ext4 rootfs")
        # Chrome/Steam installer scripts + their IceWM Start-menu entries must
        # survive the USB install (they are part of the USB installer rootfs).
        for app_script in (
            "/usr/local/bin/hobbyos-install-chrome",
            "/usr/local/bin/hobbyos-install-steam",
            "/usr/local/bin/hobbyos-launch-chrome",
            "/usr/local/bin/hobbyos-launch-steam",
        ):
            st = subprocess.run(
                [debugfs, "-R", f"stat {app_script}", p2_raw],
                capture_output=True,
                text=True,
            )
            if st.returncode != 0 or "Inode:" not in st.stdout:
                raise RuntimeError(f"Phase 2: missing {app_script} on installed ext4 rootfs")
        menu_txt = cat_file("/ICEWM/menu")
        for entry in (
            'prog "Google Chrome" app /usr/local/bin/hobbyos-launch-chrome',
            'prog "Install Google Chrome" app /usr/local/bin/hobbyos-install-chrome',
            'prog "Steam" app /usr/local/bin/hobbyos-launch-steam',
            'prog "Install Steam" app /usr/local/bin/hobbyos-install-steam',
        ):
            if entry not in menu_txt:
                raise RuntimeError(f"Phase 2: installed /ICEWM/menu lacks entry: {entry}")
        print(f"[Phase 2] Verified /etc/hostname={hostname_val!r}, DESKTOP=icewm, IceWM binaries + Chrome/Steam installer menu entries via debugfs: PASS")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Two-disk QEMU end-to-end test for HobbyOS USB Installer")
    ap.add_argument("--arch", choices=["arm", "intel"], default="arm", help="Target architecture (default: arm)")
    ap.add_argument("--usb-img", default="hobbyos-usb.img", help="Path to hobbyos-usb.img")
    ap.add_argument("--target-mb", type=int, default=512, help="Blank target.img size in MiB (default: 512)")
    ap.add_argument("--smp", type=int, default=4, help="QEMU SMP cores (min 4 per GEMINI.md, default: 4)")
    ap.add_argument("--mem-mb", type=int, default=0, help="QEMU RAM in MiB (0 = 16384 arm / 12288 intel)")
    ap.add_argument("--timeout", type=float, default=28.0, help="Per-boot timeout in seconds (<30s per GEMINI.md)")
    ap.add_argument("--intel-usb-bus", choices=["xhci", "nvme", "ahci"], default="xhci")
    ap.add_argument("--intel-target-bus", choices=["nvme", "ahci", "xhci"], default="nvme")
    ap.add_argument("--target", default=None, help="Explicit target device (default: omit to auto-pick non-boot disk)")
    ap.add_argument("--hostname", default="hobby-e2e", help="Expected installed /etc/hostname (default: hobby-e2e)")
    ap.add_argument("--user", default="tester", help="Unattended install username (default: tester)")
    ap.add_argument("--swap-mb", type=int, default=16, help="Unattended install swap size in MiB (default: 16)")
    ap.add_argument("--dry-run", action="store_true", help="Print planned QEMU commands & checks without booting")
    ap.add_argument("--keep-tmp", action="store_true", help="Keep temporary directory on exit for debugging")
    args = ap.parse_args(argv)

    if args.smp < 4:
        print("test_usb_installer_e2e.py: --smp must be >= 4 per GEMINI.md", file=sys.stderr)
        return 1
    if args.timeout > 30.0:
        print("test_usb_installer_e2e.py: --timeout must be <= 30s per GEMINI.md", file=sys.stderr)
        return 1

    edk2 = find_edk2(args.arch)
    if not edk2:
        print(f"test_usb_installer_e2e.py: EDK2 firmware not found for arch={args.arch}", file=sys.stderr)
        return 1

    if args.arch == "arm":
        if platform.system() == "Darwin" and platform.machine() == "arm64":
            accel = "hvf"
        else:
            accel = "tcg"
        usb_bus = "virtio"
        tgt_bus = "virtio"
        mem_mb = args.mem_mb if args.mem_mb > 0 else 16384
    else:
        accel = "kvm" if os.path.exists("/dev/kvm") and os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg"
        usb_bus = args.intel_usb_bus
        tgt_bus = args.intel_target_bus
        mem_mb = args.mem_mb if args.mem_mb > 0 else 12288

    if args.dry_run:
        p1_cmd = build_qemu_cmd(args.arch, edk2, [(usb_bus, "usb_e2e.img"), (tgt_bus, "target.img")], args.smp, mem_mb, accel)
        p3_cmd = build_qemu_cmd(args.arch, edk2, [(tgt_bus, "target.img")], args.smp, mem_mb, accel)
        print(f"[e2e --dry-run] arch={args.arch} accel={accel} timeout={args.timeout}s")
        print(f"  EDK2:    {edk2}")
        print(f"  USB img: {args.usb_img} ({'exists' if os.path.isfile(args.usb_img) else 'missing'})")
        print(f"  Phase 1: {' '.join(p1_cmd)}")
        print(f"  Phase 2: GPT CRC + fsck.fat -n + e2fsck -fn + debugfs /etc/{{hostname,hobbyos-install.conf}}")
        print(f"  Phase 3: {' '.join(p3_cmd)}")
        return 0

    if not os.path.isfile(args.usb_img):
        print(f"test_usb_installer_e2e.py: USB image not found: {args.usb_img}", file=sys.stderr)
        return 1

    tmpdir = tempfile.mkdtemp(prefix="hobbyos_usb_e2e_")
    try:
        usb_e2e = os.path.join(tmpdir, "usb_e2e.img")
        target_img = os.path.join(tmpdir, "target.img")

        # Create blank 512 MiB target.img
        with open(target_img, "wb") as tf:
            tf.truncate(args.target_mb * 1024 * 1024)

        limine_cmdline = "hobbyos.installer=1 hobbyos.console=serial hobbyos.auto_install=1"
        target_flag = f" --target {args.target}" if args.target else ""
        install_mode_text = (
            f"{limine_cmdline} --unattended{target_flag} "
            f"--hostname {args.hostname} --user {args.user} "
            f"--desktop icewm --esp-mb 64 --swap-mb {args.swap_mb}"
        )
        prepare_auto_installer_usb(args.usb_img, usb_e2e, args.arch, limine_cmdline, install_mode_text)

        # Phase 1: Boot two-disk QEMU and wait for unattended install completion + poweroff
        print(f"[Phase 1] Booting {args.arch} QEMU with USB ({usb_bus}) + blank {args.target_mb} MiB target ({tgt_bus})...")
        p1_cmd = build_qemu_cmd(args.arch, edk2, [(usb_bus, usb_e2e), (tgt_bus, target_img)], args.smp, mem_mb, accel)
        log1, clean1, dt1 = run_qemu_boot(p1_cmd, args.timeout)
        with open(os.path.join(tmpdir, "phase1_serial.log"), "w", encoding="utf-8") as lf:
            lf.write(log1)
        print(f"[Phase 1] QEMU finished in {dt1:.2f}s (clean_exit={clean1})")
        if not clean1:
            print(f"[Phase 1] FAIL: installer did not power off cleanly within {args.timeout}s\n--- Tail ---\n{log1[-2500:]}", file=sys.stderr)
            return 1

        # Phase 2: Host verification
        verify_target_host(target_img, tmpdir, args.hostname)

        # Phase 3: Boot target.img alone (USB detached)
        print("[Phase 3] Detaching USB image and booting directly from installed target.img...")
        p3_cmd = build_qemu_cmd(args.arch, edk2, [(tgt_bus, target_img)], args.smp, mem_mb, accel)
        log3, clean3, dt3 = run_qemu_boot(
            p3_cmd,
            args.timeout,
            stop_markers=["mounted at '/'", "[FSCK]"],
        )
        with open(os.path.join(tmpdir, "phase3_serial.log"), "w", encoding="utf-8") as lf:
            lf.write(log3)

        if "[FSCK] / (ext4):" not in log3 or "unfixed errors" in log3:
            print(f"[Phase 3] FAIL: boot-time ext4_fsck did not pass cleanly\n--- Tail ---\n{log3[-2500:]}", file=sys.stderr)
            return 1
        if "mounted at '/'" not in log3:
            print(f"[Phase 3] FAIL: installed root filesystem did not mount at '/'\n--- Tail ---\n{log3[-2500:]}", file=sys.stderr)
            return 1
        if "Starting HobbyOS Installer" in log3:
            print("[Phase 3] FAIL: installed target.img booted into installer mode instead of installed OS!", file=sys.stderr)
            return 1

        if "Mode: DESKTOP (icewm)" not in log3 and "XSESSION.BIN" not in log3:
            print(f"[Phase 3] FAIL: installed target.img did not launch IceWM session\n--- Tail ---\n{log3[-2500:]}", file=sys.stderr)
            return 1
        print(f"[Phase 3] Installed HobbyOS (IceWM) booted cleanly from target.img alone in {dt3:.2f}s: PASS")
        print("[E2E] ALL 3 PHASES PASSED!")
        return 0
    except Exception as exc:
        print(f"[E2E] ERROR: {exc}", file=sys.stderr)
        return 1
    finally:
        if args.keep_tmp:
            print(f"[E2E] Kept temporary files in {tmpdir}")
        else:
            shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
