#include "elf_image.h"

#include <stddef.h>   /* NULL — a freestanding header, available in kernel and host builds */

/*
 * GB-013 — pure ELF64/ET_EXEC parser (see elf_image.h for the contract).
 *
 * Kernel constraints that apply here (gaming.md §2.3): byte-wise parsing, no
 * unaligned access, no allocation, no FP/SIMD.  Nothing in this file touches the
 * kernel, so it is compiled both into the kernel loader and into the T1 host
 * test from the same source.
 */

/* --- little-endian readers over an untrusted byte buffer ------------------ */

/* Local byte copiers: the kernel builds freestanding (-ffreestanding, no libc
 * headers), so <string.h> is unavailable here even though the host test has it.
 * Keeping these private is what lets one source serve both builds. */
static void elf_memcpy(uint8_t *dst, const uint8_t *src, uint64_t n) {
  for (uint64_t i = 0; i < n; i++) dst[i] = src[i];
}

static void elf_memset(uint8_t *dst, uint8_t v, uint64_t n) {
  for (uint64_t i = 0; i < n; i++) dst[i] = v;
}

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

/* --- header field extraction (offsets are the ELF64 spec's, not the host's) */

#define E_TYPE_OFF 16
#define E_MACHINE_OFF 18
#define E_VERSION_OFF 20
#define E_ENTRY_OFF 24
#define E_PHOFF_OFF 32
#define E_EHSIZE_OFF 52
#define E_PHENTSIZE_OFF 54
#define E_PHNUM_OFF 56
#define E_SHOFF_OFF 40

#define P_TYPE_OFF 0
#define P_FLAGS_OFF 4
#define P_OFFSET_OFF 8
#define P_VADDR_OFF 16
#define P_FILESZ_OFF 32
#define P_MEMSZ_OFF 40
#define P_ALIGN_OFF 48

#define EHDR_SIZE 64
#define PHDR_SIZE 56
#define EHDR32_SIZE 52
#define PHDR32_SIZE 32
#define E32_ENTRY_OFF 24
#define E32_PHOFF_OFF 28
#define E32_PHENTSIZE_OFF 42
#define E32_PHNUM_OFF 44
#define P32_TYPE_OFF 0
#define P32_OFFSET_OFF 4
#define P32_VADDR_OFF 8
#define P32_FILESZ_OFF 16
#define P32_MEMSZ_OFF 20
#define P32_FLAGS_OFF 24
#define P32_ALIGN_OFF 28
#define PT_NULL 0
#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP 3
#define ET_EXEC 2
#define ET_DYN 3
/* USER_VA_BASE from vm.h, duplicated here on purpose: elf_image.c must compile
 * freestanding on the host (where vm.h does not exist) and the loader is the only
 * thing that may depend on the arch header.  Keep in sync with src/include/vm.h. */
#ifndef ELF_USER_WINDOW_BASE
#define ELF_USER_WINDOW_BASE 0x1000000000ULL /* 64 GiB */
#endif
/* Pre-M0 names kept as aliases: the machine check is now ELF_MACHINE_NATIVE
 * (elf_image.h), which resolves to EM_X86_64 on the x86_64 kernel + host test
 * and EM_AARCH64 on the aarch64 kernel. */
#define EM_X86_64 ELF_EM_X86_64
#define ELFCLASS32 1
#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define EV_CURRENT 1

uint64_t elf_page_down(uint64_t addr) { return addr & ~(uint64_t)0xFFF; }
uint64_t elf_page_up(uint64_t addr) { return (addr + 0xFFF) & ~(uint64_t)0xFFF; }

static int power_of_two_or_trivial(uint64_t v) {
  if (v == 0 || v == 1) return 1;
  return (v & (v - 1)) == 0;
}

int elf_parse_prefix(const void *buf, uint64_t hdr_len, uint64_t file_len,
                     struct elf_image *img, uint32_t flags) {
  if (buf == NULL || img == NULL) return ELF_ERR_ARGS;
  if (hdr_len > file_len) return ELF_ERR_ARGS;
  if (hdr_len < EHDR32_SIZE) return ELF_ERR_HDR_SHORT;

  const uint8_t *b = (const uint8_t *)buf;

  if (!(b[0] == 0x7F && b[1] == 'E' && b[2] == 'L' && b[3] == 'F')) return ELF_ERR_MAGIC;
  int is_32 = 0;
  if (b[4] == ELFCLASS32 && (flags & ELF_PARSE_ALLOW_32)) {
    is_32 = 1;
  } else if (b[4] != ELFCLASS64) {
    return ELF_ERR_CLASS;
  } else if (hdr_len < EHDR_SIZE) {
    return ELF_ERR_HDR_SHORT;
  }
  if (b[5] != ELFDATA2LSB) return ELF_ERR_ENDIAN;
  if (b[6] != EV_CURRENT) return ELF_ERR_VERSION;

  const uint16_t e_type = rd16(b + E_TYPE_OFF);
  if (e_type != ET_EXEC && e_type != ET_DYN) return ELF_ERR_TYPE;
  const uint16_t e_machine = rd16(b + E_MACHINE_OFF);
  if (is_32) {
    if (e_machine != (uint16_t)ELF_EM_386) return ELF_ERR_MACHINE;
  } else if (e_machine != (uint16_t)ELF_MACHINE_NATIVE) {
    return ELF_ERR_MACHINE;
  }
  if (rd32(b + E_VERSION_OFF) != EV_CURRENT) return ELF_ERR_VERSION;

  const uint16_t phentsize = rd16(b + (is_32 ? E32_PHENTSIZE_OFF : E_PHENTSIZE_OFF));
  const uint16_t phnum = rd16(b + (is_32 ? E32_PHNUM_OFF : E_PHNUM_OFF));
  const uint64_t phoff = is_32 ? (uint64_t)rd32(b + E32_PHOFF_OFF) : rd64(b + E_PHOFF_OFF);

  if (phentsize != (is_32 ? PHDR32_SIZE : PHDR_SIZE)) return ELF_ERR_PHENTSIZE;
  if (phnum == 0) return ELF_ERR_NO_LOAD;

  /* phdr table must live inside the header prefix, without wrapping */
  const uint64_t table_bytes = (uint64_t)phnum * (uint64_t)phentsize;
  if (phoff > hdr_len || table_bytes > hdr_len - phoff) return ELF_ERR_PHOFF;

  img->phnum = phnum;
  img->nsegs = 0;
  img->is_pie = (e_type == ET_DYN);
  img->is_32 = (uint32_t)is_32;
  img->needs_low_window = 0;
  img->entry = is_32 ? (uint64_t)rd32(b + E32_ENTRY_OFF) : rd64(b + E_ENTRY_OFF);
  img->dyn_vaddr = 0;
  img->dyn_size = 0;
  img->phoff = phoff;
  img->phent = phentsize;
  img->machine = e_machine;
  img->has_interp = 0;
  img->interp_len = 0;
  for (uint32_t i = 0; i < ELF_INTERP_PATH_MAX; i++) img->interp[i] = 0;

  int have_interp = 0;
  uint64_t base = 0, end = 0;
  int first = 1;

  for (uint32_t i = 0; i < phnum; i++) {
    const uint8_t *ph = b + phoff + (uint64_t)i * phentsize;
    const uint32_t type = rd32(ph + P_TYPE_OFF);
    if (type == PT_NULL) continue;
    if (type == PT_INTERP) {
      if (flags & ELF_PARSE_DSO) continue;
      if (have_interp) return ELF_ERR_INTERP_PATH;
      have_interp = 1;
      if (flags & (ELF_PARSE_ALLOW_INTERP | ELF_PARSE_CAPTURE_INTERP)) {
        const uint64_t ioff = is_32 ? (uint64_t)rd32(ph + P32_OFFSET_OFF) : rd64(ph + P_OFFSET_OFF);
        const uint64_t isz = is_32 ? (uint64_t)rd32(ph + P32_FILESZ_OFF) : rd64(ph + P_FILESZ_OFF);
        if (isz < 2 || isz > ELF_INTERP_PATH_MAX) return ELF_ERR_INTERP_PATH;
        if (ioff > hdr_len || isz > hdr_len - ioff) return ELF_ERR_INTERP_PATH;
        const uint8_t *s = b + ioff;
        for (uint64_t k = 0; k + 1 < isz; k++)
          if (s[k] == 0) return ELF_ERR_INTERP_PATH;
        if (s[isz - 1] != 0) return ELF_ERR_INTERP_PATH;
        if (s[0] != '/') return ELF_ERR_INTERP_PATH;
        for (uint64_t k = 0; k + 1 < isz; k++) img->interp[k] = (char)s[k];
        img->interp[isz - 1] = '\0';
        img->interp_len = (uint32_t)(isz - 1);
      }
      continue;
    }
    if (type == PT_DYNAMIC) {
      img->dyn_vaddr = is_32 ? (uint64_t)rd32(ph + P32_VADDR_OFF) : rd64(ph + P_VADDR_OFF);
      img->dyn_size = is_32 ? (uint64_t)rd32(ph + P32_MEMSZ_OFF) : rd64(ph + P_MEMSZ_OFF);
      continue;
    }
    if (type != PT_LOAD) continue;

    if (img->nsegs >= ELF_MAX_LOAD_SEGMENTS) return ELF_ERR_TOOMANY;

    const uint64_t off = is_32 ? (uint64_t)rd32(ph + P32_OFFSET_OFF) : rd64(ph + P_OFFSET_OFF);
    const uint64_t vaddr = is_32 ? (uint64_t)rd32(ph + P32_VADDR_OFF) : rd64(ph + P_VADDR_OFF);
    const uint64_t filesz = is_32 ? (uint64_t)rd32(ph + P32_FILESZ_OFF) : rd64(ph + P_FILESZ_OFF);
    const uint64_t memsz = is_32 ? (uint64_t)rd32(ph + P32_MEMSZ_OFF) : rd64(ph + P_MEMSZ_OFF);
    const uint64_t align = is_32 ? (uint64_t)rd32(ph + P32_ALIGN_OFF) : rd64(ph + P_ALIGN_OFF);
    const uint32_t seg_flags = rd32(ph + (is_32 ? P32_FLAGS_OFF : P_FLAGS_OFF));

    if (filesz > memsz) return ELF_ERR_SEG_MEMSZ;
    if (off > file_len || filesz > file_len - off) return ELF_ERR_SEG_RANGE;
    if (!power_of_two_or_trivial(align)) return ELF_ERR_SEG_ALIGN;
    /* vaddr + memsz must not wrap the address space */
    if (vaddr + memsz < vaddr) return ELF_ERR_SEG_RANGE;

    struct elf_segment *s = &img->segs[img->nsegs++];
    s->vaddr = vaddr;
    s->offset = off;
    s->filesz = filesz;
    s->memsz = memsz;
    s->flags = seg_flags;
    s->index = i;

    /* ascending, page-granular, non-overlapping in vaddr space */
    const uint64_t s_lo = elf_page_down(vaddr);
    const uint64_t s_hi = elf_page_up(vaddr + memsz);
    if (first) {
      base = s_lo;
      end = s_hi;
      first = 0;
    } else {
      if (s_lo < elf_page_down(img->segs[img->nsegs - 2].vaddr)) return ELF_ERR_SEG_ORDER;
      if (s_lo < end) return ELF_ERR_SEG_OVERLAP;
      end = s_hi;
    }
    if (s->memsz == 0 && memsz == 0) { /* zero-length PT_LOAD: harmless, keep */ }
  }

  if (img->nsegs == 0) return ELF_ERR_NO_LOAD;
  if (have_interp) {
    /* Decisive by default: a static loader can't honour an interpreter, and
       that is exactly the compat track's contract (same error, same message as
       GB-013).  Only a caller that explicitly opted in gets the path;
       ELF_PARSE_CAPTURE_INTERP gets it recorded for the named refusal without
       being allowed to start it. */
    if (!(flags & (ELF_PARSE_ALLOW_INTERP | ELF_PARSE_CAPTURE_INTERP)))
      return ELF_ERR_INTERP;
    if (img->interp_len == 0 || img->interp[0] != '/')
      return ELF_ERR_INTERP_PATH;
    img->has_interp = 1;
  }

  /* entry must land inside an executable segment */
  int entry_ok = 0, have_text = 0;
  for (uint32_t i = 0; i < img->nsegs; i++) {
    const struct elf_segment *s = &img->segs[i];
    if (!(s->flags & ELF_PF_X)) continue;
    have_text = 1;
    if (img->entry >= s->vaddr && img->entry < s->vaddr + s->memsz) entry_ok = 1;
  }
  if (!have_text) return ELF_ERR_NO_TEXT;
  if (!entry_ok) return ELF_ERR_ENTRY;

  img->vaddr_base = base;
  img->vaddr_end = end;
  /* ET_EXEC is linked at a fixed low VA (musl/glibc: 0x400000).  HobbyOS's user
   * pages can only live in the 64 GiB window, so flag it for the loader to
   * refuse with a reason instead of mapping something the program will not
   * recognise.  A static-PIE (ET_DYN) has no such constraint. */
  if (!img->is_pie && !img->is_32 && base < ELF_USER_WINDOW_BASE) img->needs_low_window = 1;
  return ELF_OK;
}

int elf_parse_ex(const void *buf, uint64_t len, struct elf_image *img,
                 uint32_t flags) {
  return elf_parse_prefix(buf, len, len, img, flags);
}

/* The GB-013 face: identical behaviour to elf_parse before the M0 freeze
 * (flags == 0, so PT_INTERP is still ELF_ERR_INTERP). */
int elf_parse(const void *buf, uint64_t len, struct elf_image *img) {
  return elf_parse_ex(buf, len, img, 0);
}

/* "/LDHOBBY.SO" — the one interpreter the kernel knows how to start
 * (docs/shared-libs.md §2).  Case-insensitive (FAT16 namespace), optional
 * leading '/', no trailing noise.  Pure and bounded: `len` bytes are examined
 * and nothing is dereferenced past them. */
int elf_interp_is_native(const char *path, uint32_t len) {
  static const char want[] = "/LDHOBBY.SO"; /* 10 chars + NUL */
  if (path == NULL) return 0;
  uint32_t p = 0;
  uint32_t w = 1; /* skip want's leading '/' */
  if (len > 0 && path[0] == '/') {
    p = 1; /* the leading slash is optional: root-relative either way */
  }
  while (w < sizeof(want) - 1) {
    if (p >= len) return 0;
    char c = path[p];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c != want[w]) return 0;
    p++;
    w++;
  }
  /* `len` may or may not include the NUL: accept both, but nothing after. */
  if (p < len && path[p] != '\0') return 0;
  return 1;
}

uint64_t elf_image_span(const struct elf_image *img) {
  if (img == NULL || img->vaddr_end <= img->vaddr_base) return 0;
  return img->vaddr_end - img->vaddr_base;
}

int elf_copy_into(const struct elf_image *img, const void *buf, uint64_t len,
                  uint8_t *dst, uint64_t dst_len) {
  if (img == NULL || buf == NULL || dst == NULL) return ELF_ERR_ARGS;
  const uint8_t *src = (const uint8_t *)buf;
  for (uint32_t i = 0; i < img->nsegs; i++) {
    const struct elf_segment *s = &img->segs[i];
    if (s->vaddr < img->vaddr_base) return ELF_ERR_SEG_RANGE;
    const uint64_t d = s->vaddr - img->vaddr_base;
    if (d > dst_len || s->memsz > dst_len - d) return ELF_ERR_DST_RANGE;
    if (s->offset > len || s->filesz > len - s->offset) return ELF_ERR_SEG_RANGE;
    if (s->filesz > 0) elf_memcpy(dst + d, src + s->offset, s->filesz);
    if (s->memsz > s->filesz) elf_memset(dst + d + s->filesz, 0, s->memsz - s->filesz);
  }
  return ELF_OK;
}

int elf_build_plan(const struct elf_image *img, struct elf_plan *plan) {
  if (img == NULL || plan == NULL) return ELF_ERR_ARGS;
  if (img->nsegs == 0 || img->vaddr_end <= img->vaddr_base) return ELF_ERR_ARGS;
  plan->nreg = 0;
  /* Regions are emitted in vaddr order (parser guarantees ascending, so we
     can merge incrementally).  Two regions occupying the same or an
     overlapping page merge into the weaker-protection union (per-page prot:
     the loader cannot split a page, so a page shared by .text and .rodata
     must be the union of both).  Offsets are image-relative. */
  for (uint32_t i = 0; i < img->nsegs; i++) {
    const struct elf_segment *s = &img->segs[i];
    if (s->memsz == 0)
      continue; /* zero-length PT_LOAD: nothing to map */
    uint64_t lo = elf_page_down(s->vaddr - img->vaddr_base);
    uint64_t hi = elf_page_up(s->vaddr + s->memsz - img->vaddr_base);
    if (plan->nreg > 0) {
      struct elf_plan_region *last = &plan->regs[plan->nreg - 1];
      uint64_t last_hi = last->off + last->len;
      if (lo < last_hi) { /* shares a page with the previous region -> merge */
        if (hi > last_hi)
          last->len = hi - last->off;
        last->flags |= s->flags;
        continue;
      }
    }
    if (plan->nreg >= ELF_MAX_PLAN_REGIONS)
      return ELF_ERR_TOOMANY;
    struct elf_plan_region *r = &plan->regs[plan->nreg++];
    r->off = lo;
    r->len = hi - lo;
    r->flags = s->flags;
  }
  uint64_t span = elf_image_span(img);
  /* The plan span must cover [0, vaddr_end - vaddr_base).  A leading hole
     before the first segment is fine (unmapped, demand-zeroed), but the plan
     must not claim regions past the image span. */
  plan->span = span;
  return ELF_OK;
}

/* Human-readable name for an ELF_ERR_* (for serial logs; never NULL).
 *
 * ARM KASLR SLIDE, measured 2026-11-01 (M0 lane B): this dense switch compiles
 * to a jump table of ABSOLUTE string pointers in .rodata.  The aarch64 boot
 * path has Limine place the kernel near RAM top with a link-space slide (see
 * docs/blk-cache.md §11: slide 0x3FA600000 at the 16 GiB config) and the MMU
 * identity-maps RAM, so PC-relative code works at the slid address while an
 * absolute pointer baked into .rodata still names the LINK address — which is
 * unmapped-image RAM reading as zero.  Symptom: every loader refusal printed
 * "elf loader: " and an EMPTY reason on ARM while the same build on x64 printed
 * the text.  optnone keeps the function a compare chain (PC-relative literal
 * addresses only), which is correct under the slide; the platform fix belongs
 * to the boot/MMU owner (relocate absolute pointers, or alias the link range). */
#if defined(__aarch64__) && defined(__clang__)
__attribute__((optnone))
#endif
const char *elf_strerror(int err) {
  switch (err) {
    case ELF_OK: return "ok";
    case ELF_ERR_MAGIC: return "bad ELF magic";
    case ELF_ERR_CLASS: return "ELFCLASS32 unsupported (64-bit only)";
    case ELF_ERR_ENDIAN: return "big-endian image";
    case ELF_ERR_VERSION: return "bad e_version";
    case ELF_ERR_TYPE: return "not ET_EXEC (ET_DYN/REL/CORE needs the dynamic loader)";
    case ELF_ERR_MACHINE: return "e_machine is not this build's architecture";
    case ELF_ERR_HDR_SHORT: return "file shorter than Elf64_Ehdr";
    case ELF_ERR_PHENTSIZE: return "e_phentsize != 56";
    case ELF_ERR_TOOMANY: return "too many PT_LOAD segments";
    case ELF_ERR_PHOFF: return "program header table outside file";
    case ELF_ERR_NO_LOAD: return "no PT_LOAD segment";
    case ELF_ERR_INTERP: return "PT_INTERP present: dynamic binary";
    case ELF_ERR_SEG_RANGE: return "segment range outside file or wrapping";
    case ELF_ERR_SEG_MEMSZ: return "p_filesz > p_memsz";
    case ELF_ERR_SEG_ALIGN: return "p_align not a power of two";
    case ELF_ERR_SEG_ORDER: return "PT_LOAD vaddrs not ascending";
    case ELF_ERR_SEG_OVERLAP: return "PT_LOAD segments overlap";
    case ELF_ERR_ENTRY: return "e_entry outside every executable segment";
    case ELF_ERR_NO_TEXT: return "no executable segment";
    case ELF_ERR_DST_RANGE: return "destination buffer too small";
    case ELF_ERR_ARGS: return "null argument";
    case ELF_ERR_RELOC: return "unsupported relocation type or bad RELA table";
    case ELF_ERR_INTERP_PATH: return "bad PT_INTERP path";
    default: return "unknown ELF error";
  }
}


/* GB-013 (2026-10-19): apply RELATIVE relocations over a laid-out image.
 *
 * A static-PIE (ET_DYN, no PT_INTERP) is position-independent only AFTER its
 * R_*_RELATIVE entries are applied: at link time every GOT slot and pointer
 * holds a value relative to 0, so an unrelocated image enters correctly (the
 * entry is e_entry and the segments are mapped) and then faults at the first
 * indirect call -- measured on a real musl static-PIE as PC=0/VA=0, which reads
 * like a null-dereference in user code and is not.
 *
 * `stage` holds the image at vaddr_base-relative offsets, exactly as it will be
 * mapped at `base`; patching it here is equivalent to patching memory.
 *
 * Refuses rather than guessing: an unsupported relocation type is an error, not
 * a skip. A silently-skipped relocation is indistinguishable from a working one
 * until the program jumps into the wrong place.
 *
 * Kernel-free: no allocation, no vm/fs/arch headers, byte-wise access only, so
 * the same code runs in a T1 host test.
 */
int elf_apply_relocations(const struct elf_image *img, uint8_t *stage,
                          uint64_t span, uint64_t base) {
  return elf_apply_relocations_ex(img, stage, span, base, 0, 0);
}

/* cp/exec: the same pass with a policy for R_X86_64_IRELATIVE (37).
 *
 * A glibc -static-pie carries IRELATIVE entries (memcpy, strlen, ... -- 24 in
 * glibc 2.31's) whose value is "call the resolver at base+addend and store what
 * it returns".  Only the program can do that: the resolver reads the CPU
 * features glibc's startup has just measured.  On Linux the kernel applies no
 * relocation at all to such an image; _dl_relocate_static_pie() walks the whole
 * DT_RELA table in user space, RELATIVE and IRELATIVE alike.
 *
 * With ELF_RELOC_DEFER_IRELATIVE the pass applies every RELATIVE as before,
 * leaves each IRELATIVE slot exactly as the file has it and counts it in
 * *deferred.  The caller must then leave DT_RELA/DT_RELASZ intact so the
 * program's own startup applies them (re-applying a RELA RELATIVE stores the
 * same base+addend again: idempotent).  Without the flag an IRELATIVE is
 * refused like any other unsupported type -- the GB-013 contract. */
int elf_apply_relocations_ex(const struct elf_image *img, uint8_t *stage,
                             uint64_t span, uint64_t base, uint32_t flags,
                             uint32_t *deferred) {
  if (deferred) *deferred = 0;
  if (!img || !stage) return ELF_ERR_ARGS;
  if (img->dyn_vaddr == 0 || img->dyn_size == 0) return ELF_OK;  /* no dynamic */

  const uint64_t vb = img->vaddr_base;
  if (img->dyn_vaddr < vb) return ELF_ERR_RELOC;
  const uint64_t dyn_off = img->dyn_vaddr - vb;
  if (dyn_off >= span || img->dyn_size > span - dyn_off) return ELF_ERR_RELOC;
  const uint8_t *dyn = stage + dyn_off;

  if (img->is_32) {
    uint32_t rel = 0, relsz = 0, relent = 8;
    uint32_t relr = 0, relrsz = 0, relrent = 4;
    for (uint64_t o = 0; o + 8 <= img->dyn_size; o += 8) {
      const int32_t tag = (int32_t)rd32(dyn + o);
      const uint32_t val = rd32(dyn + o + 4);
      if (tag == 0) break;
      if (tag == 17) rel = val;          /* DT_REL */
      else if (tag == 18) relsz = val;   /* DT_RELSZ */
      else if (tag == 19) relent = val;  /* DT_RELENT */
      else if (tag == 36) relr = val;    /* DT_RELR */
      else if (tag == 35) relrsz = val;  /* DT_RELRSZ */
      else if (tag == 37) relrent = val; /* DT_RELRENT */
    }
    const int has_relr = (relr != 0 && relrsz != 0);
    if (has_relr) {
      if (relrent != 4 || (relrsz % 4u) != 0 || (uint64_t)relr < vb)
        return ELF_ERR_RELOC;
      const uint64_t rlroff = (uint64_t)relr - vb;
      if (rlroff >= span || (uint64_t)relrsz > span - rlroff)
        return ELF_ERR_RELOC;
      if (img->machine != ELF_EM_386 || !(flags & ELF_RELOC_DEFER_IRELATIVE))
        return ELF_ERR_RELOC;
    }
    const uint32_t relr_cnt = has_relr ? (relrsz / 4u) : 0u;
    if (rel == 0 || relsz == 0) {
      if (relr_cnt > 0 && deferred) *deferred = relr_cnt;
      return ELF_OK;
    }
    if (relent != 8) return ELF_ERR_RELOC;
    if ((uint64_t)rel < vb) return ELF_ERR_RELOC;
    const uint64_t roff = (uint64_t)rel - vb;
    if (roff >= span || (uint64_t)relsz > span - roff) return ELF_ERR_RELOC;
    const uint64_t n = (uint64_t)relsz / 8;
    uint32_t irel_cnt = 0;
    for (uint64_t i = 0; i < n; i++) {
      const uint8_t *e = stage + roff + i * 8;
      const uint32_t r_offset = rd32(e);
      const uint32_t r_info = rd32(e + 4);
      const uint32_t type = r_info & 0xFFu;
      if (type == 0) continue; /* R_386_NONE */
      const int irel = (type == 42 /* R_386_IRELATIVE */ &&
                        img->machine == ELF_EM_386 &&
                        (flags & ELF_RELOC_DEFER_IRELATIVE));
      if (type != 8 && !irel) return ELF_ERR_RELOC; /* R_386_RELATIVE = 8 */
      if ((uint64_t)r_offset < vb) return ELF_ERR_RELOC;
      const uint64_t dst = (uint64_t)r_offset - vb;
      if (dst > span || span - dst < 4) return ELF_ERR_RELOC;
      if (irel) {
        const uint32_t resolver = rd32(stage + dst);
        if ((uint64_t)resolver < vb || (uint64_t)resolver - vb >= span)
          return ELF_ERR_RELOC;
        irel_cnt++;
      }
    }
    if (irel_cnt > 0 || relr_cnt > 0) {
      /* REL addends live in-place in *dst, so leaving DT_REL/DT_RELR intact
         for user-space self-relocation requires leaving stage untouched too. */
      if (deferred) *deferred = irel_cnt + relr_cnt;
      return ELF_OK;
    }
    for (uint64_t i = 0; i < n; i++) {
      const uint8_t *e = stage + roff + i * 8;
      const uint32_t r_offset = rd32(e);
      const uint32_t r_info = rd32(e + 4);
      const uint32_t type = r_info & 0xFFu;
      if (type != 8) continue;
      const uint64_t dst = (uint64_t)r_offset - vb;
      wr32(stage + dst, (uint32_t)base + rd32(stage + dst));
    }
    return ELF_OK;
  }

  uint64_t rela = 0, relasz = 0, relaent = 24;
  for (uint64_t o = 0; o + 16 <= img->dyn_size; o += 16) {
    const int64_t tag = (int64_t)rd64(dyn + o);
    const uint64_t val = rd64(dyn + o + 8);
    if (tag == 0) break;              /* DT_NULL */
    if (tag == 7) rela = val;         /* DT_RELA   */
    else if (tag == 8) relasz = val;  /* DT_RELASZ */
    else if (tag == 9) relaent = val; /* DT_RELAENT */
  }
  if (rela == 0 || relasz == 0) return ELF_OK;   /* nothing to apply */
  if (relaent != 24) return ELF_ERR_RELOC;       /* Elf64_Rela is 24 bytes */
  if (rela < vb) return ELF_ERR_RELOC;
  const uint64_t roff = rela - vb;
  if (roff >= span || relasz > span - roff) return ELF_ERR_RELOC;

  const uint64_t n = relasz / 24;
  for (uint64_t i = 0; i < n; i++) {
    const uint8_t *e = stage + roff + i * 24;
    const uint64_t r_offset = rd64(e);
    const uint64_t r_info = rd64(e + 8);
    const uint64_t r_addend = rd64(e + 16);
    const uint32_t type = (uint32_t)(r_info & 0xffffffffu);
    if (type == 0) continue;                       /* R_*_NONE */
    const int irel = type == 37 /* R_X86_64_IRELATIVE */ &&
                     img->machine == ELF_EM_X86_64 &&
                     (flags & ELF_RELOC_DEFER_IRELATIVE);
    /* R_X86_64_RELATIVE = 8, R_AARCH64_RELATIVE = 1027: both mean base+addend. */
    if (type != 8 && type != 1027 && !irel) return ELF_ERR_RELOC;
    if (r_offset < vb) return ELF_ERR_RELOC;
    const uint64_t dst = r_offset - vb;
    if (dst > span || span - dst < 8) return ELF_ERR_RELOC;
    if (irel) {
      /* The resolver's address must lie inside the image, or the program's
         own pass would call into nothing. */
      if (r_addend < vb || r_addend - vb >= span) return ELF_ERR_RELOC;
      if (deferred) (*deferred)++;
      continue;
    }
    wr64(stage + dst, base + r_addend);
  }
  return ELF_OK;
}
