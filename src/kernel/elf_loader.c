/* src/kernel/elf_loader.c — GB-013 ELF loader mapper (the second, mapping
 * half of the ELF-loader increment; the parser is src/kernel/elf_image.c).
 *
 * Contract: docs/elf-loader.md §2 — read the open flat file, parse it
 * (elf_image.c), build the per-page region plan (elf_build_plan), map ONE
 * region per PT_LOAD with the REAL protections, eager-copy the segment bytes
 * into fresh frames, and hand back the runtime entry (base + e_entry) for the
 * caller to set via process_set_entry.
 *
 * M0 freeze (docs/shared-libs.md §1/§4 lane B) adds three things on top:
 *
 *   - ARCH NEUTRALITY.  The mapper used to be x86_64-only ("the compat track is
 *     intel-only").  The plan -> vm_region_insert -> vm_map_page loop never had
 *     anything x86-specific in it, so it now runs on both arches: a build's
 *     parser accepts its own e_machine (ELF_MACHINE_NATIVE), the frame fill and
 *     the p_flags mapping are shared, and R_*_RELATIVE already covers
 *     R_AARCH64_RELATIVE.  The flat .bin path, the ET_EXEC/needs_low_window
 *     refusal and the compat (Linux-ABI) track are untouched.
 *
 *   - PT_INTERP.  A native ET_DYN may name an interpreter (/LDHOBBY.SO).  The
 *     loader then maps the executable at USER_IMG_BASE exactly as before, maps
 *     the interpreter into the first free USER_LIB slot (16 MiB slots from
 *     USER_LIB_BASE, first-fit) with ITS OWN p_flags and ITS OWN RELATIVE
 *     relocations applied against its own base, writes struct hb_start
 *     (src/include/startup.h, ABI 1) into one read-only page at USER_START_BASE,
 *     and reports interp_base + e_entry as the runtime entry.  Everything after
 *     that is userspace: the kernel never reads a symbol table.
 *
 *   - The compat track refused PT_INTERP until the RimWorld lane: now an
 *     explicit ELF_LOAD_COMPAT_INTERP accepts ANY absolute interpreter path
 *     (a real glibc ld.so), maps it in a USER_LIB slot with its own p_flags
 *     and NO kernel relocation pass, and reports the interpreter entry —
 *     the Linux model (docs/rw-ldso-design.md).  flags == 0 keeps the
 *     historical ELF_ERR_INTERP refusal, and elf_interp_is_native still
 *     gates the native track, so LDHOBBY.SO semantics are untouched.
 *
 * Kernel constraints: freestanding (-ffreestanding, -mgeneral-regs-only), no
 * libc beyond the kernel's own helpers, byte-wise loops only, no FP/SIMD, no
 * unaligned access.  Iterates the already-validated plan so no untrusted
 * length is trusted at mapping time, and every frame allocated here is freed on
 * every failure path (the vm/loader unit suites assert exact frame counts).
 */

#include "elf_image.h"
#include "vm.h"
#include "fat16.h"
#include "frame.h"
#include "errno.h"
#include "startup.h"
#include "program_loader.h" /* struct elf_load_info + ELF_LOAD_* (lane B) */
#include "fs.h" /* cp/ext2b: fs_read_ext2_file (PT_INTERP on /EXT) */
#include "page_cache.h"
#include "vfs.h"

extern void uart_puts(const char *s);

/* vm.h freezes the slot geometry as OFFSETS (USER_LIB_OFF/SIZE/SLOT_SIZE/MAX,
 * USER_START_OFF/SIZE) and has no BASE convenience macros; derive them here
 * rather than editing lane A's file (vm.h is lane A's, in parallel). */
#define ELF_USER_LIB_BASE (USER_VA_BASE + USER_LIB_OFF)
#define ELF_USER_START_BASE (USER_VA_BASE + USER_START_OFF)

/* The image slot is 2 MiB aligned, so a base chosen in the same 2 MiB residue
 * class as the image's lowest PT_LOAD keeps (base - vaddr_base) a multiple of
 * every p_align up to 2 MiB — the ELF loader's own placement rule, expressed
 * for the arithmetic this loader actually performs (segments land at
 * base + (vaddr - vaddr_base)). */
#define EL_IMG_ALIGN 0x200000ULL

/* --- little-endian helpers over our own (page-aligned) stage ------------ */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)rd16(p) | ((uint32_t)rd16(p + 2) << 16);
}

static uint64_t rd64(const uint8_t *p) {
  return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr32(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void wr64(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* ELF_PF_* → VM_PROT_* (gaming.md §2.2 #1: the loaded image gets real
 * protections, not one big RWX region).  ELF: X=1 W=2 R=4; VM: R=1 W=2 X=4. */
static uint16_t elf_pf_to_vmprot(uint32_t pf) {
  uint16_t p = 0;
  if (pf & ELF_PF_R) p |= VM_PROT_READ;
  if (pf & ELF_PF_W) p |= VM_PROT_WRITE;
  if (pf & ELF_PF_X) p |= VM_PROT_EXEC;
  return p;
}

/* Copy `n` bytes src→dst, byte-wise (freestanding-safe). */
static void el_copy(uint8_t *dst, const uint8_t *src, uint64_t n) {
  for (uint64_t i = 0; i < n; i++) dst[i] = src[i];
}

/* Zero `n` bytes (freestanding-safe). */
static void el_zero(uint8_t *p, uint64_t n) {
  for (uint64_t i = 0; i < n; i++) p[i] = 0;
}

/* Return a contiguous frame range to the pool (frame_alloc_contig is a run of
 * independent 4 KiB frames, so the teardown is per-frame). */
static void el_free_contig(uint64_t base, uint64_t pages) {
  for (uint64_t i = 0; i < pages; i++)
    frame_free(base + i * FRAME_SIZE);
}

/* Read a whole FAT16 file into a freshly allocated contiguous frame range.
 * Returns the base address, or 0 with nothing leaked.  `pages_out` is only
 * written on success. */
static uint64_t el_read_file(uint16_t cluster, uint32_t fsize, uint64_t *pages_out) {
  if (fsize == 0) return 0;
  uint64_t pages = ((uint64_t)fsize + FRAME_SIZE - 1) / FRAME_SIZE;
  uint64_t buf = frame_alloc_contig((int)pages);
  if (!buf) return 0;
  if (fat16_read_direct_pos(cluster, fsize, buf, (int)fsize, 0) != (int)fsize) {
    el_free_contig(buf, pages);
    return 0;
  }
  *pages_out = pages;
  return buf;
}

/* Resolve a FAT16 path to (start cluster, size) WITHOUT opening it: fat16_open
 * creates a file on a miss (and prints the path), which must never happen for a
 * name out of a binary's PT_INTERP.  Returns 0 on success. */
static int el_resolve_file(const char *path, uint16_t *cluster, uint32_t *size) {
  struct fat16_dir_entry e;
  uint32_t sector = 0, off = 0;
  if (!path || !path[0]) return -1;
  if (fat16_resolve_path(path, &e, &sector, &off) != 0) return -1;
  if (sector == 0) return -1;              /* synthetic root, not a file */
  if (e.attr & 0x10) return -1;            /* directory */
  if (e.file_size == 0) return -1;         /* empty: nothing to map */
  *cluster = e.start_cluster;
  *size = e.file_size;
  return 0;
}

/* GB-196: the Linux-dl ladder names glibc files by their real paths
 * (/lib64/ld-linux-x86-64.so.2, DT_NEEDED libc.so.6), but the FAT16 root is
 * flat and the M1 rung stages them under the 8.3 names the board names:
 * LD64.SO + LIBC6.SO.  This is a bounded, documented translation, not a
 * general path resolver: every name still gets a real lookup (as written,
 * then its basename), and a miss is reported by name. */
static const struct { const char *name; const char *staged; } el_compat_83[] = {
  {"ld-linux-x86-64.so.2", "LD64.SO"},
  {"ld-linux-aarch64.so.1","LD64.SO"},
  {"ld-linux.so.2",        "LD64.SO"},
  {"libc.so.6",            "LIBC6.SO"},
  {"libc.so",              "LIBC6.SO"},
};

static int el_streq_ci(const char *a, const char *b) {
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return 0;
    a++;
    b++;
  }
  return *a == 0 && *b == 0;
}

static void el_copy_name(char *dst, int cap, const char *src) {
  int i = 0;
  if (cap <= 0) return;
  while (src && src[i] && i < cap - 1) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

/* GB-082's lesson applied to the GB-196 report lines: one uart_puts for the
 * whole record, so a peer CPU's console write cannot fuse another record into
 * the middle of the PT_INTERP/DT_NEEDED line. */
static void el_msg2(const char *a, const char *b) {
  char buf[192];
  int n = 0;
  while (a && *a && n < (int)sizeof buf - 1) buf[n++] = *a++;
  while (b && *b && n < (int)sizeof buf - 1) buf[n++] = *b++;
  buf[n++] = '\n';
  buf[n] = '\0';
  uart_puts(buf);
}

static void el_msg3(const char *a, const char *b, const char *c) {
  char buf[192];
  int n = 0;
  while (a && *a && n < (int)sizeof buf - 1) buf[n++] = *a++;
  while (b && *b && n < (int)sizeof buf - 1) buf[n++] = *b++;
  while (c && *c && n < (int)sizeof buf - 1) buf[n++] = *c++;
  buf[n++] = '\n';
  buf[n] = '\0';
  uart_puts(buf);
}

/* Resolve a PT_INTERP/DT_NEEDED name against the FAT16 root.  On success
 * returns 0, fills (cluster,size), and copies the name that actually resolved
 * (the staged 8.3 name when the alias table applied) into `staged`.  On a miss
 * returns -1 and leaves the best human name in `staged` for the message. */
static int el_compat_resolve(const char *name, uint16_t *cluster, uint32_t *size,
                             char *staged, int cap) {
  char base[64];
  const char *b = name;
  for (const char *p = name; p && *p; p++)
    if (*p == '/') b = p + 1;
  el_copy_name(base, sizeof base, b);
  if (el_resolve_file(name, cluster, size) == 0) {
    el_copy_name(staged, cap, name);
    return 0;
  }
  if (base[0] && el_resolve_file(base, cluster, size) == 0) {
    el_copy_name(staged, cap, base);
    return 0;
  }
  for (unsigned i = 0; i < sizeof el_compat_83 / sizeof el_compat_83[0]; i++) {
    if (el_streq_ci(base, el_compat_83[i].name)) {
      el_copy_name(staged, cap, el_compat_83[i].staged);
      return el_resolve_file(el_compat_83[i].staged, cluster, size) == 0 ? 0 : -1;
    }
  }
  el_copy_name(staged, cap, base[0] ? base : name);
  return -1;
}

/* Map a vaddr range of an image to its file offset through the PT_LOAD that
 * carries it.  0 on success. */
static int el_vaddr_to_offset(const struct elf_image *img, uint64_t va,
                              uint64_t need, uint64_t *off) {
  for (uint32_t i = 0; i < img->nsegs; i++) {
    const struct elf_segment *s = &img->segs[i];
    if (va < s->vaddr) continue;
    uint64_t d = va - s->vaddr;
    if (d > s->filesz || need > s->filesz - d) continue;
    *off = s->offset + d;
    return 0;
  }
  return -1;
}

/* GB-199's DT_NEEDED walkers (el_dyn_view / el_dyn_next_needed / el_closure_seen)
 * went with el_map_closure: on this tree the entered ld.so maps the closure. */

/* GB-199's DT_NEEDED walkers (el_dyn_view / el_dyn_next_needed /
 * el_closure_seen) went with el_map_closure(): on this tree the entered ld.so
 * maps the dependency closure itself. */

/* Map one plan region [va, va+len) with `prot`: allocate one zeroed frame per
 * 4 KiB page, copy that page's span of `stage` (the laid-out image) into it,
 * and install it with vm_map_page (which takes vm_lock itself).  The region
 * was already vm_region_insert()ed.  Runs during load, before the process is
 * runnable, so there is no peer faulting on this AS yet — a plain install is
 * safe.  Returns 0 or -ENOMEM. */
static int el_map_region(struct addr_space *as, uint64_t va, uint64_t len,
                         uint16_t prot, uint16_t kind, const uint8_t *stage) {
  uint64_t pages = (len + FRAME_SIZE - 1) / FRAME_SIZE;
  for (uint64_t i = 0; i < pages; i++) {
    uint64_t a = va + i * FRAME_SIZE;
    uint64_t fr = frame_alloc();
    if (!fr)
      return -ENOMEM;
    /* Fill before mapping (no lock needed: this frame is private). */
    uint8_t *fp = (uint8_t *)phys_to_virt(fr); /* the direct map */
    uint64_t base_off = a - va;  /* byte offset of this page in the region */
    uint64_t take = FRAME_SIZE;
    if (base_off + take > len)
      take = len - base_off;
    el_copy(fp, stage + base_off, take);
    if (take < FRAME_SIZE)
      el_zero(fp + take, FRAME_SIZE - take);
    __builtin___clear_cache((char *)phys_to_virt(fr), (char *)phys_to_virt(fr) + FRAME_SIZE);
    if (vm_map_page(as, a, fr, prot, kind) != 0) {
      frame_free(fr);
      return -ENOMEM;
    }
    /* M6/L63: provenance.  This path stages the image with ONE full-file
       read that must match the file's size exactly (el_read_file), then
       copies pages out of that stage: `verified` means the page's bytes
       came from a read the loader count-checked, not a zero fill. */
    vm_pub_note(as, a, base_off, prot, 1, VM_PUB_FILE, fr, 1, VM_PW_ELF);
  }
  return 0;
}

/* Insert + map one whole plan at `base` with `kind` (VMK_IMG for the program,
 * VMK_LIB for the interpreter).  Regions keep their per-page unioned p_flags. */
static int el_map_stage(struct addr_space *as, uint64_t base,
                        const struct elf_plan *plan, const uint8_t *stage,
                        uint16_t kind) {
  for (uint32_t i = 0; i < plan->nreg; i++) {
    const struct elf_plan_region *r = &plan->regs[i];
    uint64_t va = base + r->off;
    uint16_t prot = elf_pf_to_vmprot(r->flags);
    /* The design demands real protections, never one big RWX region. */
    if (vm_region_insert(as, va, r->len, prot, kind, VM_MAP_PRIVATE, 0, 0) != 0) {
      uart_puts("elf loader: region insert failed\n");
      return -EINVAL;
    }
    int mrc = el_map_region(as, va, r->len, prot, kind, stage + r->off);
    if (mrc != 0)
      return mrc;
  }
  return 0;
}

/* The loader applies every R_*_RELATIVE itself, so the image must not re-apply
 * them: zero DT_RELASZ/DT_RELACOUNT in the STAGED dynamic section before it is
 * mapped.  Measured on a real musl static-PIE (GB-013): its startup derives a
 * zero load bias and indexes DT_RELA at its LINK-TIME address, faulting at
 * VA=0x210 before main().  There is genuinely nothing left to relocate, so an
 * empty table is the correct answer for a program that insists on walking one.
 * Byte-wise and bounded; applies to images the loader relocated (and to the
 * interpreter, whose contract is the same: the kernel relocates it). */
static void el_clear_reloc_counts(const struct elf_image *img, uint8_t *stage,
                                  uint64_t span) {
  if (img->dyn_vaddr == 0) return;
  if (img->dyn_vaddr < img->vaddr_base) return;
  uint64_t off = img->dyn_vaddr - img->vaddr_base;
  if (off > span || img->dyn_size > span - off) return;
  uint8_t *d = stage + off;
  if (img->is_32) {
    if (img->dyn_size < 8) return;
    for (uint64_t o = 0; o + 8 <= img->dyn_size; o += 8) {
      uint32_t tag = rd32(d + o);
      if (tag == 0) break;
      if (tag == 18 || tag == 0x6ffffffau) /* DT_RELSZ / DT_RELCOUNT */
        wr32(d + o + 4, 0);
    }
    return;
  }
  if (img->dyn_size < 16) return;
  for (uint64_t o = 0; o + 16 <= img->dyn_size; o += 16) {
    uint64_t tag = rd64(d + o);
    if (tag == 0) break;                       /* DT_NULL */
    if (tag == 8 || tag == 0x6ffffff9ULL)      /* DT_RELASZ / DT_RELACOUNT */
      wr64(d + o + 8, 0);
  }
}

/* Lay an image out as a contiguous, zeroed stage of frames (segment bytes at
 * vaddr_base-relative offsets, page holes untouched) and apply its RELATIVE
 * relocations for `base`.  On success *stage_out holds exactly what will be
 * mapped and belongs to the caller.  Returns 0 / -ENOMEM / -ENOEXEC. */
/* apply_reloc: 0 = map the bytes as the file has them (an interpreted
 * executable, a Linux ld.so); 1 = the kernel's RELATIVE pass (static-PIE);
 * 2 = the same on the Linux track with R_X86_64_IRELATIVE left to the program
 * (cp/exec: a glibc -static-pie; see elf_apply_relocations_ex). */
static int el_stage_build(const struct elf_image *img, const struct elf_plan *plan,
                          const uint8_t *file, uint64_t flen, uint64_t base,
                          const char *what, int apply_reloc,
                          uint8_t **stage_out, uint64_t *pages_out) {
  uint64_t span = plan->span;
  uint64_t pages = (span + FRAME_SIZE - 1) / FRAME_SIZE;
  uint64_t stage = frame_alloc_contig((int)pages);
  if (!stage)
    return -ENOMEM;
  el_zero((uint8_t *)phys_to_virt(stage), span);
  int rc = elf_copy_into(img, file, flen, (uint8_t *)phys_to_virt(stage), span);
  if (rc != ELF_OK) {
    uart_puts(what);
    uart_puts(": ");
    uart_puts(elf_strerror(rc));
    uart_puts("\n");
    el_free_contig(stage, pages);
    return -ENOEXEC;
  }
  /* M0 (docs/shared-libs.md §1): an INTERPRETED executable is relocated by its
     interpreter, not by the kernel.  Its DT_RELA holds symbol-bearing entries
     (GLOB_DAT/JUMP_SLOT) that only the interpreter can resolve, so applying the
     table here fails with ELF_ERR_RELOC on the first such entry — measured on
     the first pilot boot.  The table must also stay intact (no RELASZ zeroing),
     because the interpreter walks it.  The interpreter ITSELF is static-PIE and
     still takes the kernel's RELATIVE pass. */
  if (apply_reloc) {
    uint32_t ndefer = 0;
    rc = elf_apply_relocations_ex(img, (uint8_t *)phys_to_virt(stage), span, base,
                                  apply_reloc == 2 ? ELF_RELOC_DEFER_IRELATIVE : 0,
                                  &ndefer);
    if (rc != ELF_OK) {
      uart_puts(what);
      uart_puts(": relocations: ");
      uart_puts(elf_strerror(rc));
      uart_puts("\n");
      el_free_contig(stage, pages);
      return -ENOEXEC;
    }
    /* cp/exec: an image with IRELATIVE entries relocates itself (glibc's
       _dl_relocate_static_pie walks DT_RELA, exactly as on Linux where the
       kernel applies nothing): its table must stay intact or the IFUNC slots
       stay zero -- measured, __libc_setup_tls called .got.plt 0xce278 == 0.
       Its RELATIVE entries were applied above as well; re-applying a RELA
       RELATIVE stores the same value. */
    if (ndefer == 0) {
      el_clear_reloc_counts(img, (uint8_t *)phys_to_virt(stage), span);
    } else {
      static int ndefer_rows;
      if (ndefer_rows < 8) {
        ndefer_rows++;
        el_msg2(what, img->is_32
                          ? ": R_386_IRELATIVE/DT_RELR left to user startup; DT_REL kept"
                          : ": R_X86_64_IRELATIVE left to the image's own startup; DT_RELA kept");
      }
    }
  }
  *stage_out = (uint8_t *)phys_to_virt(stage);
  *pages_out = pages;
  return 0;
}

/* Runtime VA of an image's program-header table, for hb_start.phdr and the
 * compat auxv's AT_PHDR.  For a PIE the phdrs live inside the first PT_LOAD,
 * so the address is base + (seg0.vaddr - vaddr_base) + (e_phoff - seg0.offset). */
static uint64_t el_phdr_va(const struct elf_image *img, uint64_t base) {
  uint64_t pa = base;
  if (img->nsegs > 0 && img->phoff >= img->segs[0].offset)
    pa = base + (img->segs[0].vaddr - img->vaddr_base) +
         (img->phoff - img->segs[0].offset);
  return pa;
}

/* Base for an image inside the 128 MiB IMAGE slot.  USER_IMG_BASE for every
 * normal static-PIE (vaddr_base == 0, byte-identical to GB-013); otherwise the
 * residue that keeps (base - vaddr_base) 2 MiB aligned (see EL_IMG_ALIGN). */
static uint64_t el_choose_base(const struct elf_image *img) {
  return USER_IMG_BASE + (img->vaddr_base & (EL_IMG_ALIGN - 1));
}

/* Wave 2 IA-32e: choose < 4 GiB base for a 32-bit ELF avoiding kernel hole
 * [KIMG_BASE, CP_KHOLE_HI) and leaving [0xF7000000, 0xFFFF0000) for ld.so + stack. */
#ifdef __x86_64__
static uint64_t el_choose_base_32(const struct elf_image *img, uint64_t span) {
  if (!img->is_pie) {
    uint64_t b = img->vaddr_base;
    if (b < 0x10000ULL || b + span < b || b + span > 0xFF000000ULL)
      return 0;
    if (b < CP_KHOLE_HI && b + span > KIMG_BASE)
      return 0;
    return b;
  }
  uint64_t align_off = img->vaddr_base & (EL_IMG_ALIGN - 1);
  uint64_t lo = 0x08000000ULL + align_off;
  if (span > 0 && lo + span <= KIMG_BASE)
    return lo;
  uint64_t hi = CP_KHOLE_HI + align_off;
  if (span > 0 && hi + span <= 0xF7000000ULL)
    return hi;
  return 0;
}

static uint64_t el_lib_slot_find_32(struct addr_space *as, uint64_t span) {
  if (span == 0 || span > (0xFF000000ULL - 0xF7000000ULL))
    return 0;
  uint64_t aspan = (span + 0xFFFFULL) & ~0xFFFFULL;
  for (uint64_t cand = 0xFF000000ULL - aspan; cand >= 0xF7000000ULL;
       cand -= 0x10000ULL) {
    int free_slot = 1;
    for (int i = 0; i < as->nr; i++) {
      uint64_t rb = as->regions[i].base;
      uint64_t re = rb + as->regions[i].len;
      if (rb < cand + span && cand < re) {
        free_slot = 0;
        break;
      }
    }
    if (free_slot) return cand;
    if (cand == 0xF7000000ULL) break;
  }
  return 0;
}
#else
static uint64_t el_choose_base_32(const struct elf_image *img, uint64_t span) {
  (void)img;
  (void)span;
  return 0;
}

static uint64_t el_lib_slot_find_32(struct addr_space *as, uint64_t span) {
  (void)as;
  (void)span;
  return 0;
}
#endif

/* First-fit USER_LIB slot for a `span`-byte image (docs/shared-libs.md §2:
 * USER_LIB_MAX slots of USER_LIB_SLOT_SIZE from USER_LIB_BASE).  Returns the
 * slot base, or 0 when the library band is full.  Reads the region list
 * directly: the loader runs before the process is runnable and no peer maps
 * into this AS yet (same timing argument as el_map_region). */
static uint64_t el_lib_slot_find(struct addr_space *as, uint64_t span) {
  if (span == 0 || span > USER_LIB_SLOT_SIZE) return 0;
  for (uint32_t n = 0; n < USER_LIB_MAX; n++) {
    uint64_t cand = ELF_USER_LIB_BASE + (uint64_t)n * USER_LIB_SLOT_SIZE;
    if (cand + span > ELF_USER_LIB_BASE + USER_LIB_SIZE) break;
    int free_slot = 1;
    for (int i = 0; i < as->nr; i++) {
      uint64_t rb = as->regions[i].base;
      uint64_t re = rb + as->regions[i].len;
      if (rb < cand + span && cand < re) {
        free_slot = 0;
        break;
      }
    }
    if (free_slot) return cand;
  }
  return 0;
}

/* Map the one-page startup block at USER_START_BASE.  The struct is written
 * into the private frame BEFORE it is installed, so the page is read-only to
 * the user from its first visible instant — no writable window, no mprotect
 * dance, and vm_kwrite (which correctly refuses a read-only page) is not in the
 * path at all.  Returns 0 / -ENOMEM / -EINVAL. */
static int el_map_start_page(struct addr_space *as, const struct hb_start *s) {
  uint64_t fr = frame_alloc();
  if (!fr)
    return -ENOMEM;
  uint8_t *fp = (uint8_t *)phys_to_virt(fr);
  el_zero(fp, FRAME_SIZE);
  const uint8_t *src = (const uint8_t *)s;
  for (uint32_t i = 0; i < (uint32_t)sizeof(struct hb_start); i++)
    fp[i] = src[i];
  __builtin___clear_cache((char *)phys_to_virt(fr), (char *)phys_to_virt(fr) + FRAME_SIZE);
  if (vm_region_insert(as, ELF_USER_START_BASE, USER_START_SIZE, VM_PROT_READ,
                       VMK_ANON, VM_MAP_PRIVATE, 0, 0) != 0) {
    uart_puts("elf loader: start page region insert failed\n");
    frame_free(fr);
    return -EINVAL;
  }
  if (vm_map_page(as, ELF_USER_START_BASE, fr, VM_PROT_READ, VMK_ANON) != 0) {
    uart_puts("elf loader: start page map failed\n");
    frame_free(fr);
    return -ENOMEM;
  }
  return 0;
}

/* User stack pointer a NATIVE program starts with.  x86_64 keeps the SysV
 * shape the flat loader has always used (one phantom return-address slot, so
 * RSP % 16 == 8 at the first instruction); aarch64 has no such rule and uses
 * the plain top.  The startup block reports the same value the process gets, so
 * LDHOBBY.SO sees one story. */
static uint64_t el_native_sp(void) {
#if defined(__x86_64__)
  return USER_MAIN_STK_TOP_V2 - 8;
#else
  return USER_MAIN_STK_TOP_V2;
#endif
}

/* Parse the executable and apply every refusal that does not need the
 * interpreter's bytes.  Prints the reason (the compat track's message is the
 * same string it always printed) and fills info->parse_rc. */
static int el_admit_exe(const struct addr_space *as, const uint8_t *exe,
                        uint64_t exe_len, uint32_t flags,
                        struct elf_image *eimg, struct elf_load_info *info) {
  /* The parse flags are the TRACK's policy: the native track and the Linux
     track's explicit COMPAT_INTERP mode both let elf_parse_ex capture
     PT_INTERP; a plain compat call (flags == 0) does not, which is the GB-013
     refusal contract.  (Upstream's refactor passed pflags to this helper; the
     policy below needs the track bits too, so the computation lives here
     again -- callers keep passing `flags`.) */
  uint32_t pflags = (flags & (ELF_LOAD_NATIVE | ELF_LOAD_COMPAT_INTERP))
                        ? ELF_PARSE_ALLOW_INTERP
                        : 0;
#ifdef __x86_64__
  if (((flags & ELF_LOAD_COMPAT_INTERP) && as && as->layout == VM_LAYOUT_COMPAT) ||
      (flags & ELF_LOAD_ALLOW_32)) {
    pflags |= ELF_PARSE_ALLOW_32;
  }
#endif
  int prc = elf_parse_ex((const void *)exe, exe_len, eimg, pflags);
  info->parse_rc = prc;
  if (prc != ELF_OK) {
    uart_puts("elf loader: ");
    uart_puts(elf_strerror(prc));
    uart_puts("\n");
    return -ENOEXEC;
  }
#ifdef __x86_64__
  if (eimg->is_32) {
    if (!as || as->layout != VM_LAYOUT_COMPAT || (flags & ELF_LOAD_NATIVE)) {
      uart_puts("elf loader: ELF32 requires x86_64 compat layout\n");
      return -ENOEXEC;
    }
    if (!eimg->is_pie &&
        (eimg->vaddr_base < 0x10000ULL || eimg->vaddr_end > 0xFF000000ULL ||
         (eimg->vaddr_base < CP_KHOLE_HI && eimg->vaddr_end > KIMG_BASE))) {
      uart_puts("elf loader: ELF32 ET_EXEC outside valid <4 GiB user window\n");
      return -ENOEXEC;
    }
  }
#endif
  /* Decisive refusals per docs/elf-loader.md §1: a fixed-address ET_EXEC cannot
     be mapped under the v2 window.  Message unchanged from GB-013. */
  /* P1 (D12): a compat address space maps a fixed-address ET_EXEC at its
     link address (the Wine preloader is one); the native layout still
     cannot. */
  if (eimg->needs_low_window &&
      !((flags & ELF_LOAD_COMPAT_INTERP) && as->layout == VM_LAYOUT_COMPAT &&
        vm_range_is_user(as, eimg->vaddr_base,
                         eimg->vaddr_end - eimg->vaddr_base))) {
    uart_puts("elf loader: ET_EXEC linked below the user window; a -static-pie "
              "build is required (docs/elf-loader.md §1)\n");
    return -ENOEXEC;
  }
  /* PT_INTERP policy.  The native track knows exactly one interpreter
     (/LDHOBBY.SO, docs/shared-libs.md §2); a compat binary that slipped onto
     it keeps that refusal, same ELF_ERR_INTERP and message, with the path
     added.  The Linux track (ELF_LOAD_COMPAT_INTERP) accepts any absolute
     interpreter path: glibc's ld.so is a real elf_parse-able ET_DYN and the
     kernel's only job is to map it and jump to its e_entry
     (docs/rw-ldso-design.md).  flags == 0 -- the historical compat call --
     still refuses, so the GB-013 contract is unchanged.  Upstream's GB-196
     capture mode only NAMED the interpreter and then refused it; on this
     tree the compat track enters it (see elf_loader_load_image), so the
     capture arm is gone and COMPAT_INTERP is the flag that says so. */
  if (eimg->has_interp && !(flags & ELF_LOAD_COMPAT_INTERP) &&
      !elf_interp_is_native(eimg->interp, eimg->interp_len)) {
    uart_puts("elf loader: ");
    uart_puts(elf_strerror(ELF_ERR_INTERP));
    uart_puts(" (interpreter '");
    uart_puts(eimg->interp);
    uart_puts("' is not the native /LDHOBBY.SO)\n");
    info->parse_rc = ELF_ERR_INTERP;
    return -ENOEXEC;
  }
  return 0;
}

/* Parse the interpreter image: it may not itself carry an interpreter (no
 * nested dynamic linking in v1), and it must not be a fixed-address ET_EXEC. */
static int el_admit_interp(const uint8_t *ib, uint64_t ilen, int allow32,
                           struct elf_image *iimg, struct elf_load_info *info) {
  int irc = elf_parse_ex((const void *)ib, ilen, iimg,
                         allow32 ? ELF_PARSE_ALLOW_32 : 0u);
  info->parse_rc = irc;
  if (irc != ELF_OK) {
    uart_puts("elf loader: interpreter: ");
    uart_puts(elf_strerror(irc));
    uart_puts("\n");
    return -ENOEXEC;
  }
  if ((int)iimg->is_32 != allow32) {
    uart_puts("elf loader: interpreter ABI class mismatch\n");
    return -ENOEXEC;
  }
  if (iimg->needs_low_window) {
    uart_puts("elf loader: interpreter is an ET_EXEC below the user window\n");
    return -ENOEXEC;
  }
  return 0;
}

/* The mapping half: executable (+ optional interpreter) -> address space.
 * Every failure frees the stages it allocated; mapped pages are the caller's
 * address space and go away with vm_as_teardown, exactly as before. */
static int el_map_pair(struct addr_space *as, const uint8_t *exe, uint64_t exe_len,
                       const struct elf_image *eimg, const uint8_t *ib,
                       uint64_t ilen, const struct elf_image *iimg,
                       uint32_t flags, struct elf_load_info *info) {
  int rc = -ENOEXEC;
  uint8_t *stage = 0, *istage = 0;
  uint64_t stage_pages = 0, istage_pages = 0;
  uint64_t interp_base = 0;
  uint64_t exe_entry = 0, entry = 0;
  int native = (flags & ELF_LOAD_NATIVE) ? 1 : 0;

  /* --- executable: plan, bounds, stage, map ----------------------------- */
  struct elf_plan eplan;
  int plc = elf_build_plan(eimg, &eplan);
  if (plc != ELF_OK || eplan.nreg == 0) {
    if (plc != ELF_OK) info->parse_rc = plc;
    return -ENOEXEC;
  }
  uint64_t base = 0;
  int at_link = 0;
  if (eimg->is_32) {
    as->va_lo = 0x10000ULL;
    as->va_hi = 0xFFFF0000ULL;
    base = el_choose_base_32(eimg, eplan.span);
    if (!base) {
      uart_puts("elf loader: ELF32 image does not fit <4 GiB user window\n");
      return -ENOSPC;
    }
    at_link = !eimg->is_pie;
  } else {
    base = el_choose_base(eimg);
    /* P1 (D12): an ET_EXEC in a compat AS runs at its link address. */
    at_link = !eimg->is_pie && as->layout == VM_LAYOUT_COMPAT &&
              vm_range_is_user(as, eimg->vaddr_base, eplan.span);
    if (at_link)
      base = eimg->vaddr_base;
    if (!at_link &&
        (eplan.span > USER_IMG_SIZE || base + eplan.span > USER_HEAP_BASE_V2)) {
      uart_puts("elf loader: image span overlaps the heap slot\n");
      return -ENOSPC;
    }
    /* An INTERPRETED image must stay out of the DSO band as well: the
       interpreter is placed there, and so is every DSO a real ld.so maps for
       the program.  Without this an image between 128 MiB and 1 GiB would be
       accepted and then collide with the library slots. */
    if (iimg && !at_link && base + eplan.span > ELF_USER_LIB_BASE) {
      uart_puts("elf loader: image span overlaps the DSO band\n");
      return -ENOSPC;
    }
  }
  rc = el_stage_build(eimg, &eplan, exe, exe_len, base, "elf loader",
                      iimg ? 0 : ((flags & ELF_LOAD_COMPAT_INTERP) && !native ? 2 : 1),
                      &stage, &stage_pages);
  if (rc != 0) goto done;
  exe_entry = base + (eimg->entry - eimg->vaddr_base);
  rc = el_map_stage(as, base, &eplan, stage, VMK_IMG);
  if (rc != 0) goto done;

  /* --- interpreter: first free USER_LIB slot, its own flags/relocations -- */
  entry = exe_entry;
  if (iimg) {
    struct elf_plan iplan;
    int ipl = elf_build_plan(iimg, &iplan);
    if (ipl != ELF_OK || iplan.nreg == 0) {
      info->parse_rc = ipl;
      rc = -ENOEXEC;
      goto done;
    }
    if (iplan.span == 0 || iplan.span > USER_LIB_SLOT_SIZE) {
      uart_puts("elf loader: interpreter does not fit one USER_LIB slot\n");
      rc = -ENOSPC;
      goto done;
    }
    interp_base = eimg->is_32 ? el_lib_slot_find_32(as, iplan.span)
                              : el_lib_slot_find(as, iplan.span);
    if (!interp_base) {
      uart_puts("elf loader: no free USER_LIB slot for the interpreter\n");
      rc = -ENOSPC;
      goto done;
    }
    /* Relocation policy: the NATIVE interpreter (LDHOBBY.SO) is a static-PIE
     * whose contract is "the kernel applies R_*_RELATIVE and zeroes
     * DT_RELASZ".  A LINUX interpreter is the opposite: glibc's ld.so
     * self-relocates in _dl_start using DT_RELA/DT_RELASZ from its own
     * dynamic section and computes its load bias from its PC.  Applying or
     * clearing that table would corrupt it before its first instruction, so
     * on the compat track the bytes are mapped exactly as the file has them
     * (`native` == 0 -> no relocation pass), which is also what Linux's
     * ELF loader does for the interpreter. */
    rc = el_stage_build(iimg, &iplan, ib, ilen, interp_base,
                        "elf loader: interpreter", native, &istage,
                        &istage_pages);
    if (rc != 0) goto done;
    rc = el_map_stage(as, interp_base, &iplan, istage, VMK_LIB);
    if (rc != 0) goto done;
    entry = interp_base + (iimg->entry - iimg->vaddr_base);
  }

  /* --- startup block (native track only) -------------------------------- */
  if (native) {
    struct hb_start hs;
    el_zero((uint8_t *)&hs, sizeof hs);
    if (iimg) {
      hs.magic = HB_START_MAGIC;
      hs.abi = HB_START_ABI;
      hs.base = base;
      hs.entry = exe_entry;                 /* the EXECUTABLE's entry */
      hs.phdr = el_phdr_va(eimg, base);
      hs.phnum = eimg->phnum;
      hs.phent = eimg->phent;
      hs.interp_base = interp_base;
      hs.sp = el_native_sp();
    } /* else: magic == 0, the documented "not interpreted" answer */
    rc = el_map_start_page(as, &hs);
    if (rc != 0) goto done;
  }

  info->base = base;
  info->exe_end = base + eplan.span;
  info->entry = entry;
  info->exe_entry = exe_entry;
  info->phdr = el_phdr_va(eimg, base);
  info->phnum = eimg->phnum;
  info->phent = eimg->phent;
  info->interp_base = interp_base;
  info->interpreted = iimg ? 1 : 0;
  info->native = native;
  info->is_32 = eimg->is_32 ? 1 : 0;
  info->sp = el_native_sp();
  rc = 0;

done:
  if (stage) el_free_contig(virt_to_phys(stage), stage_pages);
  if (istage) el_free_contig(virt_to_phys(istage), istage_pages);
  return rc;
}

/* Map an executable (and, when it names the native interpreter, an already
 * loaded interpreter image) that are both in kernel memory.  Split out from
 * elf_loader_load so the ELF unit suite can drive the real mapper — plan,
 * regions, p_flags, relocations, USER_LIB placement, startup block — with
 * synthetic images, on both arches, without a filesystem.
 *
 * `flags`: ELF_LOAD_NATIVE honours PT_INTERP + writes the startup block;
 * ELF_LOAD_COMPAT_INTERP honours a Linux interpreter (mapped, not relocated);
 * 0 is the historical compat (Linux-ABI) track, which refuses PT_INTERP. */
int elf_loader_map_buffers(struct addr_space *as, const uint8_t *exe,
                           uint64_t exe_len, const uint8_t *interp,
                           uint64_t interp_len, uint32_t flags,
                           struct elf_load_info *info) {
  if (!as || !info || !exe || exe_len == 0) return -ENOEXEC;
  el_zero((uint8_t *)info, sizeof *info);
  struct elf_image eimg, iimg;
  int rc = el_admit_exe(as, exe, exe_len, flags, &eimg, info);
  if (rc != 0) return rc;
  if (eimg.has_interp) {
    if (!interp || interp_len == 0) {
      uart_puts("elf loader: image needs its interpreter image\n");
      return -ENOEXEC;
    }
    rc = el_admit_interp(interp, interp_len, eimg.is_32 ? 1 : 0, &iimg, info);
    if (rc != 0) return rc;
    return el_map_pair(as, exe, exe_len, &eimg, interp, interp_len, &iimg,
                       flags, info);
  }
  return el_map_pair(as, exe, exe_len, &eimg, 0, 0, 0, flags, info);
}

/* Read `n` bytes at `off` from `obj` into kernel buffer `dst` (used only for
 * the single partial tail BSS page of a PT_LOAD where filesz < memsz). */
static int el_obj_read_tail(struct vm_object *obj, uint64_t off, uint8_t *dst,
                            uint64_t n) {
  if (n == 0) return 0;
  if (obj->pc_slot >= 0) {
    int64_t r = pcache_read(obj, off, dst, n);
    return r == (int64_t)n ? 0 : -EIO;
  }
  uint64_t done = 0;
  while (done < n) {
    uint64_t cur = off + done;
    uint64_t p_off = cur & ~(uint64_t)(FRAME_SIZE - 1);
    uint64_t in_pg = cur & (uint64_t)(FRAME_SIZE - 1);
    uint64_t take = FRAME_SIZE - in_pg;
    if (take > n - done) take = n - done;
    uint64_t fr = vm_object_peek(obj, p_off);
    if (fr) {
      el_copy(dst + done, (const uint8_t *)phys_to_virt(fr) + in_pg, take);
    } else {
      el_zero(dst + done, take);
    }
    done += take;
  }
  return 0;
}

int elf_loader_map_object(struct addr_space *as, struct vm_object *exe_obj,
                          uint64_t exe_len, const struct elf_image *eimg,
                          const uint8_t *interp, uint64_t interp_len,
                          uint32_t flags, struct elf_load_info *info) {
  if (!as || !info || !exe_obj || exe_len == 0 || !eimg) return -ENOEXEC;
  if (as->layout != VM_LAYOUT_COMPAT || !(flags & ELF_LOAD_COMPAT_INTERP) ||
      (flags & ELF_LOAD_NATIVE))
    return -ENOEXEC;
  if (!eimg->has_interp || !interp || interp_len == 0) return -ENOEXEC;

  el_zero((uint8_t *)info, sizeof *info);
  info->parse_rc = ELF_OK;

  if (eimg->needs_low_window &&
      !vm_range_is_user(as, eimg->vaddr_base, eimg->vaddr_end - eimg->vaddr_base))
    return -ENOEXEC;

  for (uint32_t i = 0; i < eimg->nsegs; i++) {
    const struct elf_segment *s = &eimg->segs[i];
    if (s->memsz == 0) continue;
    if ((s->vaddr & 0xFFFULL) != (s->offset & 0xFFFULL)) return -ENOEXEC;
    if (s->offset > exe_len || s->filesz > exe_len - s->offset) return -ENOEXEC;
  }

  if (eimg->is_32) {
    as->va_lo = 0x10000ULL;
    as->va_hi = 0xFFFF0000ULL;
  }

  struct elf_image iimg;
  int rc = el_admit_interp(interp, interp_len, eimg->is_32 ? 1 : 0, &iimg, info);
  if (rc != 0) return rc;

  struct elf_plan eplan;
  int plc = elf_build_plan(eimg, &eplan);
  if (plc != ELF_OK || eplan.nreg == 0) {
    if (plc != ELF_OK) info->parse_rc = plc;
    return -ENOEXEC;
  }

  uint64_t base = 0;
  if (eimg->is_32) {
    base = el_choose_base_32(eimg, eplan.span);
    if (!base) return -ENOSPC;
  } else {
    int at_link = !eimg->is_pie &&
                  vm_range_is_user(as, eimg->vaddr_base, eplan.span);
    if (at_link) {
      base = eimg->vaddr_base;
    } else if (eimg->is_pie) {
      uint64_t cand = el_choose_base(eimg);
      if (eplan.span <= USER_IMG_SIZE && cand + eplan.span <= ELF_USER_LIB_BASE) {
        base = cand;
      } else if (eplan.span <= CP_LARGE_PIE_MAX) {
        base = CP_LARGE_PIE_BASE + (eimg->vaddr_base & (EL_IMG_ALIGN - 1));
        if (!vm_range_is_user(as, base, eplan.span)) return -ENOSPC;
      } else {
        uart_puts("elf loader: PIE span exceeds CP_LARGE_PIE_MAX\n");
        return -ENOSPC;
      }
    } else {
      return -ENOEXEC;
    }
  }

  /* Map each PT_LOAD demand-paged against exe_obj, splitting any partial
   * initialized/BSS tail page into one zero-padded private page and mapping
   * remaining pure BSS pages as demand-zero anonymous regions. */
  for (uint32_t i = 0; i < eimg->nsegs; i++) {
    const struct elf_segment *s = &eimg->segs[i];
    if (s->memsz == 0) continue;
    uint64_t v_lo = elf_page_down(s->vaddr);
    uint64_t f_lo = elf_page_down(s->offset);
    uint64_t v_file_end = s->vaddr + s->filesz;
    uint64_t v_file_hi = (s->filesz > 0) ? elf_page_up(v_file_end) : v_lo;
    uint64_t v_mem_hi = elf_page_up(s->vaddr + s->memsz);
    uint16_t prot = elf_pf_to_vmprot(s->flags);

    int has_partial_bss =
        (s->filesz > 0 && s->memsz > s->filesz && (v_file_end & 0xFFFULL) != 0);
    uint64_t full_file_end = has_partial_bss ? elf_page_down(v_file_end) : v_file_hi;

    if (full_file_end > v_lo) {
      uint64_t rva = base + (v_lo - eimg->vaddr_base);
      if (vm_region_insert(as, rva, full_file_end - v_lo, prot, VMK_IMG,
                           VM_MAP_PRIVATE, exe_obj, f_lo) != 0) {
        uart_puts("elf loader: demand file region insert failed\n");
        return -EINVAL;
      }
    }
    if (has_partial_bss) {
      uint64_t tail_va = base + (full_file_end - eimg->vaddr_base);
      uint64_t tail_foff = f_lo + (full_file_end - v_lo);
      uint64_t keep = v_file_end - full_file_end;
      if (vm_region_insert(as, tail_va, FRAME_SIZE, prot, VMK_IMG,
                           VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, 0, 0) != 0) {
        uart_puts("elf loader: demand tail region insert failed\n");
        return -EINVAL;
      }
      uint64_t fr = frame_alloc_zeroed();
      if (!fr) return -ENOMEM;
      rc = el_obj_read_tail(exe_obj, tail_foff, (uint8_t *)phys_to_virt(fr), keep);
      if (rc != 0) {
        frame_free(fr);
        return rc;
      }
      if (prot & VM_PROT_EXEC)
        __builtin___clear_cache((char *)phys_to_virt(fr),
                                (char *)phys_to_virt(fr) + FRAME_SIZE);
      if (vm_map_page(as, tail_va, fr, prot, VMK_IMG) != 0) {
        frame_free(fr);
        return -ENOMEM;
      }
    }
    if (v_mem_hi > v_file_hi) {
      uint64_t bss_va = base + (v_file_hi - eimg->vaddr_base);
      if (vm_region_insert(as, bss_va, v_mem_hi - v_file_hi, prot, VMK_IMG,
                           VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, 0, 0) != 0) {
        uart_puts("elf loader: demand bss region insert failed\n");
        return -EINVAL;
      }
    }
  }

  /* Map the dynamic interpreter (ld.so) into a USER_LIB slot (unrelocated). */
  struct elf_plan iplan;
  int ipl = elf_build_plan(&iimg, &iplan);
  if (ipl != ELF_OK || iplan.nreg == 0) {
    info->parse_rc = ipl;
    return -ENOEXEC;
  }
  if (iplan.span == 0 || iplan.span > USER_LIB_SLOT_SIZE) {
    uart_puts("elf loader: interpreter does not fit one USER_LIB slot\n");
    return -ENOSPC;
  }
  uint64_t interp_base = eimg->is_32 ? el_lib_slot_find_32(as, iplan.span)
                                   : el_lib_slot_find(as, iplan.span);
  if (!interp_base) {
    uart_puts("elf loader: no free USER_LIB slot for the interpreter\n");
    return -ENOSPC;
  }
  uint8_t *istage = 0;
  uint64_t istage_pages = 0;
  rc = el_stage_build(&iimg, &iplan, interp, interp_len, interp_base,
                      "elf loader: interpreter", 0, &istage, &istage_pages);
  if (rc != 0) return rc;
  rc = el_map_stage(as, interp_base, &iplan, istage, VMK_LIB);
  el_free_contig(virt_to_phys(istage), istage_pages);
  if (rc != 0) return rc;

  uint64_t exe_entry = base + (eimg->entry - eimg->vaddr_base);
  info->base = base;
  info->exe_end = base + eplan.span;
  info->entry = interp_base + (iimg.entry - iimg.vaddr_base);
  info->exe_entry = exe_entry;
  info->phdr = el_phdr_va(eimg, base);
  info->phnum = eimg->phnum;
  info->phent = eimg->phent;
  info->interp_base = interp_base;
  info->interpreted = 1;
  info->native = 0;
  info->is_32 = eimg->is_32 ? 1 : 0;
  info->sp = el_native_sp();
  return 0;
}

int elf_loader_read_interp(const char *interp, uint8_t **buf, uint64_t *len,
                           uint64_t *pages, char *staged, int cap,
                           int quiet_missing) {
  if (!interp || !buf || !len || !pages) return -ENOENT;
  if (staged && cap > 0) staged[0] = '\0';
  /* cp/ext2b: an interpreter path on the /EXT ext2 volume is read from there
   * first (a glibc ld.so staged with the program); every other name keeps the
   * FAT16 resolver below, alias table included. */
  {
    uint8_t *eb = 0;
    uint32_t esz = 0, epg = 0;
    int er = fs_read_ext2_file(interp, &eb, &esz, &epg,
                               (uint32_t)USER_LIB_SLOT_SIZE);
    if (er < 0) {
      uart_puts("elf loader: interpreter '");
      uart_puts(interp);
      uart_puts(er == -ENOEXEC ? "' on /EXT is empty or larger than one USER_LIB slot\n"
                               : "' on /EXT cannot be read\n");
      return er == -ENOEXEC ? -ENOSPC : er;
    }
    if (er == 1) {
      *buf = eb; /* frame run (fs_read_ext2_file) */
      *pages = epg;
      *len = esz;
      if (staged) el_copy_name(staged, cap, interp);
      return 0;
    }
  }
  /* Non-FAT16 root mounts (e.g., ext2 "/") resolve interpreters via VFS,
   * including the bounded compat 8.3 alias fallback if the full path misses. */
  {
    struct vfs_mount *root_mnt = vfs_resolve_mount("/", 0);
    if (root_mnt && root_mnt->type != VFS_FS_FAT16) {
      uint8_t *vb = 0;
      uint32_t vsz = 0, vpg = 0;
      char chosen[64];
      el_copy_name(chosen, sizeof chosen, interp);
      int vr = vfs_read_image(interp, &vb, &vsz, &vpg,
                              (uint32_t)USER_LIB_SLOT_SIZE);
      if (vr != 0) {
        const char *base = interp;
        for (const char *p = interp; *p; p++)
          if (*p == '/') base = p + 1;
        if (base[0] && base != interp) {
          char bpath[96];
#ifndef __x86_64__
          /* Debian 13 (Trixie) arm64 usr-merge layout: /lib/ld-linux-aarch64.so.1
             may live at /usr/lib/aarch64-linux-gnu/<base> or /lib/aarch64-linux-gnu/<base>. */
          static const char *const a64_pfx[] = {
            "/usr/lib/aarch64-linux-gnu/",
            "/lib/aarch64-linux-gnu/",
            "/",
          };
          for (unsigned pi = 0; vr != 0 && pi < 3; pi++) {
            int k = 0;
            const char *s = a64_pfx[pi];
            while (*s && k < (int)sizeof(bpath) - 1) bpath[k++] = *s++;
            el_copy_name(bpath + k, (int)sizeof(bpath) - k, base);
            vr = vfs_read_image(bpath, &vb, &vsz, &vpg,
                                (uint32_t)USER_LIB_SLOT_SIZE);
            if (vr == 0) el_copy_name(chosen, sizeof chosen, bpath);
          }
#else
          /* Debian 13 (Trixie) multiarch/usr-merge paths for x86_64 and i386
           * interpreters (/lib/ld-linux.so.2 -> /lib32/ or /lib/i386-linux-gnu/). */
          static const char *const x64_pfx[] = {
            "/lib/i386-linux-gnu/",
            "/usr/lib/i386-linux-gnu/",
            "/lib32/",
            "/usr/lib32/",
            "/lib/x86_64-linux-gnu/",
            "/usr/lib/x86_64-linux-gnu/",
            "/lib64/",
            "/",
          };
          for (unsigned pi = 0; vr != 0 && pi < 8; pi++) {
            int k = 0;
            const char *s = x64_pfx[pi];
            while (*s && k < (int)sizeof(bpath) - 1) bpath[k++] = *s++;
            el_copy_name(bpath + k, (int)sizeof(bpath) - k, base);
            vr = vfs_read_image(bpath, &vb, &vsz, &vpg,
                                (uint32_t)USER_LIB_SLOT_SIZE);
            if (vr == 0) el_copy_name(chosen, sizeof chosen, bpath);
          }
#endif
        }
        if (vr != 0) {
          for (unsigned i = 0;
               i < sizeof el_compat_83 / sizeof el_compat_83[0]; i++) {
            if (el_streq_ci(base, el_compat_83[i].name)) {
              char apath[32];
              apath[0] = '/';
              el_copy_name(apath + 1, (int)sizeof apath - 1,
                           el_compat_83[i].staged);
              vr = vfs_read_image(apath, &vb, &vsz, &vpg,
                                  (uint32_t)USER_LIB_SLOT_SIZE);
              if (vr == 0)
                el_copy_name(chosen, sizeof chosen, el_compat_83[i].staged);
              break;
            }
          }
        }
      }
      if (vr == 0) {
        *buf = vb;
        *pages = vpg;
        *len = vsz;
        if (staged) el_copy_name(staged, cap, chosen);
        return 0;
      }
      if (!quiet_missing)
        el_msg2("elf loader: first missing DSO ", chosen);
      uart_puts("elf loader: interpreter '");
      uart_puts(interp);
      uart_puts("' not found on root VFS\n");
      return (vr == -ENOSPC || vr == -ENOMEM) ? vr : -ENOENT;
    }
  }
  char tmp[64];
  char *st = (staged && cap > 0) ? staged : tmp;
  int stcap = (staged && cap > 0) ? cap : (int)sizeof tmp;
  uint16_t icl = 0;
  uint32_t isz = 0;
  if (el_compat_resolve(interp, &icl, &isz, st, stcap) != 0) {
    if (!quiet_missing)
      el_msg2("elf loader: first missing DSO ", st);
    uart_puts("elf loader: interpreter '");
    uart_puts(interp);
    uart_puts("' not found on the FAT16 root\n");
    return -ENOENT;
  }
  if (isz > USER_LIB_SLOT_SIZE) {
    uart_puts("elf loader: interpreter '");
    uart_puts(st);
    uart_puts("' is larger than one USER_LIB slot\n");
    return -ENOSPC;
  }
  uint64_t pg = 0;
  uint64_t b = el_read_file(icl, isz, &pg);
  if (!b)
    return -ENOMEM;
  *buf = (uint8_t *)phys_to_virt(b);
  *pages = pg;
  *len = isz;
  return 0;
}

/* Load an ELF image ALREADY IN KERNEL MEMORY into `as` per the load plan.
 * This is the entry point for a filesystem that is not FAT16 (the VFS/NFS
 * exec path): the caller holds the bytes, so no cluster is involved.  The
 * PT_INTERP image is still resolved from the FAT16 root — the native
 * dynamic contract's /LDHOBBY.SO is a boot-image file, not a game file.
 * On success fills *info and returns 0; negative errno on any refusal. */
int elf_loader_load_image(struct addr_space *as, const uint8_t *exe,
                          uint32_t fsize, uint32_t flags,
                          struct elf_load_info *info) {
  if (!as || !info) return -ENOEXEC;
  el_zero((uint8_t *)info, sizeof *info);
  info->parse_rc = ELF_OK;
  if (!exe || fsize == 0 || fsize > USER_IMG_SIZE)
    return -ENOEXEC;

  struct elf_image eimg;
  int rc = el_admit_exe(as, exe, fsize, flags, &eimg, info);
  if (rc != 0)
    return rc;

  /* Interpreter: resolved from the FAT16 root by the PT_INTERP path.  A miss is
   * a clear refusal, not a mysterious guest crash — the whole point of the
   * native dynamic contract is that the kernel says what it could not find.
   * el_compat_resolve (upstream GB-196) is the resolver: as written, then its
   * basename, then the bounded 8.3 alias table, and it reports the name that
   * actually resolved -- so a glibc PT_INTERP path still finds LD64.SO.
   * cp/ext2b: a path on /EXT is read from the ext2 volume first.  cp/exec: the
   * body is elf_loader_read_interp(), shared with execve(2). */
  uint64_t ibuf = 0, ipages = 0, ilen = 0;
  struct elf_image iimg;
  char istaged[64];
  istaged[0] = '\0';
  if (eimg.has_interp) {
    uint8_t *ib = 0;
    rc = elf_loader_read_interp(eimg.interp, &ib, &ilen, &ipages, istaged,
                                (int)sizeof istaged,
                                (flags & ELF_LOAD_NATIVE) ? 1 : 0);
    if (rc != 0)
      return rc;
    ibuf = virt_to_phys(ib);
  }
  if (eimg.has_interp) {
    rc = el_admit_interp((const uint8_t *)phys_to_virt(ibuf), ilen,
                         eimg.is_32 ? 1 : 0, &iimg, info);
    if (rc != 0) {
      el_free_contig(ibuf, ipages);
      return rc;
    }
    if (!(flags & ELF_LOAD_NATIVE))
      el_msg3("elf loader: interpreter ", istaged, " mapped");
  }

  rc = el_map_pair(as, exe, fsize, &eimg,
                   ibuf ? (const uint8_t *)phys_to_virt(ibuf) : 0, ilen, eimg.has_interp ? &iimg : 0,
                   flags, info);
  if (ibuf) el_free_contig(ibuf, ipages);
  return rc;
}

/* Load an ELF image (opened at `cluster`/`fsize`) into `as` per the load
 * plan.  On success fills *info (runtime entry, executable base/phdr, the
 * interpreter base when interpreted, the user sp to start with) and returns 0;
 * returns a negative errno (-ENOEXEC parse/validation, -ENOMEM OOM, -ENOSPC
 * image too large / no slot, -ENOENT missing interpreter) on any refusal — the
 * caller tears `as` down.
 *
 * The FAT16 entry point: reads the image into a contiguous frame range, then
 * hands it to elf_loader_load_image().  A caller that already holds the bytes
 * (the VFS/NFS path in program_loader) calls elf_loader_load_image directly.
 * stage[span] is the laid-out image (segment bytes at vaddr_base-relative
 * offsets, holes untouched): a contiguous scratch of `span` frames.  For the
 * W0 corpus (a few hundred KiB) this eager copy is cheap and correct; it is
 * the design's "start eager" choice (docs/elf-loader.md §2.5). */
int elf_loader_load(struct addr_space *as, uint16_t cluster, uint32_t fsize,
                    uint32_t flags, struct elf_load_info *info) {
  if (!as || !info) return -ENOEXEC;
  el_zero((uint8_t *)info, sizeof *info);
  info->parse_rc = ELF_OK;
  if (fsize == 0 || fsize > USER_IMG_SIZE)
    return -ENOEXEC;

  uint64_t exe_pages = 0;
  uint64_t exe_buf = el_read_file(cluster, fsize, &exe_pages);
  if (!exe_buf)
    return -ENOMEM;

  /* One loader for both filesystems: the FAT16 path reads the bytes here and
     hands them to elf_loader_load_image(), exactly as the VFS/NFS exec path
     does.  Upstream's GB-199 also grew an inline compat-interpreter arm here
     (map the exe, the interpreter and the DT_NEEDED closure, then enter it);
     that arm is superseded by load_image + el_map_pair, which map the
     executable and the interpreter and let the real ld.so map its own
     DT_NEEDED closure from /LIB64 -- the behaviour the M2/M3/M4 gate set
     exercises, and the only shape that can also serve an exec from NFS. */
  int rc = elf_loader_load_image(as, (const uint8_t *)phys_to_virt(exe_buf), fsize, flags,
                                 info);
  el_free_contig(exe_buf, exe_pages);
  return rc;
}

/* Does the ELF at (cluster, fsize) carry a PT_INTERP naming the native
 * interpreter?  1 = yes, 0 = no (or unreadable — the compat path then reports
 * the real reason), -1 = the file cannot be read at all.
 *
 * The x86_64 dispatch uses this to decide the TRACK, not the loader: an image
 * with a native interpreter is a native dynamically linked program, everything
 * else stays on the Linux-ABI track, which still refuses PT_INTERP.  Three
 * bounded positional reads (header, one phdr, the path string) — no creation,
 * no side effects, and no 4 KiB stack scratch. */
#define EL_PROBE_EHDR 64
#define EL_PROBE_PHDR 56
#define EL_PROBE_MAX_PH 64

int elf_loader_probe_native(uint16_t cluster, uint32_t fsize) {
  if (fsize < EL_PROBE_EHDR) return 0;
  uint8_t eh[EL_PROBE_EHDR];
  if (fat16_read_direct_pos(cluster, fsize, virt_to_phys(eh), EL_PROBE_EHDR, 0) !=
      EL_PROBE_EHDR)
    return -1;
  if (!(eh[0] == 0x7f && eh[1] == 'E' && eh[2] == 'L' && eh[3] == 'F')) return 0;
  if (eh[4] != 2 /* ELFCLASS64 */) return 0;
  if (eh[5] != 1 /* ELFDATA2LSB */) return 0;
  const uint64_t phoff = rd64(eh + 32);
  const uint16_t phent = rd16(eh + 54);
  const uint16_t phnum = rd16(eh + 56);
  if (phent != EL_PROBE_PHDR || phnum == 0 || phnum > EL_PROBE_MAX_PH) return 0;
  if (phoff > fsize || (uint64_t)phnum * phent > fsize - phoff) return 0;
  for (uint16_t i = 0; i < phnum; i++) {
    uint8_t ph[EL_PROBE_PHDR];
    uint32_t pos = (uint32_t)(phoff + (uint64_t)i * phent);
    if (fat16_read_direct_pos(cluster, fsize, virt_to_phys(ph), EL_PROBE_PHDR, pos) !=
        EL_PROBE_PHDR)
      return 0;
    if (rd32(ph + 0) != 3 /* PT_INTERP */) continue;
    const uint64_t ioff = rd64(ph + 8);
    const uint64_t isz = rd64(ph + 32);
    if (isz < 2 || isz > ELF_INTERP_PATH_MAX) return 0;
    if (ioff > fsize || isz > fsize - ioff) return 0;
    char path[ELF_INTERP_PATH_MAX];
    if (fat16_read_direct_pos(cluster, fsize, virt_to_phys(path), (int)isz,
                              (uint32_t)ioff) != (int)isz)
      return 0;
    return elf_interp_is_native(path, (uint32_t)(isz - 1));
  }
  return 0;
}

/* Buffer form of elf_loader_probe_native(), for an image the caller already
 * holds (the VFS/NFS exec path).  Same answer, same refusal boundaries. */
int elf_loader_probe_native_buf(const uint8_t *exe, uint32_t fsize) {
  if (!exe || fsize < EL_PROBE_EHDR) return 0;
  const uint8_t *eh = exe;
  if (!(eh[0] == 0x7f && eh[1] == 'E' && eh[2] == 'L' && eh[3] == 'F')) return 0;
  if (eh[4] != 2 /* ELFCLASS64 */) return 0;
  if (eh[5] != 1 /* ELFDATA2LSB */) return 0;
  const uint64_t phoff = rd64(eh + 32);
  const uint16_t phent = rd16(eh + 54);
  const uint16_t phnum = rd16(eh + 56);
  if (phent != EL_PROBE_PHDR || phnum == 0 || phnum > EL_PROBE_MAX_PH) return 0;
  if (phoff > fsize || (uint64_t)phnum * phent > fsize - phoff) return 0;
  for (uint16_t i = 0; i < phnum; i++) {
    const uint8_t *ph = exe + phoff + (uint64_t)i * phent;
    if (rd32(ph + 0) != 3 /* PT_INTERP */) continue;
    const uint64_t ioff = rd64(ph + 8);
    const uint64_t isz = rd64(ph + 32);
    if (isz < 2 || isz > ELF_INTERP_PATH_MAX) return 0;
    if (ioff > fsize || isz > fsize - ioff) return 0;
    return elf_interp_is_native((const char *)(exe + ioff), (uint32_t)(isz - 1));
  }
  return 0;
}
