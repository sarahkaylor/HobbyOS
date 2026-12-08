#include "fat16.h"
#include "kline.h"
#include "console.h"
#include "fs.h"
#include "gic.h"
#include "mmu.h"
#include "process.h"
#include "program_loader.h"
#include "timer.h"
#include "trap.h"
#include "virtio_blk.h"
#include "virtio_gpu.h"
#include "virtio_input.h"
#include <stdint.h>
#include "net.h"
#include "virtio_net.h"
#include "dhcp.h"
#include "arch/cpu.h"
#include "lock.h"
#include "blk_cache.h"
#include "page_cache.h"
#include "part.h"
#include "ext2_vfs.h"
#include "ext4_fsck.h"
#include "swap.h"
#include "vfs.h"
#include "vm.h"
#include "blkdev.h"
#ifdef __x86_64__
#include "ahci.h"
#include "xhci.h"
#include "nv_priv.h"
#endif

extern const struct vfs_fs_ops *fat16_get_vfs_ops(void);

static int boot_part_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  (void)ctx;
  return virtio_blk_read_sector(sector, buf, count);
}

static int boot_blkdev_part_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  int id = *(const int *)ctx;
  return blkdev_read(id, sector, buf, count) == 0 ? 0 : -1;
}

/* ---- Boot cmdline & installer mode parsing (Contract A) --------------- */
static char g_boot_cmdline[512];
static int g_installer_mode = 0;
static int g_console_serial = 0;
static int g_auto_install = 0;
static char g_install_target[64];

static int cmd_streq(const char *a, const char *b) {
  while (*a && *b) {
    if (*a != *b) return 0;
    a++; b++;
  }
  return *a == '\0' && *b == '\0';
}

static int cmd_prefix(const char *s, const char *pfx) {
  while (*pfx) {
    if (*s != *pfx) return 0;
    s++; pfx++;
  }
  return 1;
}

static void cmd_copy(char *dst, size_t cap, const char *src) {
  size_t i = 0;
  while (src[i] && i + 1 < cap) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

static void boot_parse_tokens(const char *str) {
  if (!str) return;
  const char *p = str;
  int next_is_target = 0;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!*p) break;
    char tok[128];
    int n = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && n < 127) {
      tok[n++] = *p++;
    }
    tok[n] = '\0';
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;

    if (next_is_target) {
      cmd_copy(g_install_target, sizeof(g_install_target), tok);
      next_is_target = 0;
      continue;
    }
    if (cmd_streq(tok, "hobbyos.installer=1") || cmd_streq(tok, "installer=1")) {
      g_installer_mode = 1;
    } else if (cmd_streq(tok, "hobbyos.console=serial") || cmd_streq(tok, "console=serial")) {
      g_console_serial = 1;
    } else if (cmd_streq(tok, "hobbyos.auto_install=1") || cmd_streq(tok, "auto_install=1") ||
               cmd_streq(tok, "--unattended")) {
      g_auto_install = 1;
      g_installer_mode = 1;
    } else if (cmd_prefix(tok, "hobbyos.target=")) {
      cmd_copy(g_install_target, sizeof(g_install_target), tok + 15);
    } else if (cmd_prefix(tok, "target=")) {
      cmd_copy(g_install_target, sizeof(g_install_target), tok + 7);
    } else if (cmd_streq(tok, "--target")) {
      next_is_target = 1;
    }
  }
}

#ifndef __x86_64__
static uint32_t fdt_be32(const volatile uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void boot_read_fdt_cmdline(void) {
  extern uint64_t arm_boot_fdt_pa;
  uint64_t pa = arm_boot_fdt_pa;
  if (pa < 0x40000000ULL || pa >= 0x480000000ULL || (pa & 3ULL) != 0)
    pa = 0x40000000ULL;
  const volatile uint8_t *fdt = (const volatile uint8_t *)pa;
  if (fdt_be32(fdt) != 0xD00DFEEDu) return;
  uint32_t totalsize = fdt_be32(fdt + 4);
  uint32_t off_struct = fdt_be32(fdt + 8);
  uint32_t off_strings = fdt_be32(fdt + 12);
  if (totalsize < 40u || totalsize > 0x1000000u) return;
  if (off_struct >= totalsize || off_strings >= totalsize) return;

  uint32_t off = off_struct;
  int depth = 0;
  int in_chosen = 0;
  while (off + 4u <= totalsize) {
    uint32_t tok = fdt_be32(fdt + off);
    off += 4u;
    if (tok == 1u) { /* FDT_BEGIN_NODE */
      char name[64];
      int ni = 0;
      while (off < totalsize) {
        uint8_t ch = fdt[off++];
        if (ch == 0) break;
        if (ni < 63) name[ni++] = (char)ch;
      }
      name[ni] = '\0';
      off = (off + 3u) & ~3u;
      if (depth == 1 && cmd_streq(name, "chosen")) in_chosen = 1;
      depth++;
    } else if (tok == 2u) { /* FDT_END_NODE */
      depth--;
      if (depth <= 1) in_chosen = 0;
    } else if (tok == 3u) { /* FDT_PROP */
      if (off + 8u > totalsize) break;
      uint32_t plen = fdt_be32(fdt + off);
      uint32_t nameoff = fdt_be32(fdt + off + 4u);
      off += 8u;
      if (off + plen > totalsize) break;
      if (in_chosen && depth == 2 && off_strings + nameoff < totalsize) {
        char pname[32];
        int pi = 0;
        uint32_t so = off_strings + nameoff;
        while (so < totalsize && pi < 31) {
          uint8_t ch = fdt[so++];
          if (ch == 0) break;
          pname[pi++] = (char)ch;
        }
        pname[pi] = '\0';
        if (cmd_streq(pname, "bootargs")) {
          uint32_t copy_n = plen < sizeof(g_boot_cmdline) - 1u ? plen : sizeof(g_boot_cmdline) - 1u;
          for (uint32_t k = 0; k < copy_n; k++) {
            g_boot_cmdline[k] = (char)fdt[off + k];
          }
          g_boot_cmdline[copy_n] = '\0';
          return;
        }
      }
      off += (plen + 3u) & ~3u;
    } else if (tok == 4u) { /* FDT_NOP */
      continue;
    } else { /* FDT_END (9) or unknown */
      break;
    }
  }
}
#else
static uint32_t mbi_cmd_rd32(const volatile uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void boot_read_mbi_cmdline(void) {
  extern uint32_t mb_boot_magic, mb_boot_info;
  if (mb_boot_magic != 0x2BADB002u || mb_boot_info == 0) return;
  const volatile uint8_t *mbi = (const volatile uint8_t *)phys_to_virt(mb_boot_info);
  uint32_t flags = mbi_cmd_rd32(mbi);
  if (!(flags & (1u << 2))) return;
  uint32_t cmd_pa = mbi_cmd_rd32(mbi + 16);
  if (cmd_pa == 0) return;
  const volatile char *src = (const volatile char *)phys_to_virt(cmd_pa);
  size_t i = 0;
  while (i + 1 < sizeof(g_boot_cmdline) && src[i] != '\0') {
    g_boot_cmdline[i] = src[i];
    i++;
  }
  g_boot_cmdline[i] = '\0';
}
#endif

static void boot_cmdline_init(void) {
#ifdef KERNEL_MODE_INSTALLER
  g_installer_mode = 1;
#endif
#ifdef __x86_64__
  boot_read_mbi_cmdline();
#else
  boot_read_fdt_cmdline();
#endif
  if (g_boot_cmdline[0]) {
    uart_puts("[BOOT] cmdline: ");
    uart_puts(g_boot_cmdline);
    uart_puts("\n");
    boot_parse_tokens(g_boot_cmdline);
  }
}

static int fat16_match_label8(const uint8_t *raw11, const char *target) {
  for (int i = 0; i < 8; i++) {
    char a = (char)raw11[i];
    char b = target[i];
    if (!b) return 0;
    if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
    if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
    if (a != b) return 0;
  }
  return 1;
}

static int disk_has_hobbyusb_label(int disk_id, uint64_t lba) {
  uint8_t sec[512];
  if (blkdev_read(disk_id, lba, sec, 1) != 0) return 0;
  if (!part_is_fat16_bpb(sec)) return 0;
  if (fat16_match_label8(sec + 43, "HOBBYUSB")) return 1;

  uint16_t rsvd = (uint16_t)sec[14] | ((uint16_t)sec[15] << 8);
  uint8_t nfats = sec[16];
  uint16_t root_ent = (uint16_t)sec[17] | ((uint16_t)sec[18] << 8);
  uint16_t spf = (uint16_t)sec[22] | ((uint16_t)sec[23] << 8);
  uint64_t rdir_lba = lba + (uint64_t)rsvd + (uint64_t)nfats * (uint64_t)spf;
  uint32_t rdir_secs = ((uint32_t)root_ent * 32u + 511u) / 512u;
  if (rdir_secs > 32u) rdir_secs = 32u;
  for (uint32_t s = 0; s < rdir_secs; s++) {
    if (blkdev_read(disk_id, rdir_lba + s, sec, 1) != 0) break;
    for (int e = 0; e < 16; e++) {
      const uint8_t *de = sec + e * 32;
      if (de[0] == 0x00) return 0;
      if (de[0] == 0xE5) continue;
      if (de[11] == 0x08) {
        if (fat16_match_label8(de, "HOBBYUSB")) return 1;
      }
    }
  }
  return 0;
}

static void launch_installer_mode(int gpu_ok) {
  char inst_args[128];
  inst_args[0] = '\0';
  if (g_auto_install) {
    cmd_copy(inst_args, sizeof(inst_args), "--unattended");
  }
  if (g_install_target[0]) {
    size_t cur_len = 0;
    while (inst_args[cur_len]) cur_len++;
    if (cur_len > 0 && cur_len + 1 < sizeof(inst_args)) inst_args[cur_len++] = ' ';
    const char *tflag = "--target ";
    for (size_t k = 0; tflag[k] && cur_len + 1 < sizeof(inst_args); k++)
      inst_args[cur_len++] = tflag[k];
    for (size_t k = 0; g_install_target[k] && cur_len + 1 < sizeof(inst_args); k++)
      inst_args[cur_len++] = g_install_target[k];
    inst_args[cur_len] = '\0';
  }
  const char *iargs = inst_args[0] ? inst_args : 0;
  int pid = -1;
  if (g_console_serial || !gpu_ok) {
    uart_puts("Mode: INSTALLER (serial) - Launching /INSTALL.BIN...\n");
    pid = load_and_run_program_in_scheduler_args("/INSTALL.BIN", -1, -1, -1, -1, iargs);
    if (pid < 0)
      pid = load_and_run_program_in_scheduler_args("INSTALL.BIN", -1, -1, -1, -1, iargs);
  } else {
    char fb_args[192];
    cmd_copy(fb_args, sizeof(fb_args), "/INSTALL.BIN");
    if (inst_args[0]) {
      size_t fl = 0;
      while (fb_args[fl]) fl++;
      if (fl + 1 < sizeof(fb_args)) fb_args[fl++] = ' ';
      for (size_t k = 0; inst_args[k] && fl + 1 < sizeof(fb_args); k++)
        fb_args[fl++] = inst_args[k];
      fb_args[fl] = '\0';
    }
    uart_puts("Mode: INSTALLER (framebuffer) - Launching /FBCON.BIN /INSTALL.BIN...\n");
    pid = load_and_run_program_in_scheduler_args("/FBCON.BIN", -1, -1, -1, -1, fb_args);
    if (pid < 0)
      pid = load_and_run_program_in_scheduler_args("FBCON.BIN", -1, -1, -1, -1, fb_args);
    if (pid < 0) {
      uart_puts("[INSTALL] /FBCON.BIN unavailable; launching /INSTALL.BIN directly\n");
      pid = load_and_run_program_in_scheduler_args("/INSTALL.BIN", -1, -1, -1, -1, iargs);
      if (pid < 0)
        pid = load_and_run_program_in_scheduler_args("INSTALL.BIN", -1, -1, -1, -1, iargs);
    }
  }
  if (pid > 0) process_set_protected_init(pid);
}

static int boot_select_disk(void) {
  int cnt = blkdev_count();
  if (cnt <= 0) return -1;
  int hobbyusb_id = -1;
  int first_root_id = -1;
  int disk0_has_root = 0;

  for (int i = 0; i < cnt; i++) {
    const struct blkdev_info *bd = blkdev_get(i);
    if (!bd) continue;
    struct part_table pt;
    int did = i;
    if (part_probe(boot_blkdev_part_read, &did, bd->sectors, &pt) != 0)
      continue;
    int is_hobbyusb = 0;
    if (pt.esp_idx >= 0) {
      if (disk_has_hobbyusb_label(i, pt.entries[pt.esp_idx].lba_start))
        is_hobbyusb = 1;
    } else if (pt.raw_fat16) {
      if (disk_has_hobbyusb_label(i, 0))
        is_hobbyusb = 1;
    }
    if (is_hobbyusb) {
      (void)blkdev_set_removable(i, 1);
      if (hobbyusb_id < 0) hobbyusb_id = i;
    }
    int has_root = (part_find_root_ext2(&pt) >= 0 || pt.raw_fat16);
    if (has_root) {
      if (i == 0) disk0_has_root = 1;
      if (first_root_id < 0) first_root_id = i;
    }
  }

  int chosen = 0;
  if (g_installer_mode && hobbyusb_id >= 0) {
    chosen = hobbyusb_id;
  } else if (disk0_has_root) {
    chosen = 0;
  } else if (hobbyusb_id >= 0) {
    chosen = hobbyusb_id;
  } else if (first_root_id >= 0) {
    chosen = first_root_id;
  }

  (void)blkdev_mark_boot(chosen);
  virtio_blk_set_boot_disk(chosen);
  const struct blkdev_info *cbd = blkdev_get(chosen);
  uart_puts("[BOOT] boot media: ");
  uart_puts(cbd ? cbd->dev_path : "/dev/disk0");
  uart_puts(" bus=");
  uart_puts(cbd ? cbd->bus_str : "unknown");
  uart_puts("\n");
  return chosen;
}

#ifndef KERNEL_MODE_UNIT_TEST
struct boot_esp_ctx {
  uint64_t lba;
  uint64_t nsecs;
};

static int boot_esp_part_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  const struct boot_esp_ctx *ec = (const struct boot_esp_ctx *)ctx;
  return virtio_blk_read_part(ec->lba, ec->nsecs, sector, buf, count);
}

static void boot_esp_fsck_log(const char *msg) {
  if (!msg || !msg[0]) return;
  uart_puts(msg);
  int n = 0;
  while (msg[n]) n++;
  if (n > 0 && msg[n - 1] != '\n') uart_puts("\n");
}
#endif

void virtio_blk_handle_irq(void);
extern int virtio_blk_irq;
extern int virtio_net_irq;
#ifndef __x86_64__
/* GX G1 (docs/graphics-accel.md): harvested virtual GPU IRQ + handler
   (ARM virtio-mmio driver; the x64 GPU path has no IRQ wiring yet). */
extern int virtio_gpu_irq;
void virtio_gpu_handle_irq(void);
void virtio_gpu_arm_wait_park(void);
extern int virtio_snd_irq_vector;
void virtio_snd_handle_irq(void);
#endif
extern void smp_init(void);
extern void mmu_init_core(void);
extern void gic_init_cpu(void);

extern void uart_init(void);
extern void uart_putc(char c);
extern void uart_puts(const char *s);

/* C0-console: every print helper here ends in the line-atomic console
   (src/kernel/kconsole.c, docs/cp-console.md); there is no uart_lock to take. */
extern uint32_t get_cpuid(void);
extern void panic_putc(char c);
extern void uart_putc_dbg(char c); /* GB-097: lock-free NON-panic sink */
void print_int_raw(int val);
void panic_print_hex(uint64_t val);

/**
 * High-level handler for hardware interrupts (IRQs) occurring in the kernel
 * (EL1). Specifically handles VirtIO block interrupts and timer ticks.
 */
void irq_handler_c(struct trap_frame *tf) {
  uint32_t intid = gic_acknowledge_interrupt();
  if (intid >= 1020) return;

  process_wake_all_drain();

  // VirtIO Block IRQ for located slot on virt machine
  if (intid == (uint32_t)virtio_blk_irq) {
    virtio_blk_handle_irq();
  } else if (intid == (uint32_t)virtio_net_irq) {
    virtio_net_handle_irq();
#ifndef __x86_64__
  } else if (intid == (uint32_t)virtio_gpu_irq) {
    virtio_gpu_handle_irq();
  } else if (virtio_snd_irq_vector != -1 &&
             intid == (uint32_t)virtio_snd_irq_vector) {
    virtio_snd_handle_irq();
#endif
  } else if (intid >= 48 && intid <= 79) {
    extern void virtio_input_handle_irq(int irq);
    virtio_input_handle_irq(intid);
#ifdef __x86_64__
  } else if (intid == 30) {
#else
  } else if (intid == 27) {
#endif
    // Timer PPI
    timer_reload();
    sched_acct_tick();
    cons_tick(get_cpuid()); /* C0-console: stale partial lines (printing only) */
  }

  gic_end_interrupt(intid);
}

/**
 * Prints a signed integer to the UART in decimal format.
 *
 * C0-console: formats into a local buffer and hands it to the line-atomic
 * console (src/kernel/kconsole.c), which keeps it in this CPU's line slot with
 * the rest of the row; the row reaches the wire whole, under one lock hold.
 */
void print_int(int val) {
  char buf[16];
  int idx = 0, n = 0;
  char out[16];
  unsigned int u = val < 0 ? 0u - (unsigned int)val : (unsigned int)val;
  if (u == 0)
    buf[idx++] = '0';
  while (u > 0) {
    buf[idx++] = (char)('0' + (u % 10));
    u /= 10;
  }
  if (val < 0)
    out[n++] = '-';
  while (idx > 0)
    out[n++] = buf[--idx];
  cons_kwrite(out, n);
}

/** Lock-free decimal print — deadlock diagnostics only. */
void print_int_raw(int val) {
  if (val < 0) {
    panic_putc('-');
    val = -val;
  }
  if (val == 0) {
    panic_putc('0');
    return;
  }
  char buf[16];
  int idx = 0;
  while (val > 0) {
    buf[idx++] = (char)('0' + (val % 10));
    val /= 10;
  }
  while (idx > 0)
    panic_putc(buf[--idx]);
}

/**
 * Prints a 64-bit value to the UART in hexadecimal format (e.g., 0xABC123).
 * Same path as print_int(): one piece of this CPU's current console line.
 */
void uart_print_hex(uint64_t val) {
  static const char hex_chars[] = "0123456789ABCDEF";
  char out[18];
  out[0] = '0';
  out[1] = 'x';
  for (int i = 0; i < 16; i++)
    out[2 + i] = hex_chars[(val >> (60 - 4 * i)) & 0xF];
  cons_kwrite(out, 18);
}

/** Lock-free hex print — deadlock diagnostics only. */
void panic_print_hex(uint64_t val) {
  static const char hex_chars[] = "0123456789ABCDEF";
  panic_putc('0');
  panic_putc('x');
  for (int i = 60; i >= 0; i -= 4) {
    panic_putc(hex_chars[(val >> i) & 0xF]);
  }
}

/**
 * Primary kernel entry point for CPU 0.
 * Initializes all hardware subsystems, filesystems, and the scheduler.
 */
#ifdef KERNEL_MODE_TEST
/* Boot-wave test loader.  Runs as a kernel thread so the boot core can
 * start the scheduler immediately; see the KERNEL_MODE_TEST branch below.
 * Load order is preserved: entries that rely on earlier programs having
 * exited to free process-table slots (WCTEST/HEDTEST/SEDTEST and the
 * spawn-heavy acceptance tests) still come last.  Every load keeps
 * WAVE_LOAD_RESERVE physical blocks free for child spawns; when the pool
 * is tighter than that, the load waits (this thread is preemptible, so
 * waiting cannot wedge the suite the way the old inline loop did). */
static void test_wave_loader(void *arg) {
  (void)arg;
  /* GB-072: if a manifest is on disk, the wave IS that manifest. Before this,
     the wave was the hardcoded list below, so nothing added to disk.img could
     ever run -- which is why the M1 gate could not even dispatch its own W0
     corpus (WAVE.CFG names HELLO/CAT/SH/LS and none of them ever appeared).
     Adding program N is now one `::WAVE.CFG` line and no .c edit; the literals
     below remain only as the no-manifest default, exactly as the DoD requires.
     A manifest that names an absent file is NOT silently ignored: the load
     reports [ARRIVED] rc<0 and tools/gate/t4_wave.sh --manifest fails on
     "requested but never ran". */
  {
    static char mf[2048];
    struct file mfile;
    volatile uint8_t *zf = (volatile uint8_t *)&mfile;
    for (unsigned i = 0; i < sizeof mfile; i++) zf[i] = 0;
    const char *wave_path = "/WAVE.CFG";
    int wave_rc = vfs_open(wave_path, 0, 0, &mfile);
    if (wave_rc != 0) {
      wave_path = "/boot/WAVE.CFG";
      wave_rc = vfs_open(wave_path, 0, 0, &mfile);
    }
    if (wave_rc == 0) {
      struct vfs_mount *wm = mfile.vfs_mnt ? mfile.vfs_mnt
                                           : vfs_resolve_mount(wave_path, 0);
      int n = (wm && wm->ops && wm->ops->read)
                  ? wm->ops->read(wm, &mfile, mf, sizeof mf - 1)
                  : 0;
      if (wm && wm->ops && wm->ops->close)
        wm->ops->close(wm, &mfile);
      if (n > 0) {
        mf[n] = '\0';
        int dispatched = 0;
        char *p = mf;
        while (*p) {
          char *e = p;
          while (*e && *e != '\n') e++;
          char nl = *e;
          *e = '\0';
          /* trim CR and surrounding spaces */
          int len = (int)(e - p);
          while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) p[--len] = '\0';
          while (*p == ' ' || *p == '\t') { p++; len--; }
          if (len > 0 && *p != '#') {
            /* M2: a manifest line may carry arguments after the first space
               ("MONO.EXE /HELLO.EXE").  The program is argv[0] and the rest is
               the kernel-marshalled argv blob, exactly like an XSTART line.
               Without this a gate could only launch a program that needs no
               arguments -- and the M6 launch needs -force-glcore. */
            /* M2: a manifest line may carry arguments after the first space
               ("MONO.EXE /HELLO.EXE").  Split a COPY, never the manifest
               buffer in place: the filename pointer handed to the loader must
               stay valid until the child is created, and mutating `p` in place
               made the second line's name point into the first line's args
               (measured: "Loading program ... --versionMONO.EXE"). */
            static char line[256];
            int li = 0;
            for (; li < 255 && p[li]; li++) line[li] = p[li];
            line[li] = '\0';
            char *fn = line;
            char *cargs = 0;
            char *sp = line;
            while (*sp && *sp != ' ' && *sp != '\t') sp++;
            if (*sp) {
              *sp++ = '\0';
              while (*sp == ' ' || *sp == '\t') sp++;
              if (*sp) cargs = sp;
            }
            struct kline kl;
            kl_init(&kl);
            kl_s(&kl, "[WAVE-MANIFEST] ");
            kl_s(&kl, fn);
            if (cargs) {
              kl_s(&kl, " ");
              kl_s(&kl, cargs);
            }
            kl_s(&kl, "\n");
            kl_emit(&kl);
            load_and_run_program_in_scheduler_args(fn, -1, -1, -1, -1, cargs);
            dispatched++;
          }
          if (!nl) break;
          p = e + 1;
        }
        /* GB-087: the manifest wins and the literals are the default -- but the
           loader must TERMINATE like the literal path does, not RETURN.  This
           task is entered by iretq onto an empty kernel-task stack (no return
           address, by construction), so `return` popped 0 and control went to
           address 0: #GP vector 13, err 0, rip=0, rsp=kstack_top+8, pid 1, at
           1 CPU as soon as the wave was a manifest. */
        if (dispatched > 0) {
          extern void kernel_exit(void);
          kernel_exit(); /* never returns */
        }
      }
    }
  }
  /* Diagnostic probe for the subdirectory create/spawn/cat flow that
     shell_test3 exercises.  Runs first so its console output is intact. */
  load_and_run_program_in_scheduler("SUBPRB.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("SHTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("SHTEST2.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("SHTEST3.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("CONSOLE.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("MEMTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("FILEIO.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("BLKTEST.BIN", -1, -1, -1, -1);
  /* L7 (fat16 large-file lane): >1 MiB create/write/reopen round-trip.
     Proves the pre-existing fat16 create-path defect live in the wave. */
  load_and_run_program_in_scheduler("FATBIG_T.BIN", -1, -1, -1, -1);
  /* GB-067: byte-exact read-back of a HOST-STAGED 4 KiB file (/STAGE4K.BIN,
     staged post-build via T3_STAGE).  Reads the full 4096 bytes back and
     compares against the staged pattern. */
  load_and_run_program_in_scheduler("STAGE4K_T.BIN", -1, -1, -1, -1);
  /* L3 (selfhost W-A): VFAT long-name build-payload acceptance — mcopy
     tree with long names, collision family, in-OS create/rename/mkdir/
     unlink of long names.  Spawns nothing. */
  load_and_run_program_in_scheduler("LFN_T.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("EXT2ROOT.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("HEAPTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("SPAWN.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("FORKTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("SMPTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("SCHEDTST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("PIPETEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("GRAPHICS.BIN", -1, -1, -1, -1);
  /* rp-w: wsurf window-surface render-confinement tests. */
  load_and_run_program_in_scheduler("WSRF_T.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("NETTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("TIMEOUT.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("STRESS.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("MONITORT.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("NFSTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("ERRTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("HELLO.BIN", -1, -1, -1, -1);
  /* M1 W0 corpus (GB-024/GB-070): the gate requires hello, cat, sh and
     coreutils-static to BOOT AND RETURN EXPECTED OUTPUT on intel.  HELLO.BIN
     was launched here; SH/LS/CAT were on the disk (144 binaries) and never
     started, which is why t4_w0 reported "no W0 member arrived" for them --
     the corpus was never dispatched, so the gate could not pass no matter how
     healthy the kernel was.  These three are the W0 members that are real user
     programs on the image; LS.BIN stands in for the coreutils-static set. */
  load_and_run_program_in_scheduler("CAT.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("LS.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("SH.BIN", -1, -1, -1, -1);
  /* Phase 3: lseek/stat/fstat exercise the new syscalls directly. */
  load_and_run_program_in_scheduler("LKSTEST.BIN", -1, -1, -1, -1);
  /* WCTEST/HEDTEST spawn WC.BIN/HEDGNU.BIN through the real spawn2/pipe
     path; both run at the END so earlier processes have exited and freed
     process-table slots (L12: MAX_PROCESSES is 192 and the parked-pid
     masks are struct pid_mask word arrays, so the table can exceed 64;
     this ordering is kept only to shorten the wave's slot high-water). */
  load_and_run_program_in_scheduler("HEDTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("TAILTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("PROCTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("WCTEST.BIN", -1, -1, -1, -1);
  /* REGTEST.BIN asserts the sysroot GNU regex in-OS against the same
     expectation table the host suite verifies against glibc.  It spawns
     nothing, so it can run alongside the pipe tests. */
  load_and_run_program_in_scheduler("REGTEST.BIN", -1, -1, -1, -1);
  /* NOTE: PIPEPRB.BIN / SEDPROBE.BIN remain staged on the image as manual
     diagnostics only - they must NOT run here, because their SEDT.IN
     fixture writes race SEDTEST.BIN and corrupt its golden cases. */

  /* SEDTEST.BIN demands byte-exact GNU sed 4.8 parity from SED.BIN across
     59 golden cases (tools/gen_sed_tests.py).  It spawns SED.BIN once per
     case, so it also runs at the END. */
  load_and_run_program_in_scheduler("SEDTEST.BIN", -1, -1, -1, -1);

  /* GREPTEST.BIN likewise demands byte-exact GNU grep 2.5.4 parity from
     GREP.BIN across its golden cases (tools/gen_grep_tests.py), spawning
     GREP.BIN once per case. */
  load_and_run_program_in_scheduler("GREPTEST.BIN", -1, -1, -1, -1);

  /* CUTTEST.BIN exercises the ported GNU cut (CUT.BIN) end-to-end:
     byte/field modes, delimiters, -s, --output-delimiter, stdin,
     multi-file and error exit codes. */
  load_and_run_program_in_scheduler("CUTTEST.BIN", -1, -1, -1, -1);

  /* Batch-1 textutils ports: tr, paste, fold, nl — each <TOOL>TEST.BIN
     spawns its <TOOL>.BIN through the spawn2/pipe path and checks
     byte-exact behavior in-OS. */
  load_and_run_program_in_scheduler("TRTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("PASTE_T.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("FOLDTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("NLTEST.BIN", -1, -1, -1, -1);

  /* Batch-2 textutils ports: comm, tsort, expand, unexpand, cksum,
     md5sum — same spawn2/pipe in-OS acceptance pattern. */
  load_and_run_program_in_scheduler("COMMTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("TSORT_T.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("EXPAND_T.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("UNEXPAND_T.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("CKSUM_T.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("MD5SUM_T.BIN", -1, -1, -1, -1);

  /* Batch 3: tac — last-line-first reversal acceptance (seeked path,
     /tmp temp-file path, -b/-s/-r) via the same spawn2/pipe pattern. */
  load_and_run_program_in_scheduler("TACTEST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("CMPTEST.BIN", -1, -1, -1, -1);

  /* Phase F1 (browser.md): socket/select/entropy acceptance.  POLLTST and
     RANDTST are deterministic and offline; SOCK2TST's network section is
     SKIP-able, its offline section is not. */
  load_and_run_program_in_scheduler("POLLTST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("RANDTST.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("SOCK2TST.BIN", -1, -1, -1, -1);

  /* F1.5 (FPU): floating-point bring-up — exact-value asserts across
     preemption, a two-process fork torture over pipes, and fork FP
     isolation (src/user/fpu_test.c).  Last in the list: its fork/pipe
     round trips need free process-table slots, which earlier tests have
     released by the time it runs. */
  load_and_run_program_in_scheduler("FPU_T.BIN", -1, -1, -1, -1);

  /* GX (docs/graphics-accel.md): full-vs-rect framebuffer present timing
     (src/user/gfxbench.c) — prints GFXBENCH lines; the GX lanes' raw
     before/after evidence.  No forks/spawns; a few seconds. */
  load_and_run_program_in_scheduler("GFXBENCH.BIN", -1, -1, -1, -1);

  /* P3.2 (browser.md): sysroot transcendental acceptance — sin/cos/tan/
     asin/atan/atan2/log/pow/sqrt/modf and the float expf/tanhf/sqrtf,
     checked in ulps against glibc references and exact specials
     (src/user/math_test.c).  Links crt0 + libc.a, so it also proves the
     public symbols resolve from the archive.  Spawns nothing. */
  load_and_run_program_in_scheduler("MATH_T.BIN", -1, -1, -1, -1);

  /* F2.4 (browser.md): minimal C++ runtime acceptance.  CXXSMOKE.BIN runs
     static constructors via crt0's .init_array walk, operator new/delete,
     the __cxa_guard_* init guards, virtual dispatch, a class template and
     operator overloading — the whole clang-C++-to-libc.a link path.  It
     spawns nothing, so it needs no free process slots. */
  load_and_run_program_in_scheduler("CXXSMOKE.BIN", -1, -1, -1, -1);

  /* F2.2/F2.3: real-network DNS resolution via the DHCP-learned server;
     exits 0 (SKIP) when the network path is unavailable.  Spawns nothing,
     so it needs no free process slots after FPU_T's fork torture. */
  load_and_run_program_in_scheduler("DNSTST.BIN", -1, -1, -1, -1);

  /* P1 (docs/browser/p1-threads-design.md section 7): kernel threads +
     futex-lite + libpthread acceptance, then per-thread TLS + errno
     isolation.  Late positions: both fork children (exit_group cases) and
     THRD_T's 72 create/join cycles need process-table churn, which is
     cheapest once the earlier tests have exited. */
  load_and_run_program_in_scheduler("THRD_T.BIN", -1, -1, -1, -1);
  load_and_run_program_in_scheduler("TLS_T.BIN", -1, -1, -1, -1);

  /* P3 (browser.md §6): libc++ acceptance — CXX_T.BIN exercises the
     ported <vector>/<string>/<map>/<unordered_map>/<algorithm>/<memory>/
     <atomic>/<thread>/<mutex>/<condition_variable>/<chrono>/<sstream>
     over libcxx.a + libc.a.  It creates threads and waits on condition
     variables, so it runs after THRD_T/TLS_T (last in the wave). */
  load_and_run_program_in_scheduler("CXX_T.BIN", -1, -1, -1, -1);

  /* l3-rtti (browser.md §6/L6): libc++abi RTTI acceptance — RTTI_T.BIN
     exercises dynamic_cast up/down/cross/virtual-base and typeid over
     libcxx.a's RTTI closure (the four symbols the ICU link probe needed),
     compiled -frtti like the ICU cross build.  Spawns nothing; one slot,
     right after CXX_T. */
  load_and_run_program_in_scheduler("RTTI_T.BIN", -1, -1, -1, -1);

  /* P4 (docs/browser/p4-ipc-design.md §6.6): AF_UNIX IPC acceptance —
     socketpair + poll + SCM_RIGHTS fd passing, forks children.  LATE for
     the same reason as THRD_T (process-table churn). */
  load_and_run_program_in_scheduler("IPC_T.BIN", -1, -1, -1, -1);

  /* P2.2 (S2): v2 address-space acceptance.  MMTEST.BIN is the first
     AS_V2 program in the wave: loader v2 maps its image into fresh 4 KiB
     frames at USER_IMG_BASE (64 GiB) and commits the top of the v2 main
     stack; the syscall/teardown paths it exercises are the v2-aware ones.
     It spawns nothing and takes one slot, so a late position before the
     thread-torture suites is cheapest. */
  load_and_run_program_v2("MMTEST.BIN", -1, -1, -1, -1, 0);
  load_and_run_program_v2("OOMSWAP.BIN", -1, -1, -1, -1, 0);

  /* l3-icu-wire (browser L6): ICU 78.3 target acceptance — ICUSMK.BIN calls
     the data-free ICU C API subset (u_strlen, U8/U16 iteration macros, ASCII
     u_tolower, u_errorName, u_getVersion) over the target libicuuc.a +
     libcxx.a + libc.a closure; no libicudata.a is linked (see
     docs/browser/icu-usage-note.md).  Spawns nothing; one slot, positioned
     last so the process-table churn of the earlier suites has drained. */
  load_and_run_program_in_scheduler("ICUSMK.BIN", -1, -1, -1, -1);

  /* P6.2 (browser.md §6): SQLite acceptance — SQLTEST.BIN links the pinned
     3.49.2.0 amalgamation + the HobbyOS VFS/mutex port (SQLITE_OS_OTHER=1,
     THREADSAFE=1) over the P6.1 file API and record locks: create/insert/
     select on disk.img, journal lifecycle, a RESERVED lock handed across
     fork, VACUUM + integrity_check, reopen persistence.  Spawns a child
     (the cross-process lock check), so a late slot keeps it cheap. */
  load_and_run_program_in_scheduler("SQLTEST.BIN", -1, -1, -1, -1);

  /* P5 (docs/browser/p5-exec-signals-design.md): S3 signal-delivery
     acceptance (frame engine + SIGRETURN + SIGCHLD via the reap path +
     the D13 SIGUSR1 boundary) and S5 spawn_ex fd semantics (row 86,
     fdmap/CLOEXEC/copy).  Forks children and spawns SPAWNEX.BIN, so it
     runs late, next to the other churn suites. */
  load_and_run_program_in_scheduler("SIG_T.BIN", -1, -1, -1, -1);

  /* L8 WK-1 (browser.md §6 / docs/browser/wk1-feasibility.md OQ-9): libc/OS
     prerequisites for the WebKit JSC shell — clock_gettime (MONOTONIC +
     REALTIME via the SYS_GETTIME row 87 boot-anchored clock), gettimeofday,
     getentropy (SYS_GETRANDOM), sched_yield, sched_get_priority_min/max,
     isatty, and the pthread stack-bounds exposure (pthread_getattr_np over
     SYS_GETSTACK row 88) WebKit's ThreadingPOSIX/StackBounds need.  It
     creates a few threads (each thread consumes a process-table slot), so
     per the 'a launch-hungry test is loaded LAST' rule it sits at the END
     of the churn group, right before the wave's terminal TORTURE, so the
     fork/spawn-heavy suites ahead of it (IPC_T/MMTEST/SQLTEST/SIG_T) get
     the maximum drain before their children spawn. */
  load_and_run_program_in_scheduler("WK1C_T.BIN", -1, -1, -1, -1);

  /* P8.1 (browser.md §6): POSIX torture acceptance — 64-thread
     mutex/condvar churn, socketpair fd-pass loops, mmap/fault/free
     storms, exec/wait cycles, poll on many fds and memory high-water.
     LAST in the wave: its 64-wide churn wants the process-table churn of
     the earlier suites to have drained first (it tolerates and notes
     slot-pressure launch rejections).  Under MODE=soak
     (KERNEL_SOAK_WAVE) the same binary runs its bounded soak loop and
     prints the [SOAK] numbers (P8.2). */
#ifdef KERNEL_SOAK_WAVE
  load_and_run_program_in_scheduler_args("TORTURE.BIN", -1, -1, -1, -1,
                                         "soak");
#else
  load_and_run_program_in_scheduler("TORTURE.BIN", -1, -1, -1, -1);
#endif

  extern void kernel_exit(void);
  kernel_exit();
}
#endif

void main(void) {
#ifndef __x86_64__
  /* Enable MMU + WB Inner-Shareable caches BEFORE uart_init() / kconsole:
     kconsole's wire_lock uses LDAXR/STLXR exclusives, which fault on real
     ARM64 hardware / Apple Silicon HVF when MMU is off (Device-nGnRnE). */
  mmu_init();
#endif
  uart_init();
  /* SEC-4 (security-plan.md #4): seed the stack canary before anything
     instrumented runs; src/kernel/ssp.c. */
  extern void ssp_init(void);
  ssp_init();
  uart_puts("Booting AArch64 OS...\n");

  // Virtual Memory Protection
#ifdef __x86_64__
  mmu_init();
#endif
  uart_puts("MMU Initialized: Page Tables setup securely.\n");

  boot_cmdline_init();

  int gpu_ok = 0;
  if (virtio_gpu_init() == 0) {
    gpu_ok = 1;
    uart_puts("VirtIO GPU successfully initialized.\n");
  } else {
    uart_puts("VirtIO GPU initialization failed!\n");
  }

  gic_init();

  if (virtio_input_init() == 0) {
    uart_puts("VirtIO Input devices successfully initialized.\n");
  } else {
    uart_puts("No VirtIO Input devices found.\n");
  }

  // Initialize multitasking and secondary cores early
  process_init();
  fs_init();
  extern void pipes_init(void);
  pipes_init();
  extern void unix_init(void);
  unix_init(); /* P4: AF_UNIX pair pool (docs/browser/p4-ipc-design.md §2) */

  // Initialize and enable the timer
  timer_init();

  // Wake up secondary cores (PSCI/IPI)
#if !defined(KERNEL_MODE_UNIT_TEST) || defined(__x86_64__)
  smp_init();
#endif

  // Enable interrupts on the boot core
  interrupts_enable();

  blkdev_init();
  int vblk_rc = virtio_blk_init();
#ifdef __x86_64__
  (void)ahci_init();
  (void)xhci_init();
#endif
  if (blkdev_count() == 0) {
    uart_puts("Storage initialization failed (no disks found)!\n");
    return;
  }

  // Using the dynamically harvested IRQ slot populated during `virtio_blk_init`
  // scanning, we instruct the GIC Distributor to unmask and forward the device
  // INTID specifically to this runtime.
  if (vblk_rc == 0 && virtio_blk_irq >= 0) {
    gic_enable_interrupt(virtio_blk_irq);
  }
  (void)boot_select_disk();
#ifndef __x86_64__
  /* GX G1: the GPU's IRQ was harvested in virtio_gpu_init() (which runs
     before gic_init); unmask it now that interrupts are enabled, then arm
     the driver's wfi park (a local wake source - the timer tick - exists
     from here on; before this point the wait must stay a spin).  A
     missing GPU leaves virtio_gpu_irq == -1 and the park unarmed. */
  if (virtio_gpu_irq >= 0) {
    gic_enable_interrupt(virtio_gpu_irq);
    virtio_gpu_arm_wait_park();
  }
#endif
  uart_puts("VirtIO Block successfully initialized.\n");

#if defined(__x86_64__) && VGPU3D_SELFTEST
  /* M1 (docs/rimworld-virgl-plan.md): the kernel-only 3D clear + readback
   * gate.  Placed here, not in virtio_gpu_init(), because timer_get_ms()
   * only becomes trustworthy after the first PIT tick has calibrated the
   * TSC -- the probe's submit+readback timing row needs a real clock.
   * virtio_gpu_3d_probe() is a no-op unless VIRTIO_GPU_F_VIRGL was
   * negotiated, so 2D-only boots do not even enter it. */
  virtio_gpu_3d_probe();
#endif

  /* Block-level read cache (docs/blk-cache.md section 7): normal boots
     enable it right after the driver (and before fat16_init, so boot
     reads are cached).  Unit-test mode initializes it from unit_test.c
     AFTER frame_test_suite() so the frame suites keep the pristine pool
     they assert on. */
#ifndef KERNEL_MODE_UNIT_TEST
  blk_cache_init();
  pcache_init();
  {
    extern void vfs_cache_init(void);
    vfs_cache_init();
  }
#endif

  struct part_table pt;
  int probed_ext2_root = 0;
  int root_idx = -1;
#ifdef KERNEL_MODE_UNIT_TEST
  /* Defer mounting ext2 root until unit_test.c after frame_test_suite()
     and fat16_test_suite(), so frame tests see a pristine free-block pool. */
  if (part_probe(boot_part_read, 0, virtio_blk_sectors(), &pt) == 0 &&
      (root_idx = part_find_root_ext2(&pt)) >= 0) {
    extern void unit_test_set_deferred_ext2_root(uint64_t lba, uint64_t nsecs);
    const struct part_entry *rp = &pt.entries[root_idx];
    unit_test_set_deferred_ext2_root(rp->lba_start, rp->lba_count);
    if (pt.esp_idx >= 0) {
      const struct part_entry *ep = &pt.entries[pt.esp_idx];
      if (fat16_init_at(ep->lba_start, ep->lba_count) != 0) {
        uart_puts("FAT-16 ESP initialization failed!\n");
        return;
      }
      uart_puts("FAT-16 ESP filesystem initialized (unit-test deferred ext2 /).\n");
    } else if (fat16_init() != 0) {
      uart_puts("FAT-16 initialization failed!\n");
      return;
    }
  } else {
    if (fat16_init() != 0) {
      uart_puts("FAT-16 initialization failed!\n");
      return;
    }
    uart_puts("FAT-16 filesystem successfully initialized.\n");
  }
#else
  if (part_probe(boot_part_read, 0, virtio_blk_sectors(), &pt) == 0 &&
      (root_idx = part_find_root_ext2(&pt)) >= 0) {
    const struct part_entry *rp = &pt.entries[root_idx];
    int fsck_rc = ext2v_boot_fsck_root(rp->lba_start, rp->lba_count);
    int force_ro = 0;
    if (fsck_rc > 0 && (fsck_rc & EXT4_FSCK_UNFIXED) != 0) {
      int sb_ext4 = rp->has_ext4_sb;
      uint16_t s_errors = 0;
      (void)ext2v_part_sb_info(rp->lba_start, rp->lba_count, &sb_ext4, &s_errors);
      if (s_errors == 3u) {
        uart_puts(sb_ext4 ? "[FSCK] / (ext4): unfixed errors with s_errors=panic; halting.\n"
                          : "[FSCK] / (ext2): unfixed errors with s_errors=panic; halting.\n");
        extern void halt(void);
        halt();
      }
      uart_puts(sb_ext4 ? "[FSCK] / (ext4): mounting read-only due to unfixed errors\n"
                        : "[FSCK] / (ext2): mounting read-only due to unfixed errors\n");
      force_ro = 1;
    } else if (fsck_rc < 0) {
      uart_puts("[FSCK] root check reported fatal error; attempting read-only mount.\n");
      force_ro = 1;
    }
    struct vfs_mount *rm = force_ro
        ? ext2v_init_root_ro(rp->lba_start, rp->lba_count)
        : ext2v_init_root(rp->lba_start, rp->lba_count);
    if (rm) {
      probed_ext2_root = 1;
      int is_ext4 = rp->has_ext4_sb;
      int is_ro = force_ro;
      (void)ext2v_root_info(&is_ext4, &is_ro, 0);
      if (is_ro) {
        uart_puts(is_ext4 ? "ext4 root filesystem mounted read-only at '/'.\n"
                          : "ext2 root filesystem mounted read-only at '/'.\n");
      } else {
        uart_puts(is_ext4 ? "ext4 root filesystem mounted at '/'.\n"
                          : "ext2 root filesystem mounted at '/'.\n");
      }
      if (pt.esp_idx >= 0) {
        const struct part_entry *ep = &pt.entries[pt.esp_idx];
        struct boot_esp_ctx ectx = { ep->lba_start, ep->lba_count };
        struct ext2_dev esp_dev;
        esp_dev.ctx = &ectx;
        esp_dev.read = boot_esp_part_read;
        esp_dev.write = 0;
        esp_dev.rwv = 0;
        esp_dev.nsectors = ep->lba_count;
        (void)fat16_boot_fsck_bpb(&esp_dev, boot_esp_fsck_log);
        if (fat16_init_at(ep->lba_start, ep->lba_count) == 0) {
          uart_puts("FAT-16 ESP filesystem initialized.\n");
        } else {
          uart_puts("FAT-16 ESP initialization failed (non-fatal).\n");
        }
      }
    } else {
      uart_puts("ext4/ext2 root initialization failed!\n");
      return;
    }
  } else {
    if (fat16_init() != 0) {
      uart_puts("FAT-16 initialization failed!\n");
      return;
    }
    uart_puts("FAT-16 filesystem successfully initialized.\n");
  }
#endif

  /* VFS routing table: mounts "/" as FAT16 if not already ext2, plus /tmp and /EXT. */
  vfs_init();

  if (probed_ext2_root && fat16_is_mounted()) {
    (void)vfs_mkdir("/boot");
    (void)vfs_mount_register(VFS_FS_FAT16, "/boot", "fat16_esp", VFS_MNT_CI,
                             fat16_get_vfs_ops(), 0);
    uart_puts("FAT-16 ESP mounted at '/boot'.\n");
  }

#if !defined(KERNEL_MODE_UNIT_TEST) && !defined(KERNEL_MODE_TEST)
  {
    static const char im_paths[3][24] = {
      "/boot/boot/INSTALL.MODE",
      "/boot/INSTALL.MODE",
      "/INSTALL.MODE"
    };
    struct file imf;
    const char *im_path = im_paths[0];
    int im_rc = -1;
    for (int pi = 0; pi < 3; pi++) {
      volatile uint8_t *zimf = (volatile uint8_t *)&imf;
      for (unsigned z = 0; z < sizeof(imf); z++) zimf[z] = 0;
      im_path = im_paths[pi];
      im_rc = vfs_open(im_path, 0, 0, &imf);
      if (im_rc == 0) break;
    }
    if (im_rc == 0) {
      g_installer_mode = 1;
      char im_buf[512];
      struct vfs_mount *imm = imf.vfs_mnt ? imf.vfs_mnt : vfs_resolve_mount(im_path, 0);
      int n = (imm && imm->ops && imm->ops->read)
                  ? imm->ops->read(imm, &imf, im_buf, sizeof(im_buf) - 1)
                  : 0;
      if (imm && imm->ops && imm->ops->close) imm->ops->close(imm, &imf);
      if (n > 0) {
        im_buf[n] = '\0';
        boot_parse_tokens(im_buf);
      }
      uart_puts("[BOOT] Installer mode triggered via ");
      uart_puts(im_path);
      uart_puts("\n");
    }
  }
#endif

  /* Portable swap subsystem & MMU swap-slot teardown safety callback. */
  swap_init();
  vm_arch_register_swap_free_cb(swap_free_slot_u64);
#ifndef KERNEL_MODE_UNIT_TEST
  (void)vm_swap_init();
  {
    int sw_rc = swap_init_auto();
    if (sw_rc == 0) {
      uart_puts("[SWAP] page-file / swap backing activated.\n");
    } else {
      uart_puts("[SWAP] auto-activate skipped (rc=");
      print_int(sw_rc);
      uart_puts(")\n");
    }
  }
  vm_kswapd_start();
#endif

  net_init();
  if (virtio_net_init() == 0) {
    uart_puts("VirtIO Network successfully initialized.\n");
    net_refresh_mac();
    gic_enable_interrupt(virtio_net_irq);
#ifndef KERNEL_MODE_UNIT_TEST
    dhcp_init();
#endif
  } else {
    uart_puts("VirtIO Network initialization failed!\n");
  }

  /* C4-audio (docs/cp-audio.md): virtio-sound + the /dev/snd ALSA nodes.
     Silent when no device is attached (every default QEMU line). */
  {
    extern void linux_snd_init(void);
    linux_snd_init();
  }

#if defined(__x86_64__) && !defined(KERNEL_MODE_UNIT_TEST)
  /* AD102 GPU + GSP-RM + VRAM/MMU/BAR/Channels/Sync/DRM subsystem.
   * Safe no-op when no NVIDIA PCIe GPU is attached. */
  {
    extern int nv_vram_init(uint64_t usable_base, uint64_t usable_size);
    extern int nv_vram_init_regions(const struct nv_fb_region *regs, uint32_t count);
    extern int nv_bar_init(void);
    extern int nv_sync_init(void);
    extern int nv_chan_init_subsystem(void);
    extern int nv_chan_selftest_ce(void);
    if (nv_init() == 0) {
      const struct nv_hw_info *hw = nv_get_hw_info();
      if (hw) {
        if (hw->fb_region_nr > 0)
          (void)nv_vram_init_regions(hw->fb_regions, hw->fb_region_nr);
        else if (hw->vram_usable_size > 0)
          (void)nv_vram_init(hw->vram_usable_base, hw->vram_usable_size);
      }
      (void)nv_bar_init();
      (void)nv_sync_init();
      (void)nv_chan_init_subsystem();
      (void)nv_chan_selftest_ce();
    }
  }
#endif
#ifdef __x86_64__
  // Start the Remote PCIe sharing subsystem (RDMA over UDP).
  // Reads opt/pcishare from QEMU fw_cfg; if not present returns immediately.
  // If configured as host, spawns the provider loop as a kernel process so
  // the desktop (or other modes) continue loading without blocking.
  {
    extern void net_rdma_init(void);
    net_rdma_init();
  }
#endif

  // -----------------------------------------------------------------------
  // Parallel Boot: Load programs into the scheduler based on the mode.
  // Secondary cores are already spinning in start_scheduler() and will
  // pick these up as soon as they are marked READY.
  // -----------------------------------------------------------------------
  uart_puts("\n--- Parallel Program Loading ---\n");

#ifdef KERNEL_MODE_UNIT_TEST
  uart_puts("Mode: UNIT_TEST - Running Kernel Unit Tests...\n");
  extern void run_all_unit_tests(void);
  run_all_unit_tests();
#elif defined(KERNEL_MODE_TEST)
  uart_puts("Mode: TEST - Running automated tests...\n");
  /* The test wave loads in a kernel thread (test_wave_loader).  Loading
     inline would deadlock: a load waits for a physical block when the
     pool is full (and always keeps WAVE_LOAD_RESERVE blocks free for
     child spawns), but blocks are only freed by tests exiting, and tests
     only run once the scheduler is started — which used to happen after
     the inline loads.  As a thread, the loader waits while the rest of
     the suite runs. */
  process_create_kernel_nowait_named(test_wave_loader, 0, "[kwave]");
#ifdef HB_GB013_EXEC_AVAILABLE
  /* GB-013 compat exec leg merged: load and run the static-PIE SDL test app
     and assert its drawn+echo output.  Wired by the GB-013 executor (no-op
     until that lands; this branch is compiled out today). */
  uart_puts("[GB-032] SDL test-app exec: START\n");
  load_and_run_program_in_scheduler_args("SDLAPP.BIN", -1, -1, -1, -1, 0);
#else
  /* GB-013 compat exec leg is NOT open yet: a demonstrated SKIP with a
     reason — never a silent or fabricated PASS.  The app and its static-PIE
     ELF properties are already proven on the host (sdl_test_app_test_host,
     in host_tests); only the exec leg (running it inside the OS) is gated. */
  uart_puts("[GB-032] SDL test-app exec: SKIP (GB-013 compat exec leg not "
            "open; app + static-PIE ELF props proven on host by "
            "sdl_test_app_test_host)\n");
#endif
#elif defined(KERNEL_MODE_DYN_TEST)
  /* docs/shared-libs.md §10: boot every program tools/dyn-migrate.sh converted.
   * One process each, no arguments: the smoke is "does it start, trap, and
   * exit without a fault" — an argument-hungry tool prints usage or reads a
   * closed stdin and exits, which is exactly the path we want exercised. */
  uart_puts("Mode: DYN_TEST - booting converted userland\n");
  {
#include "dyn_list.h"
    unsigned nd = (unsigned)(sizeof(dyn_smoke_names) / sizeof(dyn_smoke_names[0]));
    for (unsigned i = 0; i < nd; i++) {
      if (!dyn_smoke_names[i][0])
        continue;
      uart_puts("dyn_test: ");
      uart_puts(dyn_smoke_names[i]);
      uart_puts("\n");
      load_and_run_program_in_scheduler(dyn_smoke_names[i], -1, -1, -1, -1);
    }
  }
#elif defined(KERNEL_MODE_SO_TEST)
  /* docs/shared-libs.md §5.5 pilot: boot ONLY HDYN.BIN, which is an ET_DYN
     executable whose PT_INTERP is /LDHOBBY.SO.  The kernel maps the program,
     maps the interpreter into USER_LIB slot 0, writes struct hb_start and
     enters the interpreter; the interpreter maps LIBC.SO and jumps to the
     program.  One program only, so the first failure is the first thing on
     the serial log. */
  uart_puts("Mode: SO_TEST - booting the dynamic-linking pilot HDYN.BIN\n");
  load_and_run_program_in_scheduler("HDYN.BIN", -1, -1, -1, -1);
  /* The first REAL conversion: `ls`, same source, no static libc (7 KB vs
   * 46 KB).  Loading it alongside the pilot also makes the shared page cache
   * observable end to end — two processes mapping the same LIBC.SO. */
  load_and_run_program_in_scheduler("LSDYN.BIN", -1, -1, -1, -1);
  /* cat, dynamically linked, reading a real file — and the third mapper of
   * LIBC.SO, which is what makes the page-cache evidence (file_obj.c "so
   * cache: ... refs=N") meaningful. */
  load_and_run_program_in_scheduler_args("CATDYN.BIN", -1, -1, -1, -1, "E2E.TXT");
#elif defined(KERNEL_MODE_LO_TEST)
  uart_puts("Mode: LO_TEST - Running LibreOffice E2E automated test suite...\n");
  load_and_run_program_in_scheduler("LO_TEST.BIN", -1, -1, -1, -1);
#elif defined(KERNEL_MODE_DESKTOP_TEST)
  uart_puts("Mode: DESKTOP_TEST - Launching desktop in test mode...\n");
  load_and_run_program_in_scheduler("EDITOR_T.BIN", -1, -1, -1, -1);
#elif defined(KERNEL_MODE_APPS_TEST)
  uart_puts("Mode: APPS_TEST - Launching desktop app harness...\n");
  load_and_run_program_in_scheduler("APPS_T.BIN", -1, -1, -1, -1);
#elif defined(KERNEL_MODE_PONG_TEST)
  uart_puts("Mode: PONG_TEST - Launching Pong test wrapper...\n");
  load_and_run_program_in_scheduler("PONG_T.BIN", -1, -1, -1, -1);
#elif defined(KERNEL_MODE_FILEDIALOG_TEST)
  uart_puts("Mode: FILEDIALOG_TEST - Launching file dialog arrow key test...\n");
  load_and_run_program_in_scheduler("FILEDIAL.BIN", -1, -1, -1, -1);
#elif defined(KERNEL_MODE_JSC)
  /* WK-1 M3: single-program jsc smoke.  Boots ONLY JSC.BIN
     (the statically linked WebKit jsc shell, fork-built) with the smoke
     script SMOKE.JS as argv[1]; both files must be on the boot disk (the
     fork-side minimal-disk recipe assembles kernel + JSC.BIN + SMOKE.JS
     only).  fd 1/2 are unset -> the console-fd fallback (0002) relays
     jsc's stdout/stderr to the serial console. */
  uart_puts("Mode: JSC - Running WebKit jsc smoke (WK-1 M3)...\n");
  load_and_run_program_in_scheduler_args("JSC.BIN", -1, -1, -1, -1, "SMOKE.JS");
#elif defined(KERNEL_MODE_BIGLOAD)
  /* L8 x64-loadfix lane (repro): single ~30 MB v2 load before the
     scheduler — mirrors MODE=jsc's first load without the WebKit assets.
     The image never runs; the load itself is what must not fault. */
  uart_puts("Mode: BIGLOAD - single 30MB v2 load repro...\n");
  load_and_run_program_in_scheduler_args("BIG.BIN", -1, -1, -1, -1, 0);
#elif defined(KERNEL_MODE_WEBPROC)
  /* WK-3 (draft 0003): single-program headless WebProcess boot.  Boots ONLY
     WEBPROC.BIN (the statically linked WebKit WebProcess, fork-built, with
     the fork-side --wk3-driver headless driver) and passes "--wk3-driver";
     the driver needs the FIX01.HTM fixture + probe files on the boot disk.
     fd 1/2 are unset -> the console-fd fallback relays stdout/stderr to
     the serial console. */
  uart_puts("Mode: WEBPROC - Running headless WebProcess (WK-3)...\n");
  load_and_run_program_in_scheduler_args("WEBPROC.BIN", -1, -1, -1, -1,
                                         "--wk3-driver");
#elif defined(KERNEL_MODE_SELFHOST)
  /* Self-hosting (docs/selfhost/acceptance.md §5.2/5.3, primary drive):
     single-program boot that launches ONLY SELFHOST.BIN — the in-OS
     acceptance build driver — with NO desktop.  The driver's stdout/stderr
     are fd 1/2 unset -> the console-fd fallback (fs.c file_write 0002 ->
     console_write_user) relays them to the SERIAL console, so every
     [SELFHOST] phase= marker (echoed by the driver and by the in-OS build
     tools it spawns) lands in the serial capture.  argv[1] is the driver
     script (SELFHOST.RUN's <phase>|<tool>|<args> format, acceptance §5.3);
     the driver defaults to /SRC/SELFHOST.RUN when absent.  The driver ends
     with [SELFHOST] ACCEPTANCE-COMPLETE or a staged failure marker, exits,
     all processes drain, and the boot core falls through to the clean
     halt below. */
  uart_puts("Mode: SELFHOST - Running in-OS acceptance build driver...\n");
  load_and_run_program_in_scheduler_args("SELFHOST.BIN", -1, -1, -1, -1,
                                         "/SRC/SELFHOST.RUN");
#elif defined(KERNEL_DESKTOP_ICEWM)
  if (g_installer_mode) {
    launch_installer_mode(gpu_ok);
  } else {
    /* icewm.md §4.5 (DESKTOP=icewm): the X11 session launcher replaces the
       native desktop.  XSESSION.BIN starts XHOBBY.BIN + IceWM and itself
       falls back to DESKTOP.BIN when the X session dies; if XSESSION.BIN
       cannot even be loaded (disk built without the icewm payload) the
       kernel launches the native desktop directly, so the user is never
       left on a black screen. */
    uart_puts("Mode: DESKTOP (icewm) - Launching X session...\n");
    int init_pid = load_and_run_program_in_scheduler("XSESSION.BIN", -1, -1, -1, -1);
    if (init_pid < 0) {
      uart_puts("[XSESS] kernel: XSESSION.BIN failed to load; "
                "launching DESKTOP.BIN\n");
      init_pid = load_and_run_program_in_scheduler("DESKTOP.BIN", -1, -1, -1, -1);
    }
    if (init_pid > 0)
      process_set_protected_init(init_pid);
  }
#else
  if (g_installer_mode) {
    launch_installer_mode(gpu_ok);
  } else {
    uart_puts("Mode: DESKTOP - Launching desktop...\n");
    int init_pid = load_and_run_program_in_scheduler("DESKTOP.BIN", -1, -1, -1, -1);
    if (init_pid > 0)
      process_set_protected_init(init_pid);
  }
#endif

  // Join the other cores in the scheduler
  extern volatile int scheduler_started;
  scheduler_started = 1;
  start_scheduler();

#ifdef __x86_64__
  (void)nv_gsp_unload();
#endif
  ext2v_shutdown_all();
  uart_puts("System halt.\n");
  extern void halt(void);
  halt();
}

/**
 * Entry point for secondary CPU cores.
 * Sets up core-local MMU, GIC, and timer, then enters the scheduler.
 */
#ifdef __x86_64__
void secondary_main(uint32_t cpu) {
  // Acknowledge to boot core that we have started and read our parameters
  extern volatile int smp_core_ready;
  smp_core_ready = 1;

  // 1. Initialize local MMU
  extern void mmu_init_core_with_id(uint32_t cpu);
  mmu_init_core_with_id(cpu);
#else
void secondary_main(void) {
  // 1. Initialize local MMU
  mmu_init_core();
#endif

  // 2. Initialize local GIC CPU interface
  gic_init_cpu();

  // 3. Enable local timer
  timer_init();

  // 4. Enable interrupts
  interrupts_enable();

#if defined(__x86_64__) && defined(PANIC_IPI_TEST)
  /* GB-207: tell the boot core this CPU can take the test IPI. */
  extern volatile int gb207_cpu1_ready;
  if (cpu == 1)
    gb207_cpu1_ready = 1;
#endif

  // 5. Enter scheduler
  start_scheduler();
}
