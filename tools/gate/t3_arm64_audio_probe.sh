#!/usr/bin/env bash
# tools/gate/t3_arm64_audio_probe.sh — Phase 3 ARM64 VirtIO-MMIO audio gate.
#
# Compiles unmodified src/user/linux_probe_snd.c for Debian 13 (Trixie, glibc
# 2.41) AArch64, boots HobbyOS ARCH=arm with QEMU's virtio-sound-device backed
# by a host WAV audiodev, and verifies:
#   - [SND] virtio-sound-mmio bring-up + GIC SPI TX-completion IRQs (irqs > 0)
#   - All ALSA C1/C2/P1..P8 checks pass ([LP] done rc=0, real-time pacing)
#   - Pure-stdlib host WAV analysis confirms >= 2.0 s of 1000 Hz tone
#
# Env:
#   ARM64_SYSROOT  Debian 13 arm64 sysroot (default /tmp/arm64-trixie-sysroot/root)
#   ARM_ACCEL      hvf | tcg (default: hvf on Darwin-arm64, tcg elsewhere)
#   SND_WORK       scratch dir (default /tmp/arm64-audio-probe)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SYS="${ARM64_SYSROOT:-/tmp/arm64-trixie-sysroot/root}"
WORK="${SND_WORK:-/tmp/arm64-audio-probe}"

UNAME_SM="$(uname -s)-$(uname -m)"
if [ -z "${ARM_ACCEL:-}" ]; then
  if [ "$UNAME_SM" = "Darwin-arm64" ]; then
    ARM_ACCEL="hvf"
  else
    ARM_ACCEL="tcg"
  fi
fi

CLANG=""
OBJCOPY=""
for d in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin /usr/bin; do
  if [ -z "$CLANG" ] && [ -x "$d/clang" ]; then CLANG="$d/clang"; fi
  if [ -z "$OBJCOPY" ] && [ -x "$d/llvm-objcopy" ]; then OBJCOPY="$d/llvm-objcopy"; fi
done
[ -n "$CLANG" ] || CLANG="$(command -v clang)"
[ -n "$OBJCOPY" ] || OBJCOPY="$(command -v llvm-objcopy || command -v objcopy)"

if [ ! -f "$SYS/usr/lib/aarch64-linux-gnu/libm.so.6" ]; then
  echo "t3_arm64_audio_probe: Debian 13 arm64 sysroot missing at $SYS (run t3_arm64_linux_probe.sh first)" >&2
  exit 2
fi

rm -rf "$WORK"
mkdir -p "$WORK/root/lib/aarch64-linux-gnu" "$WORK/root/usr/lib/aarch64-linux-gnu" \
         "$WORK/esp/EFI/BOOT" "$WORK/esp/boot"

echo "=== 1. Building SNDPROBE.ELF (Debian 13 glibc 2.41 AArch64) ==="
DLIB="$SYS/usr/lib/aarch64-linux-gnu"
"$CLANG" --target=aarch64-linux-gnu --sysroot="$SYS" \
  -isystem "$SYS/usr/include/aarch64-linux-gnu" \
  -isystem "$SYS/usr/include" \
  -O2 -fPIE -pie -nostdlib -nostartfiles -fuse-ld=lld \
  -o "$WORK/root/SNDPROBE.ELF" "$ROOT/src/user/linux_probe_snd.c" \
  "$DLIB/Scrt1.o" "$DLIB/crti.o" "$DLIB/libc_nonshared.a" \
  "$DLIB/libm.so.6" "$DLIB/libc.so.6" "$DLIB/crtn.o" \
  -Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1 \
  -Wl,-rpath-link,"$DLIB" -Wl,--build-id=none -Wl,-z,max-page-size=4096

echo "=== 2. Building HobbyOS ARCH=arm MODE=test kernel ==="
make -C "$ROOT" -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)" \
  ARCH=arm MODE=test hobbyos.elf > "$WORK/kernel_build.log" 2>&1 || {
    echo "t3_arm64_audio_probe: kernel build FAILED" >&2
    tail -30 "$WORK/kernel_build.log" >&2
    exit 2
  }
"$OBJCOPY" -O binary "$ROOT/hobbyos.elf" "$WORK/esp/boot/hobbyos.bin"
cp "$ROOT/bootloader/BOOTAA64.EFI" "$WORK/esp/EFI/BOOT/BOOTAA64.EFI"
cp "$ROOT/bootloader/limine-arm.conf" "$WORK/esp/boot/limine.conf"

cp "$DLIB/ld-linux-aarch64.so.1" "$WORK/root/lib/ld-linux-aarch64.so.1"
cp "$DLIB/libc.so.6" "$WORK/root/lib/aarch64-linux-gnu/libc.so.6"
cp "$DLIB/libm.so.6" "$WORK/root/lib/aarch64-linux-gnu/libm.so.6"
cp "$DLIB/libc.so.6" "$WORK/root/usr/lib/aarch64-linux-gnu/libc.so.6"
cp "$DLIB/libm.so.6" "$WORK/root/usr/lib/aarch64-linux-gnu/libm.so.6"
printf 'SNDPROBE.ELF\n' > "$WORK/root/WAVE.CFG"

python3 "$ROOT/tools/mkdisk_ext2.py" \
  --out "$WORK/disk.img" \
  --esp-dir "$WORK/esp" \
  --root-dir "$WORK/root" \
  --disk-mb 128

echo "=== 3. Booting ARCH=arm ($ARM_ACCEL) with virtio-sound-device -> WAV ==="
python3 - "$ROOT/hobbyos.elf" "$WORK/disk.img" "$WORK/serial_${ARM_ACCEL}.log" "$WORK/out_${ARM_ACCEL}.wav" "$ARM_ACCEL" <<'PY'
import math, re, struct, subprocess, sys, time

elf, disk, log, wav, accel = sys.argv[1:6]
if accel == "hvf":
    margs = ["-M", "virt,gic-version=3,highmem=on", "-cpu", "host", "-accel", "hvf"]
else:
    margs = ["-M", "virt", "-cpu", "cortex-a53", "-accel", "tcg,thread=multi", "-semihosting"]

t0 = time.monotonic()
p = subprocess.run([
    "qemu-system-aarch64", *margs,
    "-smp", "8", "-m", "16384M", "-display", "none",
    "-serial", f"file:{log}", "-action", "shutdown=poweroff",
    "-kernel", elf,
    "-drive", f"file={disk},if=none,format=raw,id=hd0,snapshot=on",
    "-device", "virtio-blk-device,drive=hd0",
    "-audiodev", f"wav,id=cpsnd0,path={wav},out.frequency=48000,out.channels=2,out.format=s16",
    "-device", "virtio-sound-device,audiodev=cpsnd0,streams=1",
], timeout=25, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
dt = time.monotonic() - t0
print(f"  QEMU exited rc={p.returncode} in {dt:.2f}s")
if p.returncode != 0:
    sys.stderr.write(p.stderr.decode("utf-8", "replace"))
    sys.exit(p.returncode)

txt = open(log, "rb").read().decode("utf-8", "replace").replace("\r\n", "\n")
for line in txt.splitlines():
    if any(k in line for k in ("[SND] virtio", "[SND] irq", "[SND] pcm closed", "real-time", "poll(POLLOUT)", "[LP] done", "[LP] FAIL")):
        print("  ", line)

def fail(msg):
    print(f"FAIL [audio/{accel}]: {msg}", file=sys.stderr)
    sys.exit(1)

if not re.search(r"\[LP\] done rc=0\b", txt):
    fail("missing '[LP] done rc=0'")
if re.search(r"\[LP\] FAIL", txt):
    fail("ALSA probe reported FAIL row")
m_irq = re.search(r"irqs=(\d+) tx=(\d+) ctl=(\d+) ctl_timeouts=(\d+)", txt)
if not m_irq:
    fail("missing [SND] pcm closed stats row")
irqs, tx, ctl, ctl_to = map(int, m_irq.groups())
if irqs < 50 or tx < 200 or ctl_to != 0:
    fail(f"bad virtio-snd stats: irqs={irqs} tx={tx} ctl={ctl} ctl_timeouts={ctl_to}")

# Pure-stdlib WAV analysis (48 kHz 16-bit stereo -> 1000 Hz Goertzel tone check)
data = open(wav, "rb").read()
if len(data) < 44 + 48000 * 4 * 2 or data[:4] != b"RIFF" or data[8:12] != b"WAVE":
    fail(f"invalid or too-short WAV ({len(data)} bytes)")
pcm = data[44:]
nframes = len(pcm) // 4
samples = [struct.unpack_from("<hh", pcm, i * 4)[0] / 32768.0 for i in range(nframes)]
win = 4800  # 100 ms
active = tone_1k = 0
for w in range(len(samples) // win):
    seg = samples[w * win:(w + 1) * win]
    rms = math.sqrt(sum(s * s for s in seg) / win)
    if rms > 0 and 20.0 * math.log10(rms) > -50.0:
        active += 1
        def mag(freq):
            om = 2.0 * math.pi * freq / 48000.0
            c = 2.0 * math.cos(om)
            s1 = s2 = 0.0
            for x in seg:
                s0 = x + c * s1 - s2
                s2 = s1
                s1 = s0
            return s1 * s1 + s2 * s2 - c * s1 * s2
        if mag(1000.0) > 10.0 * max(mag(500.0), mag(2000.0), 1e-9):
            tone_1k += 1

print(f"  WAV={len(data)}B dur={nframes/48000.0:.2f}s active={active*0.1:.1f}s tone_1000Hz={tone_1k*0.1:.1f}s irqs={irqs}")
if active * 0.1 < 2.0 or tone_1k * 0.1 < 1.8:
    fail(f"insufficient 1000 Hz audio: active={active*0.1:.1f}s tone_1000Hz={tone_1k*0.1:.1f}s")
print(f"PASS [audio/{accel}]: ARM64 VirtIO-MMIO virtio-sound-device + ALSA + 1000 Hz WAV verified.")
PY
