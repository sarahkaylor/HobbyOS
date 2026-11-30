#ifndef NV_INTERNAL_H
#define NV_INTERNAL_H

#include <stdint.h>
#include "nv_priv.h"

#ifdef __x86_64__

/*
 * nv_internal.h - Private declarations shared among the low-level hardware
 * bring-up modules (nv_pci.c, nv_vbios.c, nv_falcon.c, nv_fsp.c, nv_gsp.c,
 * nv_gsp_rpc.c).
 */

static constexpr uint64_t NV_US_PER_MS          = 1000ULL;
static constexpr uint64_t NV_CPU_CACHELINE_SIZE = 64ULL;
static constexpr uint64_t NV_CPU_CACHELINE_MASK = NV_CPU_CACHELINE_SIZE - 1ULL;

/* Kernel utility forward declarations (defined in arch/x64 or kernel lib). */
void uart_puts(const char *s);
void uart_print_hex(uint64_t val);
void print_int(int val);
void *memset(void *s, int c, uint64_t n);
void *memcpy(void *dest, const void *src, uint64_t n);

static inline void nv_udelay(uint64_t us) {
  extern uint64_t timer_get_us(void);
  uint64_t start = timer_get_us();
  while ((timer_get_us() - start) < us)
    __asm__ volatile("pause");
}

static inline void nv_mdelay(uint64_t ms) {
  nv_udelay(ms * NV_US_PER_MS);
}

/*
 * Flush CPU cache lines covering a host DMA buffer to system memory so the
 * GPU / GSP RISC-V core observes updated descriptors even on non-snooped paths.
 */
static inline void nv_clflush_range(const void *ptr, uint64_t len) {
  if (!ptr || !len)
    return;
  uintptr_t p = (uintptr_t)ptr & ~NV_CPU_CACHELINE_MASK;
  uintptr_t end = (uintptr_t)ptr + len;
  __asm__ volatile("mfence" ::: "memory");
  for (; p < end; p += NV_CPU_CACHELINE_SIZE)
    __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
  __asm__ volatile("mfence" ::: "memory");
}

/* Shared mutable hardware info owned by nv_pci.c */
extern struct nv_hw_info g_nv_hw;

/* Contiguous physical DMA allocation helpers (backed by frame_alloc_contig) */
struct nv_dma_buf {
  uint8_t *virt;
  uint64_t phys;
  uint32_t size;
  uint32_t pages;
};

int nv_dma_alloc(struct nv_dma_buf *buf, uint32_t size);
void nv_dma_free(struct nv_dma_buf *buf);

/* PCIe + MSI + IRQ plumbing (nv_pci.c) */
int nv_pci_probe_and_init(void);
uint32_t nv_pci_read_cfg32(uint8_t off);
uint32_t nv_pci_pcie_link_cap(void);
uint16_t nv_pci_pcie_link_sta(void);
uint32_t nv_pci_cfg_mirror_base(void);
uint32_t nv_pci_cfg_mirror_size(void);
uint32_t nv_vfn_leaf_count(void);
uint32_t nv_vfn_tree_mask(void);
void nv_pci_quiesce(void);
void nv_intr_register_gsp(uint32_t gsp_stall_vec);
void nv_intr_register_nonstall_vecs(const uint32_t *vecs, uint32_t count);

/* GSP IRQ completion notification hook (implemented in nv_gsp_rpc.c) */
void nv_gsp_irq_notify(void);

/* VBIOS extraction & FWSEC descriptor parsing (nv_vbios.c) */
struct nv_vbios_info {
  uint8_t *data;
  uint32_t size;
  uint32_t pages;
  /* Multi-image PROM ROM translation: offsets >= image0_size live at imaged_addr. */
  uint32_t image0_size;
  uint32_t imaged_addr;
  uint32_t bit_offset;
  uint32_t fwsec_desc_off;
};

int nv_vbios_init(struct nv_vbios_info *vbios);
void nv_vbios_fini(struct nv_vbios_info *vbios);
int nv_fwsec_run_frts(struct nv_vbios_info *vbios, uint64_t frts_addr,
                      uint32_t frts_size);

/* Falcon / SEC2 / GSP hardware register bases (BAR0-relative) and memory types */
static constexpr uint32_t NV_FLCN_GSP_BASE  = 0x110000U;
static constexpr uint32_t NV_FLCN_SEC2_BASE = 0x840000U;

static constexpr int NV_FLCN_MEM_IMEM = 0;
static constexpr int NV_FLCN_MEM_DMEM = 1;

int nv_falcon_reset_and_enable(uint32_t base, int is_sec2);
int nv_falcon_disable(uint32_t base, int is_sec2);
int nv_falcon_dma_write(uint32_t base, const void *data, uint64_t phys_base,
                        uint32_t img_off, int mem_type, uint32_t flcn_off,
                        uint32_t len, int sec);
int nv_falcon_boot_hs(uint32_t base, uint32_t addr2_off,
                      uint32_t dmem_sign, uint16_t engine_id, uint8_t ucode_id,
                      uint32_t boot_addr, uint32_t mbox0_in, uint32_t mbox1_in,
                      uint32_t *mbox0_out, uint32_t *mbox1_out, uint32_t timeout_ms);
int nv_gsp_riscv_active(void);
int nv_gsp_riscv_halted(void);

/* Hopper/Blackwell FSP (Foundation Security Processor) COT boot (nv_fsp.c) */
static constexpr uint32_t NV_FSP_COT_HASH_SIZE_BYTES      = 48U;  /* SHA-384 */
static constexpr uint32_t NV_FSP_COT_PKEY_SIZE_GH100      = 384U; /* RSA-3K */
static constexpr uint32_t NV_FSP_COT_SIG_SIZE_GH100       = 384U; /* RSA-3K */
static constexpr uint32_t NV_FSP_COT_PKEY_SIZE_BLACKWELL  = 97U;  /* ECDSA P-384 */
static constexpr uint32_t NV_FSP_COT_SIG_SIZE_BLACKWELL   = 96U;  /* ECDSA P-384 */

int nv_fsp_wait_secure_boot(void);
int nv_fsp_verify_fmc_sizes(uint32_t hash_len, uint32_t pkey_len, uint32_t sig_len);
int nv_fsp_boot_gsp_fmc(uint64_t boot_args_phys, uint32_t rsvd_size,
                        uint64_t fmc_img_phys, const uint8_t *hash,
                        uint32_t hash_len, const uint8_t *pkey,
                        uint32_t pkey_len, const uint8_t *sig,
                        uint32_t sig_len);

/* GSP-RM boot & RPC layer (nv_gsp.c / nv_gsp_rpc.c) */
int nv_gsp_init(struct nv_vbios_info *vbios);
int nv_gsp_rpc_init(struct nv_dma_buf *shm_buf, uint32_t cmdq_off,
                    uint32_t msgq_off, uint32_t q_size);
void *nv_gsp_rpc_get(uint32_t fn, uint32_t payload_len);
void *nv_gsp_rpc_push_reply(void *payload, int wait_reply, uint32_t expected_len,
                            uint32_t *actual_len, int *err_out);
void nv_gsp_rpc_done(void *payload);
int nv_gsp_poll_msg(uint32_t fn, uint32_t timeout_ms);
void nv_gsp_drain_events(void);
void nv_gsp_rpc_dump_queues(void);
int nv_gsp_seq_core_resume(void);

#endif /* __x86_64__ */
#endif /* NV_INTERNAL_H */
