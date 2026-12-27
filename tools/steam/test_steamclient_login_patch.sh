#!/usr/bin/env bash
# tools/steam/test_steamclient_login_patch.sh — Host-side verification of
# steamclient_login_patch.c (unit selftest + real dlopen/LD_PRELOAD test +
# glibc symbol floor check).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/steamclient_login_patch.c"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/hgos-steampatch-test.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

CC="${CC:-gcc}"
CFLAGS=(-std=gnu11 -O1 -Wall -Wextra -Werror)

echo "[1/4] Building and running scanner unit selftest..."
"$CC" "${CFLAGS[@]}" -DSTEAMCLIENT_PATCH_SELFTEST -o "$TMP/selftest" "$SRC"
"$TMP/selftest"

echo "[2/4] Building shared object with strict warnings..."
"$CC" "${CFLAGS[@]}" -shared -fPIC -o "$TMP/steamclient_login_patch.so" "$SRC" -lpthread

echo "[3/4] Checking ELF GLIBC symbol floor (must be <= 2.34 for Debian 13 HobbyOS)..."
if command -v readelf >/dev/null 2>&1; then
  bad_syms="$(readelf -V "$TMP/steamclient_login_patch.so" 2>/dev/null \
    | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -u \
    | awk -F_ '{split($2,a,"."); if (a[1]*1000+a[2] > 2034) print $0}')"
  if [ -n "$bad_syms" ]; then
    echo "FAIL: steamclient_login_patch.so requires glibc > 2.34: $bad_syms" >&2
    exit 1
  fi
  echo "  GLIBC versions: $(readelf -V "$TMP/steamclient_login_patch.so" 2>/dev/null | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -u | tr '\n' ' ')"
fi

echo "[4/4] Live dlopen + LD_PRELOAD autoscan test with synthetic steamclient.so..."
cat > "$TMP/fake_steamclient.c" <<'EOF'
#include <stdint.h>
/*
 * Embed the exact CThread::Run() instruction pattern in .text so the
 * LD_PRELOAD auto-scanner must find and live-patch byte +6 (0x2f -> 0x20).
 */
__attribute__((section(".text"), aligned(16)))
const unsigned char fake_worker_code[] = {
    0x48, 0x83, 0x7b, 0x58, 0x00,                   /* cmpq $0, 0x58(%rbx) */
    0x74, 0x2f,                                     /* je +0x2f (patch -> 0x20) */
    0x48, 0x89, 0xef,                               /* mov %rbp, %rdi */
    0xff, 0x53, 0x60,                               /* call *0x60(%rbx) */
    0x48, 0x8d, 0xbb, 0xd8, 0x00, 0x00, 0x00,       /* lea 0xd8(%rbx), %rdi */
    0xbe, 0x01, 0x00, 0x00, 0x00,                   /* mov $1, %esi */
    0xe8, 0x00, 0x00, 0x00, 0x00,                   /* call Set */
    0x80, 0xbb, 0x48, 0x01, 0x00, 0x00, 0x00,       /* cmpb $0, 0x148(%rbx) */
    0x74, 0xcc,                                     /* je -0x34 */
    0x5b, 0x31, 0xc0, 0x5d, 0x41, 0x5c, 0xc3,       /* +0x20 epilogue */
    0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
    0xe8, 0x00, 0x00, 0x00, 0x00,                   /* +0x2f call throw */
};
const unsigned char *get_patch_byte_ptr(void) { return &fake_worker_code[6]; }
EOF

cat > "$TMP/driver.c" <<'EOF'
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    void *h;
    const unsigned char *(*getter)(void);
    const volatile unsigned char *p;
    int i;

    int expect_unchanged = (argc >= 3 && argv[2][0] == 'u');

    if (argc < 2) return 2;
    h = dlopen(argv[1], RTLD_NOW);
    if (!h) { fprintf(stderr, "dlopen failed: %s\n", dlerror()); return 2; }
    getter = (const unsigned char *(*)(void))dlsym(h, "get_patch_byte_ptr");
    if (!getter) { fprintf(stderr, "dlsym failed\n"); return 2; }
    p = getter();
    if (expect_unchanged) {
        usleep(250000);
        if (*p != 0x2f) {
            fprintf(stderr, "FAIL: expected untouched 0x2f, got 0x%02x\n", *p);
            return 1;
        }
        printf("UNCHANGED_OK byte=0x%02x\n", *p);
        return 0;
    }
    for (i = 0; i < 60; i++) {
        if (*p == 0x20) {
            printf("LIVE_PATCH_OK byte=0x%02x after=%dms\n", *p, i * 50);
            return 0;
        }
        usleep(50000);
    }
    fprintf(stderr, "FAIL: byte stayed 0x%02x\n", *p);
    return 1;
}
EOF

"$CC" -shared -fPIC -O1 -o "$TMP/steamclient.so" "$TMP/fake_steamclient.c"
"$CC" -O1 -o "$TMP/driver" "$TMP/driver.c" -ldl
cp "$TMP/driver" "$TMP/steam"
cp "$TMP/driver" "$TMP/steamwebhelper"

# Single-threadedness regression test (Chromium/CEF IsSingleThreaded() check):
# non-"steam" executables such as steamwebhelper MUST NOT spawn a watcher thread.
cat > "$TMP/check_single_thread.c" <<'EOF'
#include <dirent.h>
#include <stdio.h>
#include <unistd.h>

static int count_threads(void)
{
    DIR *d = opendir("/proc/self/task");
    struct dirent *de;
    int n = 0;
    if (!d) return -1;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] >= '0' && de->d_name[0] <= '9')
            n++;
    }
    closedir(d);
    return n;
}

int main(void)
{
    int n;
    usleep(50000);
    n = count_threads();
    if (n != 1) {
        fprintf(stderr, "FAIL: expected 1 thread in non-steam exe, got %d\n", n);
        return 1;
    }
    printf("SINGLE_THREAD_OK threads=%d\n", n);
    return 0;
}
EOF
"$CC" -O1 -o "$TMP/steamwebhelper_st" "$TMP/check_single_thread.c"

STEAMCLIENT_PATCH_LOG="$TMP/webhelper.log" \
  LD_PRELOAD="$TMP/steamclient_login_patch.so" \
  "$TMP/steamwebhelper_st"
if [ -s "$TMP/webhelper.log" ]; then
  echo "FAIL: non-steam steamwebhelper should not activate patcher:" >&2
  cat "$TMP/webhelper.log" >&2
  exit 1
fi

# Non-"steam" binary (steamwebhelper) must also leave steamclient.so untouched
# unless STEAMCLIENT_PATCH_FORCE=1 is explicitly set.
STEAMCLIENT_PATCH_LOG="$TMP/webhelper_dl.log" \
  LD_PRELOAD="$TMP/steamclient_login_patch.so" \
  "$TMP/steamwebhelper" "$TMP/steamclient.so" u
if [ -s "$TMP/webhelper_dl.log" ]; then
  echo "FAIL: steamwebhelper without FORCE should not write patch log:" >&2
  cat "$TMP/webhelper_dl.log" >&2
  exit 1
fi

# Also ensure lsteamclient.so is NOT touched, and DISABLE=1 leaves steamclient.so untouched.
cp "$TMP/steamclient.so" "$TMP/lsteamclient.so"

# Native "steam" executable activates automatically without STEAMCLIENT_PATCH_FORCE.
STEAMCLIENT_PATCH_LOG="$TMP/steam_patch.log" \
  LD_PRELOAD="$TMP/steamclient_login_patch.so" \
  "$TMP/steam" "$TMP/steamclient.so"

grep -q 'STEAM_PATCH patched 0x2f->0x20' "$TMP/steam_patch.log" || {
  echo "FAIL: expected patch log line missing for steam exe:" >&2
  cat "$TMP/steam_patch.log" >&2
  exit 1
}

# Non-"steam" driver with STEAMCLIENT_PATCH_FORCE=1 also activates.
STEAMCLIENT_PATCH_FORCE=1 \
  STEAMCLIENT_PATCH_LOG="$TMP/patch.log" \
  LD_PRELOAD="$TMP/steamclient_login_patch.so" \
  "$TMP/driver" "$TMP/steamclient.so"

grep -q 'STEAM_PATCH patched 0x2f->0x20' "$TMP/patch.log" || {
  echo "FAIL: expected patch log line missing:" >&2
  cat "$TMP/patch.log" >&2
  exit 1
}

STEAMCLIENT_PATCH_LOG="$TMP/lsteam.log" \
  LD_PRELOAD="$TMP/steamclient_login_patch.so" \
  "$TMP/steam" "$TMP/lsteamclient.so" u
if [ -s "$TMP/lsteam.log" ]; then
  echo "FAIL: lsteamclient.so should not trigger patch log:" >&2
  cat "$TMP/lsteam.log" >&2
  exit 1
fi

STEAMCLIENT_PATCH_DISABLE=1 \
  STEAMCLIENT_PATCH_LOG="$TMP/disabled.log" \
  LD_PRELOAD="$TMP/steamclient_login_patch.so" \
  "$TMP/steam" "$TMP/steamclient.so" u
if [ -s "$TMP/disabled.log" ]; then
  echo "FAIL: STEAMCLIENT_PATCH_DISABLE=1 should not write log" >&2
  exit 1
fi

# Test STEAMCLIENT_PATCH_OFF manual override (valid offset, out-of-exec, malformed).
sym_hex="$(nm -D "$TMP/steamclient.so" | awk '$3 == "fake_worker_code" { print $1; exit }')"
if [ -z "$sym_hex" ]; then
  echo "FAIL: could not resolve fake_worker_code vaddr via nm -D" >&2
  exit 1
fi
manual_off="$(printf '0x%x' $((0x$sym_hex + 6)))"

STEAMCLIENT_PATCH_OFF="$manual_off" \
  STEAMCLIENT_PATCH_LOG="$TMP/manual_ok.log" \
  LD_PRELOAD="$TMP/steamclient_login_patch.so" \
  "$TMP/steam" "$TMP/steamclient.so"
grep -q 'mode=manual' "$TMP/manual_ok.log" && grep -q 'STEAM_PATCH patched 0x2f->0x20' "$TMP/manual_ok.log" || {
  echo "FAIL: expected manual mode patch log:" >&2
  cat "$TMP/manual_ok.log" >&2
  exit 1
}

STEAMCLIENT_PATCH_OFF=0xdeadbeef \
  STEAMCLIENT_PATCH_LOG="$TMP/manual_oob.log" \
  LD_PRELOAD="$TMP/steamclient_login_patch.so" \
  "$TMP/steam" "$TMP/steamclient.so" u
grep -q 'outside_exec_segment' "$TMP/manual_oob.log" || {
  echo "FAIL: expected outside_exec_segment log:" >&2
  cat "$TMP/manual_oob.log" >&2
  exit 1
}

STEAMCLIENT_PATCH_OFF=nothex \
  STEAMCLIENT_PATCH_LOG="$TMP/manual_bad.log" \
  LD_PRELOAD="$TMP/steamclient_login_patch.so" \
  "$TMP/steam" "$TMP/steamclient.so" u
grep -q 'invalid_offset' "$TMP/manual_bad.log" || {
  echo "FAIL: expected invalid_offset log (must not fall back to autoscan):" >&2
  cat "$TMP/manual_bad.log" >&2
  exit 1
}

echo "test_steamclient_login_patch: PASS"
