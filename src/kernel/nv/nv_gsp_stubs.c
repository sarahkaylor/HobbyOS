/*
 * nv_gsp_stubs.c - Weak fallback stubs for @gsp's nv_priv.h symbols.
 *
 * Allows swarm-gpu-core's x86_64 build and unit tests to link cleanly before
 * @gsp's nv_pci.c / nv_gsp.c / nv_intr.c are merged. Once @gsp is linked in,
 * strong symbols in @gsp override every stub here automatically.
 */

#ifdef __x86_64__

#include "nv_priv.h"
#include "errno.h"

__attribute__((weak)) int nv_init(void) {
  return -ENODEV;
}

__attribute__((weak)) const struct nv_hw_info *nv_get_hw_info(void) {
  return 0;
}

__attribute__((weak)) uint32_t nv_rd32(uint32_t reg) {
  (void)reg;
  return 0xFFFFFFFFU;
}

__attribute__((weak)) void nv_wr32(uint32_t reg, uint32_t val) {
  (void)reg;
  (void)val;
}

__attribute__((weak)) uint32_t nv_mask32(uint32_t reg, uint32_t mask, uint32_t val) {
  (void)reg;
  (void)mask;
  (void)val;
  return 0;
}

__attribute__((weak)) uint64_t nv_rd64(uint32_t reg) {
  (void)reg;
  return 0xFFFFFFFFFFFFFFFFULL;
}

__attribute__((weak)) void nv_wr64(uint32_t reg, uint64_t val) {
  (void)reg;
  (void)val;
}

__attribute__((weak)) uint64_t nv_ptimer_read(void) {
  return 0;
}

__attribute__((weak)) void nv_pramin_write(uint64_t fb_offset, const void *src, uint32_t len) {
  (void)fb_offset;
  (void)src;
  (void)len;
}

__attribute__((weak)) void nv_pramin_read(uint64_t fb_offset, void *dst, uint32_t len) {
  (void)fb_offset;
  (void)dst;
  (void)len;
}

__attribute__((weak)) void nv_pramin_zero(uint64_t fb_offset, uint64_t len) {
  (void)fb_offset;
  (void)len;
}

__attribute__((weak)) int nv_gsp_rm_alloc(uint32_t hClient, uint32_t hParent, uint32_t hObject,
                                          uint32_t hClass, void *params, uint32_t params_len) {
  (void)hClient;
  (void)hParent;
  (void)hObject;
  (void)hClass;
  (void)params;
  (void)params_len;
  return -ENODEV;
}

__attribute__((weak)) int nv_gsp_rm_ctrl(uint32_t hClient, uint32_t hObject, uint32_t cmd,
                                         void *params, uint32_t params_len) {
  (void)hClient;
  (void)hObject;
  (void)cmd;
  (void)params;
  (void)params_len;
  return -ENODEV;
}

__attribute__((weak)) int nv_gsp_rm_free(uint32_t hClient, uint32_t hParent, uint32_t hObject) {
  (void)hClient;
  (void)hParent;
  (void)hObject;
  return -ENODEV;
}

__attribute__((weak)) int nv_gsp_update_bar_pde(uint32_t bar_idx, uint64_t entry_val, int page_shift) {
  (void)bar_idx;
  (void)entry_val;
  (void)page_shift;
  return -ENODEV;
}

__attribute__((weak)) int nv_perf_boost(int enable) {
  (void)enable;
  return -ENODEV;
}

__attribute__((weak)) int nv_intr_enable_nonstall(void) {
  return -ENODEV;
}

__attribute__((weak)) void nv_msi_register_sync_cb(nv_msi_sync_cb_t cb) {
  (void)cb;
}

__attribute__((weak)) void nv_msi_irq_handler(void) {
}

__attribute__((weak)) void nv_gsp_dump_logs(void) {
}

__attribute__((weak)) void nv_gsp_log_clocks(const char *tag) {
  (void)tag;
}

#endif /* __x86_64__ */
