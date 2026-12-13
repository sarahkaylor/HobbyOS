#!/usr/bin/env bash
# tools/pkg/lib/boot_arm64.sh — shared QEMU boot helper for the package gates.
#
# Sourced, not executed.  One function:
#
#   boot_arm64 <log> <marker> <label> <timeout_s> <kernel.elf> <disk.img> [accel]
#
# Marker semantics: a literal substring unless it begins with `re:` (then a
# Python regex, multiline).  The helper returns 0 only when the marker appears in
# the serial log — QEMU's exit code is not a verdict, because the guest halts
# itself and QEMU exits 0 after a failure.
#
# The QEMU command line mirrors tools/pkg/gate_p0_arm64.sh: -kernel hands the
# just-built ELF to the guest so a stale copy inside disk.img cannot be booted.

boot_arm64() {
  local log=$1 marker=$2 label=$3 timeout_s=$4 kernel=$5 disk=$6 accel=${7:-hvf}
  local -a MACH
  if [ "$accel" = "hvf" ]; then
    MACH=(-M virt,gic-version=3,highmem=on -cpu host -accel hvf)
  else
    MACH=(-M virt -cpu cortex-a53 -accel tcg,thread=multi -semihosting)
  fi
  rm -f "$log" "$log.qemu.err"
  python3 - "$timeout_s" "$log" "$marker" "$label" qemu-system-aarch64 \
    "${MACH[@]}" -smp 8 -m 16384M \
    -display none -serial "file:$log" -action shutdown=poweroff \
    -kernel "$kernel" \
    -drive "file=$disk,if=none,format=raw,id=hd0" \
    -device virtio-blk-device,drive=hd0 \
    -netdev user,id=net0 \
    -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56 \
    -audiodev none,id=snd0 -device virtio-sound-device,audiodev=snd0 <<'PY'
import os, re, signal, subprocess, sys, time
timeout_s = float(sys.argv[1]); log = sys.argv[2]; marker = sys.argv[3]; label = sys.argv[4]
cmd = sys.argv[5:]
pat = marker[3:] if marker.startswith("re:") else re.escape(marker)
t0 = time.monotonic(); seen = False
with open(log + ".qemu.err", "wb") as errf:
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=errf)
    while time.monotonic() - t0 < timeout_s:
        if p.poll() is not None:
            break
        try:
            txt = open(log, "rb").read().decode("utf-8", "replace")
        except OSError:
            txt = ""
        if marker and re.search(pat, txt, re.M):
            seen = True; time.sleep(2.0); break
        if "KERNEL PANIC" in txt or "FATAL kernel-mode fault" in txt:
            break
        time.sleep(0.5)
    escalated = False
    if p.poll() is None:
        escalated = True; p.send_signal(signal.SIGTERM)
        for _ in range(10):
            if p.poll() is not None: break
            time.sleep(0.5)
        if p.poll() is None:
            p.send_signal(signal.SIGKILL)
        p.wait()
if os.path.exists(log):
    final = open(log, "rb").read().decode("utf-8", "replace")
    seen = seen or (bool(marker) and bool(re.search(pat, final, re.M)))
print(f"  [{label}] QEMU {'TERM->KILL' if escalated else 'rc=%s' % p.returncode}"
      f" marker={'yes' if seen else 'no'}")
sys.exit(0 if seen else 1)
PY
}

# guest_req <name> <value> <regex> — records a check result on stdout.
# Usage inside a generated in-guest payload, not on the host.
guest_req_body='
FAILS=0
req() {  # req <what> <observed> <expected-regex>
  if echo "$2" | grep -Eq "$3"; then echo "$P check-ok: $1 = $2"; else echo "$P check-FAIL: $1 = $2 (want /$3/)"; FAILS=$((FAILS+1)); fi
}
'
