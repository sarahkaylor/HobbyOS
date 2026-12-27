/*
 * steamclient_login_patch.c — LD_PRELOAD helper that patches Valve's
 * steamclient.so in memory so the Steam Linux client survives login on
 * HobbyOS's x86_64 Linux-ABI layer.
 *
 * Root cause (disassembled from steamrt64/steamclient.so and
 * linux64/steamclient.so):
 *
 *   A Steam CThread::Run() worker loop waits on CThreadEvent::Wait(INFINITE),
 *   then tests whether its std::function::_M_manager slot (0x58(%rbx)) is
 *   NULL before invoking the functor:
 *
 *     48 83 7b 58 00          cmpq   $0x0, 0x58(%rbx)
 *     74 2f                   je     +0x2f          ; -> call std::__throw_bad_function_call()
 *     48 89 ef                mov    %rbp, %rdi
 *     ff 53 60                call   *0x60(%rbx)
 *     48 8d bb d8 00 00 00    lea    0xd8(%rbx), %rdi
 *     be 01 00 00 00          mov    $0x1, %esi
 *     e8 xx xx xx xx          call   CThreadEvent::Set
 *     80 bb 48 01 00 00 00    cmpb   $0x0, 0x148(%rbx)
 *     74 cc                   je     -0x34          ; loop back to Wait
 *     5b 31 c0 5d 41 5c c3    pop %rbx; xor %eax,%eax; pop %rbp; pop %r12; ret  (+0x20)
 *     ...
 *     e8 yy yy yy yy          call   std::__throw_bad_function_call()           (+0x2f)
 *
 * Patching the je disp8 byte from 0x2f to 0x20 redirects the empty-functor
 * branch to the clean epilogue (return 0) instead of throwing
 * std::bad_function_call -> SIGABRT -> CCrossProcessPipe Broken pipe.
 * This is a client stability workaround, not a game DRM bypass.
 *
 * Auto-scanner (default):
 *   Scans PT_LOAD && PF_X segments of any loaded module whose basename is
 *   exactly "steamclient.so" (never lsteamclient.so) for the relocation-free
 *   25-byte signature above, verifies both the +0x20 epilogue
 *   (5b 31 c0 5d 41 5c c3) and the +0x2f call opcode (0xe8), and patches
 *   ONLY when exactly one match is found.  Works across Steam self-updates
 *   (e.g. 1797451042 at 0x14ff653, 1797911173 at 0x14ffe53, linux64 at
 *   0x1429813) and safely skips 32-bit binaries.
 *
 * Manual override:
 *   Compile with -DSTEAMCLIENT_PATCH_OFF=0x... or set runtime environment
 *   variable STEAMCLIENT_PATCH_OFF=0x... to target a specific offset instead
 *   of scanning.  Set STEAMCLIENT_PATCH_DISABLE=1 to disable.
 *   By default the constructor only activates when /proc/self/exe has
 *   basename "steam" (so child processes such as Chromium/CEF steamwebhelper
 *   zygote/gpu-process never get an extra watcher thread in .init_array and
 *   pass sandbox::ThreadHelpers::IsSingleThreaded()); set
 *   STEAMCLIENT_PATCH_FORCE=1 to activate in non-"steam" test harnesses.
 *
 * Build (x86_64, glibc 2.34-compatible on Debian 13+):
 *   gcc -std=gnu11 -shared -fPIC -O1 -Wall -Wextra -Werror \
 *       -o steamclient_login_patch.so steamclient_login_patch.c -lpthread
 *
 * Usage:
 *   LD_PRELOAD=/usr/local/lib/hobbyos/steamclient_login_patch.so \
 *       /usr/local/bin/hobbyos-launch-steam
 *
 * Log: $STEAMCLIENT_PATCH_LOG (default /tmp/steamclient_patch.log).
 */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * Pattern pieces around the je disp8 byte:
 *   k_sig_prefix: 48 83 7b 58 00 74       (6 bytes: cmpq $0,0x58(%rbx); je ...)
 *   disp8 byte:   0x2f (unpatched) or 0x20 (already patched)
 *   k_sig_suffix: 48 89 ef ff 53 60 48 8d bb d8 00 00 00 be 01 00 00 00 (18 bytes)
 *   Total 25-byte signature with patch byte at index +6.
 */
static const unsigned char k_sig_prefix[6] = {
    0x48, 0x83, 0x7b, 0x58, 0x00, 0x74,
};
static const unsigned char k_sig_suffix[18] = {
    0x48, 0x89, 0xef,
    0xff, 0x53, 0x60,
    0x48, 0x8d, 0xbb, 0xd8, 0x00, 0x00, 0x00,
    0xbe, 0x01, 0x00, 0x00, 0x00,
};
static const unsigned char k_epilogue[7] = {
    0x5b, 0x31, 0xc0, 0x5d, 0x41, 0x5c, 0xc3,
};

#define PATCH_DISP_IDX      6UL
#define JE_NEXT_IDX         7UL
#define TARGET_CLEAN_DISP   0x20UL
#define TARGET_THROW_DISP   0x2fUL
#define SIG_MIN_TAIL_LEN    (JE_NEXT_IDX + TARGET_THROW_DISP + 1UL)

static int parse_hex_ulong(const char *s, unsigned long *out)
{
    unsigned long val = 0;
    int digits = 0;

    if (!s || !s[0])
        return 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    while (*s) {
        unsigned long d;
        if (*s >= '0' && *s <= '9')
            d = (unsigned long)(*s - '0');
        else if (*s >= 'a' && *s <= 'f')
            d = (unsigned long)(*s - 'a' + 10);
        else if (*s >= 'A' && *s <= 'F')
            d = (unsigned long)(*s - 'A' + 10);
        else
            return 0;
        if (val > (~0UL >> 4))
            return 0;
        val = (val << 4) | d;
        digits++;
        s++;
    }
    if (!digits)
        return 0;
    *out = val;
    return 1;
}

static int is_steamclient_soname(const char *path)
{
    const char *base;

    if (!path || !path[0])
        return 0;
    base = strrchr(path, '/');
    base = base ? (base + 1) : path;
    return strcmp(base, "steamclient.so") == 0;
}

static int is_steam_client_exe_path(const char *path)
{
    const char *base;
    size_t len;

    if (!path || !path[0])
        return 0;
    base = strrchr(path, '/');
    base = base ? (base + 1) : path;
    len = strlen(base);
    if (len > 10 && strcmp(base + len - 10, " (deleted)") == 0)
        len -= 10;
    return len == 5 && memcmp(base, "steam", 5) == 0;
}

/*
 * Scan a byte buffer for the unique steamclient.so CThread::Run() site.
 * Returns the count of unpatched (0x2f) matches and sets *out_off to the
 * offset of the 0x2f byte when count >= 1.  Increments *out_already for
 * any site already patched to 0x20.
 */
static int scan_for_patch_site(const unsigned char *buf, size_t len,
                               size_t *out_off, int *out_already)
{
    int unpatched = 0;
    size_t i;

    if (!buf || len < SIG_MIN_TAIL_LEN)
        return 0;

    for (i = 0; i + SIG_MIN_TAIL_LEN <= len; i++) {
        unsigned char disp;
        if (buf[i] != k_sig_prefix[0])
            continue;
        if (memcmp(buf + i, k_sig_prefix, sizeof(k_sig_prefix)) != 0)
            continue;
        disp = buf[i + PATCH_DISP_IDX];
        if (disp != TARGET_THROW_DISP && disp != TARGET_CLEAN_DISP)
            continue;
        if (memcmp(buf + i + JE_NEXT_IDX, k_sig_suffix, sizeof(k_sig_suffix)) != 0)
            continue;
        if (memcmp(buf + i + JE_NEXT_IDX + TARGET_CLEAN_DISP,
                   k_epilogue, sizeof(k_epilogue)) != 0)
            continue;
        if (buf[i + JE_NEXT_IDX + TARGET_THROW_DISP] != 0xe8)
            continue;

        if (disp == TARGET_THROW_DISP) {
            unpatched++;
            if (out_off)
                *out_off = i + PATCH_DISP_IDX;
        } else {
            if (out_already)
                (*out_already)++;
        }
    }
    return unpatched;
}

#ifndef STEAMCLIENT_PATCH_SELFTEST

static FILE *log_open(void)
{
    const char *p = getenv("STEAMCLIENT_PATCH_LOG");
    return fopen((p && p[0]) ? p : "/tmp/steamclient_patch.log", "a");
}

static int get_manual_offset(unsigned long *out)
{
    const char *env = getenv("STEAMCLIENT_PATCH_OFF");
    if (env && env[0])
        return parse_hex_ulong(env, out) ? 1 : -1;
#ifdef STEAMCLIENT_PATCH_OFF
    *out = (unsigned long)(STEAMCLIENT_PATCH_OFF);
    return 1;
#else
    (void)out;
    return 0;
#endif
}

static int apply_byte_patch(uintptr_t addr, unsigned long base,
                            const char *name, int restore_prot,
                            const char *mode)
{
    long ps = sysconf(_SC_PAGESIZE);
    size_t page_size = (ps > 0) ? (size_t)ps : 4096UL;
    uintptr_t page = addr & ~(uintptr_t)(page_size - 1UL);
    unsigned char *p = (unsigned char *)addr;
    unsigned char before;
    FILE *lf;

    if (mprotect((void *)page, page_size, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        lf = log_open();
        if (lf) {
            fprintf(lf, "STEAM_PATCH pid=%ld mode=%s mod=%s off=%#lx mprotect_rw_failed\n",
                    (long)getpid(), mode, name ? name : "?",
                    (unsigned long)(addr - (uintptr_t)base));
            fclose(lf);
        }
        return 0;
    }

    before = *p;
    lf = log_open();
    if (lf) {
        fprintf(lf, "STEAM_PATCH pid=%ld mode=%s mod=%s base=%#lx off=%#lx addr=%p before=%02x\n",
                (long)getpid(), mode, name ? name : "?", base,
                (unsigned long)(addr - (uintptr_t)base), (void *)addr, before);
        fflush(lf);
    }

    if (before == TARGET_THROW_DISP) {
        *p = (unsigned char)TARGET_CLEAN_DISP;
        __builtin___clear_cache((char *)addr, (char *)addr + 1);
        if (lf) {
            fprintf(lf, "STEAM_PATCH patched 0x2f->0x20 off=%#lx\n",
                    (unsigned long)(addr - (uintptr_t)base));
            fflush(lf);
        }
    }

    mprotect((void *)page, page_size, restore_prot);
    if (lf)
        fclose(lf);
    return (before == TARGET_THROW_DISP || before == TARGET_CLEAN_DISP);
}

static int patch_steamclient_manual(const struct dl_phdr_info *info, unsigned long off)
{
    unsigned long base = (unsigned long)info->dlpi_addr;
    int restore_prot = PROT_READ | PROT_EXEC;
    int in_exec = 0;

    for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        ElfW(Xword) seg_len = (ph->p_filesz < ph->p_memsz) ? ph->p_filesz : ph->p_memsz;
        if (ph->p_type != PT_LOAD ||
            (ph->p_flags & (PF_R | PF_X)) != (PF_R | PF_X) ||
            seg_len == 0)
            continue;
        if (off >= (unsigned long)ph->p_vaddr &&
            (off - (unsigned long)ph->p_vaddr) < (unsigned long)seg_len) {
            in_exec = 1;
            if (ph->p_flags & PF_W)
                restore_prot |= PROT_WRITE;
            break;
        }
    }

    if (!in_exec) {
        FILE *lf = log_open();
        if (lf) {
            fprintf(lf, "STEAM_PATCH pid=%ld mode=manual mod=%s off=%#lx outside_exec_segment\n",
                    (long)getpid(), info->dlpi_name ? info->dlpi_name : "?", off);
            fclose(lf);
        }
        return 0;
    }

    return apply_byte_patch((uintptr_t)base + (uintptr_t)off, base,
                            info->dlpi_name, restore_prot, "manual");
}

static int patch_steamclient_autoscan(const struct dl_phdr_info *info)
{
    unsigned long base = (unsigned long)info->dlpi_addr;
    int total_unpatched = 0;
    int total_already = 0;
    uintptr_t match_addr = 0;
    int match_restore_prot = PROT_READ | PROT_EXEC;

    for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        const unsigned char *seg;
        size_t seg_len;
        size_t rel_off = 0;
        int already = 0;
        int n;

        if (ph->p_type != PT_LOAD ||
            (ph->p_flags & (PF_R | PF_X)) != (PF_R | PF_X) ||
            ph->p_filesz == 0 || ph->p_memsz == 0)
            continue;

        seg = (const unsigned char *)((uintptr_t)base + (uintptr_t)ph->p_vaddr);
        seg_len = (size_t)(ph->p_filesz < ph->p_memsz ? ph->p_filesz : ph->p_memsz);
        n = scan_for_patch_site(seg, seg_len, &rel_off, &already);
        total_unpatched += n;
        total_already += already;
        if (n == 1 && total_unpatched == 1) {
            match_addr = (uintptr_t)seg + (uintptr_t)rel_off;
            match_restore_prot = PROT_READ | PROT_EXEC |
                                 ((ph->p_flags & PF_W) ? PROT_WRITE : 0);
        }
    }

    if (total_unpatched == 1 && total_already == 0) {
        return apply_byte_patch(match_addr, base, info->dlpi_name,
                                match_restore_prot, "autoscan");
    }

    if (total_unpatched == 0 && total_already == 1) {
        FILE *lf = log_open();
        if (lf) {
            fprintf(lf, "STEAM_PATCH pid=%ld mode=autoscan mod=%s already_patched\n",
                    (long)getpid(), info->dlpi_name ? info->dlpi_name : "?");
            fclose(lf);
        }
        return 1;
    }

    {
        FILE *lf = log_open();
        if (lf) {
            fprintf(lf, "STEAM_PATCH pid=%ld mode=autoscan mod=%s skipped unpatched=%d already=%d\n",
                    (long)getpid(), info->dlpi_name ? info->dlpi_name : "?",
                    total_unpatched, total_already);
            fclose(lf);
        }
    }
    return 0;
}

static int phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    int *done = (int *)data;
    unsigned long manual_off = 0;
    int manual_rc;

    (void)size;
    if (!is_steamclient_soname(info->dlpi_name))
        return 0;

    manual_rc = get_manual_offset(&manual_off);
    if (manual_rc > 0) {
        (void)patch_steamclient_manual(info, manual_off);
    } else if (manual_rc < 0) {
        const char *env = getenv("STEAMCLIENT_PATCH_OFF");
        FILE *lf = log_open();
        if (lf) {
            fprintf(lf, "STEAM_PATCH pid=%ld mode=manual mod=%s invalid_offset=%s\n",
                    (long)getpid(), info->dlpi_name ? info->dlpi_name : "?",
                    env ? env : "");
            fclose(lf);
        }
    } else {
        (void)patch_steamclient_autoscan(info);
    }

    *done = 1;
    return 0;
}

static void *watcher(void *arg)
{
    int i;

    (void)arg;
    for (i = 0; i < 2400; i++) {
        int done = 0;
        dl_iterate_phdr(phdr_cb, &done);
        if (done)
            return NULL;
        usleep(50000);
    }
    return NULL;
}

#else /* STEAMCLIENT_PATCH_SELFTEST */

static void build_synthetic_func(unsigned char *dst, unsigned char disp,
                                 int bad_epilogue, int bad_call)
{
    memset(dst, 0x90, 96);
    memcpy(dst + 0, k_sig_prefix, sizeof(k_sig_prefix));
    dst[PATCH_DISP_IDX] = disp;
    memcpy(dst + JE_NEXT_IDX, k_sig_suffix, sizeof(k_sig_suffix));
    /* call CThreadEvent::Set (5B), cmpb $0,0x148(%rbx) (7B), je -0x34 (2B) */
    dst[25] = 0xe8;
    dst[30] = 0x80; dst[31] = 0xbb; dst[32] = 0x48; dst[33] = 0x01;
    dst[37] = 0x74; dst[38] = 0xcc;
    memcpy(dst + JE_NEXT_IDX + TARGET_CLEAN_DISP, k_epilogue, sizeof(k_epilogue));
    if (bad_epilogue)
        dst[JE_NEXT_IDX + TARGET_CLEAN_DISP] = 0x90;
    dst[JE_NEXT_IDX + TARGET_THROW_DISP] = bad_call ? 0x90 : 0xe8;
}

int main(void)
{
    unsigned char buf[256];
    size_t off = 0;
    int already = 0;
    int n;

    /* 1. Single valid unpatched site. */
    memset(buf, 0x90, sizeof(buf));
    build_synthetic_func(buf + 32, 0x2f, 0, 0);
    n = scan_for_patch_site(buf, sizeof(buf), &off, &already);
    if (n != 1 || already != 0 || off != 32 + PATCH_DISP_IDX) {
        fprintf(stderr, "FAIL test1: n=%d already=%d off=%zu\n", n, already, off);
        return 1;
    }

    /* 2. Already patched site (0x20). */
    buf[off] = 0x20;
    already = 0;
    n = scan_for_patch_site(buf, sizeof(buf), &off, &already);
    if (n != 0 || already != 1) {
        fprintf(stderr, "FAIL test2: n=%d already=%d\n", n, already);
        return 1;
    }

    /* 3. Wrong epilogue at +0x20 must be rejected. */
    memset(buf, 0x90, sizeof(buf));
    build_synthetic_func(buf + 16, 0x2f, 1, 0);
    already = 0;
    n = scan_for_patch_site(buf, sizeof(buf), &off, &already);
    if (n != 0 || already != 0) {
        fprintf(stderr, "FAIL test3: n=%d already=%d\n", n, already);
        return 1;
    }

    /* 4. Missing call (0xe8) at +0x2f must be rejected. */
    memset(buf, 0x90, sizeof(buf));
    build_synthetic_func(buf + 16, 0x2f, 0, 1);
    already = 0;
    n = scan_for_patch_site(buf, sizeof(buf), &off, &already);
    if (n != 0 || already != 0) {
        fprintf(stderr, "FAIL test4: n=%d already=%d\n", n, already);
        return 1;
    }

    /* 5. Two valid matches must report n=2 so autoscan refuses to patch. */
    memset(buf, 0x90, sizeof(buf));
    build_synthetic_func(buf + 8, 0x2f, 0, 0);
    build_synthetic_func(buf + 128, 0x2f, 0, 0);
    already = 0;
    n = scan_for_patch_site(buf, sizeof(buf), &off, &already);
    if (n != 2 || already != 0) {
        fprintf(stderr, "FAIL test5: n=%d already=%d\n", n, already);
        return 1;
    }

    /* 6. Exact basename match rejects lsteamclient.so. */
    if (!is_steamclient_soname("/home/hobby/.local/share/Steam/steamrt64/steamclient.so") ||
        !is_steamclient_soname("steamclient.so") ||
        is_steamclient_soname("/CP/WINE/lib/wine/x86_64-unix/lsteamclient.so") ||
        is_steamclient_soname("lsteamclient.so") ||
        is_steamclient_soname("")) {
        fprintf(stderr, "FAIL test6: soname filter\n");
        return 1;
    }

    /* 7. Hex offset parser. */
    {
        unsigned long parsed = 0;
        if (!parse_hex_ulong("0x14ffe53", &parsed) || parsed != 0x14ffe53UL ||
            !parse_hex_ulong("14ff653", &parsed) || parsed != 0x14ff653UL ||
            parse_hex_ulong("nothex", &parsed) || parse_hex_ulong("", &parsed)) {
            fprintf(stderr, "FAIL test7: hex parser\n");
            return 1;
        }
    }

    /* 8. Executable basename filter: only native "steam" client activates. */
    if (!is_steam_client_exe_path("/home/hobby/.local/share/Steam/steamrt64/steam") ||
        !is_steam_client_exe_path("/usr/bin/steam (deleted)") ||
        !is_steam_client_exe_path("steam") ||
        is_steam_client_exe_path("/home/hobby/.local/share/Steam/steamrt64/steamwebhelper") ||
        is_steam_client_exe_path("steamwebhelper") ||
        is_steam_client_exe_path("/CP/WINE/bin/wine") ||
        is_steam_client_exe_path("steam.exe") ||
        is_steam_client_exe_path("steam (deleted)x") ||
        is_steam_client_exe_path("")) {
        fprintf(stderr, "FAIL test8: exe path filter\n");
        return 1;
    }

    printf("steamclient_login_patch selftest: PASS (8/8)\n");
    return 0;
}

#endif /* !STEAMCLIENT_PATCH_SELFTEST */

#ifndef STEAMCLIENT_PATCH_SELFTEST

static int should_activate_for_current_exe(void)
{
    const char *force = getenv("STEAMCLIENT_PATCH_FORCE");
    char exe_buf[4096];
    ssize_t n;

    if (force && strcmp(force, "1") == 0)
        return 1;

    n = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n > 0) {
        exe_buf[n] = '\0';
        return is_steam_client_exe_path(exe_buf);
    }

    return is_steam_client_exe_path(program_invocation_short_name);
}

__attribute__((constructor)) static void patch_init(void)
{
    const char *disable = getenv("STEAMCLIENT_PATCH_DISABLE");
    int done = 0;
    pthread_t th;

    if (disable && strcmp(disable, "1") == 0)
        return;

    /*
     * Only activate in the Steam client executable ("steam"). Child processes
     * that inherit LD_PRELOAD — notably Chromium/CEF's steamwebhelper zygote
     * and gpu-process — assert single-threadedness via
     * sandbox::ThreadHelpers::IsSingleThreaded() before main() spawns threads,
     * and trap with SIGTRAP if .init_array creates a watcher thread.
     */
    if (!should_activate_for_current_exe())
        return;

    dl_iterate_phdr(phdr_cb, &done);
    if (done)
        return;

    if (pthread_create(&th, NULL, watcher, NULL) == 0)
        pthread_detach(th);
}

#endif /* STEAMCLIENT_PATCH_SELFTEST */
