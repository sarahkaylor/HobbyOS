#!/usr/bin/env python3
"""Minimal, idempotent HobbyOS compatibility patches for Debian 13 Mesa (25.0.7+).

With HobbyOS's new /sys/dev/char/226:* + /sys/class/drm sysfs, XHOBBY.BIN DRI3
v1.2 + Present + SyncShm, and Debian 13 glibc 2.41 rootfs, Mesa NVK/Venus/Zink
uses standard Linux DRM/DRI3 paths directly. Only three surgical adjustments
remain for optimal HobbyOS kernel compatibility:

  1. src/util/os_misc.c: 250 ms cached sysinfo(2) fallback if /proc/meminfo
     is absent (used by NVK memory budget queries).
  2. src/util/disk_cache_os.c: fall back from posix_fallocate() to ftruncate()
     on EOPNOTSUPP / ENOSYS / EINVAL so shader cache works on ext2/tmpfs.
  3. src/nouveau/vulkan/nvkmd/nouveau/nvkmd_nouveau_{mem,va}.c: promote large
     VRAM BOs (>=2 MiB / >=64 KiB) to 2 MiB / 64 KiB alignment so HobbyOS's
     nv_drm VM_BIND emits 2 MiB large GPU PTEs (toggle via HB_NVK_LARGE_PAGES).
"""

import argparse
import os
import sys


def replace_once(path, old, new, desc, marker):
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if marker in text:
        print(f"patch_mesa_deb13: {os.path.basename(path)} already patched [{desc}]")
        return
    count = text.count(old)
    if count != 1:
        raise RuntimeError(
            f"{path}: expected 1 match for [{desc}], found {count}"
        )
    text = text.replace(old, new, 1)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    print(f"patch_mesa_deb13: applied [{desc}]")


def patch_os_misc(src):
    p = os.path.join(src, "src/util/os_misc.c")
    with open(p, "r", encoding="utf-8") as f:
        t = f.read()
    if "HB_DEB13_SYSINFO_FALLBACK" in t:
        print("patch_mesa_deb13: os_misc.c already patched")
        return

    inc_anchor = '#include "macros.h"\n'
    assert inc_anchor in t, "os_misc.c macros.h anchor missing"
    t = t.replace(
        inc_anchor,
        inc_anchor
        + "#if defined(__linux__)\n"
        + "#include <sys/sysinfo.h> /* HB_DEB13_SYSINFO_FALLBACK */\n"
        + "#include <time.h>\n"
        + "#endif\n",
        1,
    )

    helper = """#if DETECT_OS_LINUX
static inline bool
hb_cached_sysinfo_avail(uint64_t *size)
{
   static uint64_t cached_avail = 0;
   static uint64_t cached_ns = 0;
   struct timespec ts;
   uint64_t now_ns = 0;
   if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
      now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
   uint64_t prev_ns = __atomic_load_n(&cached_ns, __ATOMIC_RELAXED);
   uint64_t prev_val = __atomic_load_n(&cached_avail, __ATOMIC_RELAXED);
   if (prev_val > 0 && now_ns >= prev_ns && (now_ns - prev_ns) < 250000000ULL) {
      *size = prev_val;
      return true;
   }
   struct sysinfo si;
   if (sysinfo(&si) == 0 && si.mem_unit > 0) {
      uint64_t avail = (uint64_t)si.freeram * (uint64_t)si.mem_unit;
      if (!avail)
         avail = ((uint64_t)si.totalram * (uint64_t)si.mem_unit) / 2;
      if (avail > 0) {
         __atomic_store_n(&cached_avail, avail, __ATOMIC_RELAXED);
         __atomic_store_n(&cached_ns, now_ns, __ATOMIC_RELAXED);
      }
      *size = avail;
      return avail > 0;
   }
   return false;
}
#endif

"""
    fn_sig = "bool\nos_get_available_system_memory(uint64_t *size)\n{\n"
    assert t.count(fn_sig) == 1, "os_misc.c os_get_available_system_memory missing"
    t = t.replace(fn_sig, helper + fn_sig, 1)

    old_body = """#if DETECT_OS_LINUX
   char *meminfo = os_read_file("/proc/meminfo", NULL);
   if (!meminfo)
      return false;"""
    new_body = """#if DETECT_OS_LINUX
   static int hb_no_meminfo = 0;
   if (__atomic_load_n(&hb_no_meminfo, __ATOMIC_RELAXED))
      return hb_cached_sysinfo_avail(size);
   char *meminfo = os_read_file("/proc/meminfo", NULL);
   if (!meminfo) {
      __atomic_store_n(&hb_no_meminfo, 1, __ATOMIC_RELAXED);
      return hb_cached_sysinfo_avail(size);
   }"""
    assert t.count(old_body) == 1, "os_misc.c /proc/meminfo block missing"
    t = t.replace(old_body, new_body, 1)

    with open(p, "w", encoding="utf-8") as f:
        f.write(t)
    print("patch_mesa_deb13: applied [os_misc.c sysinfo fallback]")


def patch_disk_cache_os(src):
    p = os.path.join(src, "src/util/disk_cache_os.c")
    old = """      if (posix_fallocate(fd, 0, size) != 0)
         goto path_fail;"""
    new = """      /* HB_DEB13_FALLOCATE_FALLBACK */
      int hb_ret = posix_fallocate(fd, 0, size);
      if (hb_ret != 0) {
         if (hb_ret == EOPNOTSUPP || hb_ret == ENOSYS || hb_ret == EINVAL) {
            if (ftruncate(fd, size) == -1)
               goto path_fail;
         } else {
            goto path_fail;
         }
      }"""
    replace_once(
        p, old, new, "disk_cache_os.c posix_fallocate fallback",
        "HB_DEB13_FALLOCATE_FALLBACK",
    )


HB_LARGE_PAGE_HELPER = """
/* HB_DEB13_NVK_LARGE_PAGES: align >=2 MiB / >=64 KiB VRAM allocations so
 * HobbyOS nv_drm VM_BIND emits 2 MiB GPU PTEs. */
static inline bool
hb_nvk_large_pages_enabled(void)
{
   static int cached = -1;
   int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
   if (v < 0) {
      const char *e = getenv("HB_NVK_LARGE_PAGES");
      v = (e && e[0] == '0') ? 0 : 1;
      __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
   }
   return v != 0;
}

static inline uint64_t
hb_nvk_large_align(uint64_t size_B)
{
   if (size_B >= (2ULL << 20))
      return (2ULL << 20);
   if (size_B >= (64ULL << 10))
      return (64ULL << 10);
   return 0;
}
"""


def patch_nvk_large_pages(src):
    d = os.path.join(src, "src/nouveau/vulkan/nvkmd/nouveau")
    memp = os.path.join(d, "nvkmd_nouveau_mem.c")
    vap = os.path.join(d, "nvkmd_nouveau_va.c")

    for p in (memp, vap):
        replace_once(
            p,
            '#include "vk_log.h"\n',
            '#include "vk_log.h"\n#include <stdlib.h>\n' + HB_LARGE_PAGE_HELPER,
            f"{os.path.basename(p)} large-page helper",
            "HB_DEB13_NVK_LARGE_PAGES",
        )

    replace_once(
        memp,
        """   const uint32_t mem_align_B = _dev->pdev->bind_align_B;
   size_B = align64(size_B, mem_align_B);

   assert(util_is_power_of_two_or_zero64(align_B));
   const uint64_t va_align_B = MAX2(mem_align_B, align_B);""",
        """   /* HB_DEB13_NVK_MEM_ALIGN */
   uint64_t mem_align_B = _dev->pdev->bind_align_B;
   if ((domains & NOUVEAU_WS_BO_VRAM) && hb_nvk_large_pages_enabled())
      mem_align_B = MAX2(mem_align_B, hb_nvk_large_align(size_B));
   size_B = align64(size_B, mem_align_B);

   assert(util_is_power_of_two_or_zero64(align_B));
   const uint64_t va_align_B = MAX2(mem_align_B, align_B);""",
        "nvkmd_nouveau_mem.c 2M/64K VRAM alignment",
        "HB_DEB13_NVK_MEM_ALIGN",
    )

    replace_once(
        vap,
        """   result = alloc_heap_addr(dev, log_obj, flags, size_B, align_B,
                            fixed_addr, &va->base.addr);""",
        """   /* HB_DEB13_NVK_VA_ALIGN */
   uint64_t hb_va_align_B = align_B;
   if (!(flags & NVKMD_VA_ALLOC_FIXED) && hb_nvk_large_pages_enabled())
      hb_va_align_B = MAX2(hb_va_align_B, hb_nvk_large_align(size_B));
   result = alloc_heap_addr(dev, log_obj, flags, size_B, hb_va_align_B,
                            fixed_addr, &va->base.addr);""",
        "nvkmd_nouveau_va.c 2M/64K VA alignment",
        "HB_DEB13_NVK_VA_ALIGN",
    )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True, help="Unpacked Mesa source directory")
    args = ap.parse_args()
    patch_os_misc(args.src)
    patch_disk_cache_os(args.src)
    patch_nvk_large_pages(args.src)
    print("patch_mesa_deb13: all patches ok")


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(f"patch_mesa_deb13: ERROR: {exc}", file=sys.stderr)
        sys.exit(1)
