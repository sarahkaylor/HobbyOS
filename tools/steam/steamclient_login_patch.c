/*
 * steamclient_login_patch.c — LD_PRELOAD helper that patches the Steam
 * Linux client's steamclient.so in memory so the client survives login on
 * HobbyOS's x86_64 Linux-ABI layer.
 *
 * Background: with Steam client build 1797911173, steamclient.so has this
 * conditional jump (around the "Run" launch failure path):
 *
 *   14ffe52: 74 2f        je  +0x2f     (jump taken -> process exit "Run on empty")
 *
 * Patching the 0x2f displacement byte to 0x20 turns the taken branch into
 * the not-taken path the client needs (it keeps running and the UI reaches
 * "SetLoginState: Success - OK").  This is a client stability workaround,
 * not a game DRM bypass.
 *
 * Offset history (verify with the pattern below after every Steam self-update):
 *   older client (before 2026-12-24 self-update): 0x14ff653
 *   current client 1797911173               : 0x14ffe53
 *
 * Re-derivation recipe (inside the guest, on the live steamclient.so):
 *   python3 - <<'EOF'
 *   d=open('/home/hobby/.local/share/Steam/linux64/steamclient.so','rb').read()
 *   i=d.find(b'\x74\x2f')   # the je +0x2f in the Run-empty error branch
 *   print(hex(i), d[i:i+2].hex())
 *   EOF
 * (choose the hit near the previously known offset; patch byte = offset+1)
 *
 * Build (guest):
 *   gcc -shared -fPIC -O1 -o /home/hobby/steamclient_login_patch.so \
 *       steamclient_login_patch.c -lpthread
 *
 * Usage:
 *   LD_PRELOAD=/home/hobby/steamclient_login_patch.so /usr/local/bin/hobbyos-launch-steam
 *
 * A constructor spawns a watcher thread that polls dl_iterate_phdr for a
 * mapping named steamclient.so (it is loaded after the constructor runs) and
 * patches once.  Log: $STEAMCLIENT_PATCH_LOG (default /tmp/steamclient_patch.log).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <link.h>

#ifndef STEAMCLIENT_PATCH_OFF
#define STEAMCLIENT_PATCH_OFF 0x14ffe53UL
#endif

static FILE *log_open(void)
{
    const char *p = getenv("STEAMCLIENT_PATCH_LOG");
    return fopen(p ? p : "/tmp/steamclient_patch.log", "a");
}

static int patch_steamclient(unsigned long base)
{
    uintptr_t addr = (uintptr_t)base + STEAMCLIENT_PATCH_OFF;
    uintptr_t page = addr & ~0xfffUL;
    if (mprotect((void *)page, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC))
        return 0;
    unsigned char *p = (unsigned char *)addr;
    FILE *lf = log_open();
    if (lf) {
        fprintf(lf, "STEAM_PATCH pid=%ld base=%#lx addr=%p before=%02x\n",
                (long)getpid(), base, (void *)addr, *p);
        fflush(lf);
    }
    if (*p == 0x2F) {
        *p = 0x20;
        __builtin___clear_cache((char *)addr, (char *)addr + 1);
        if (lf) { fprintf(lf, "STEAM_PATCH patched 0x2f->0x20\n"); fflush(lf); }
    }
    mprotect((void *)page, 0x2000, PROT_READ | PROT_EXEC);
    if (lf) fclose(lf);
    return 1;
}

static int phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    int *found = (int *)data;
    if (info->dlpi_name && strstr(info->dlpi_name, "steamclient.so")) {
        patch_steamclient((unsigned long)info->dlpi_addr);
        *found = 1;
        return 1;
    }
    return 0;
}

static void *watcher(void *arg)
{
    (void)arg;
    for (int i = 0; i < 6000; i++) {
        int found = 0;
        dl_iterate_phdr(phdr_cb, &found);
        if (found) return NULL;
        usleep(20000);
    }
    return NULL;
}

__attribute__((constructor)) static void patch_init(void)
{
    pthread_t th;
    pthread_create(&th, NULL, watcher, NULL);
    pthread_detach(th);
}
