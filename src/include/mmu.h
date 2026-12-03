#ifndef MMU_H
#define MMU_H

#include <stdint.h>

#include "arch/mmu.h"

struct addr_space;

/**
 * Creates an ARMv8-A / x86_64 Level 2 Block Descriptor (2MB) for user-space memory.
 * Configures attributes: Normal memory, User Read/Write, PXN=1 (ARM64) / US+RW+PS (x86_64).
 *
 * Parameters:
 *   phys_addr - The physical address to map.
 *
 * Returns:
 *   The 64-bit descriptor value ready for insertion into a page table.
 */
uint64_t mmu_make_user_block_desc(uint64_t phys_addr);

/* ---------------------------------------------------------------------
 * Portable Swap PTE Encoding (shared identically by ARM64 & x86_64).
 *
 * On both architectures, bit 0 == 0 marks a leaf PTE as non-present /
 * invalid so hardware faults on access and ignores bits [63:1]:
 *   Bit  0      : 0 (not present / invalid)
 *   Bit  1      : 1 (MMU_SWAP_PTE_BIT — distinguishes swap PTE from 0)
 *   Bits [4:2]  : saved prot  (3 bits: VM_PROT_READ/WRITE/EXEC)
 *   Bits [8:5]  : saved kind  (4 bits: VMK_*)
 *   Bits [11:9] : saved flags (3 bits: MMU_SWAP_F_*)
 *   Bits [59:12]: swap slot   (48-bit 1-based slot ID)
 *   Bits [63:60]: 0 (reserved)
 * ------------------------------------------------------------------- */

#define MMU_SWAP_PTE_BIT     (1ULL << 1)
#define MMU_SWAP_PROT_SHIFT  2
#define MMU_SWAP_PROT_MASK   0x7ULL
#define MMU_SWAP_KIND_SHIFT  5
#define MMU_SWAP_KIND_MASK   0xFULL
#define MMU_SWAP_FLAGS_SHIFT 9
#define MMU_SWAP_FLAGS_MASK  0x7ULL
#define MMU_SWAP_SLOT_SHIFT  12
#define MMU_SWAP_SLOT_MASK   0x0000FFFFFFFFFFFFULL

#define MMU_SWAP_F_COW       0x1u
#define MMU_SWAP_F_SHARED    0x2u

static inline int mmu_pte_is_present(uint64_t pte) {
  return (pte & 1ULL) != 0ULL;
}

static inline int mmu_pte_is_swap(uint64_t pte) {
  return (pte & 3ULL) == MMU_SWAP_PTE_BIT;
}

static inline int mmu_pte_is_none(uint64_t pte) {
  return pte == 0ULL;
}

static inline uint64_t mmu_make_swap_pte(uint64_t slot, uint16_t prot,
                                         uint16_t kind, uint8_t flags) {
  return MMU_SWAP_PTE_BIT |
         (((uint64_t)prot & MMU_SWAP_PROT_MASK) << MMU_SWAP_PROT_SHIFT) |
         (((uint64_t)kind & MMU_SWAP_KIND_MASK) << MMU_SWAP_KIND_SHIFT) |
         (((uint64_t)flags & MMU_SWAP_FLAGS_MASK) << MMU_SWAP_FLAGS_SHIFT) |
         ((slot & MMU_SWAP_SLOT_MASK) << MMU_SWAP_SLOT_SHIFT);
}

static inline uint64_t mmu_swap_pte_slot(uint64_t pte) {
  return (pte >> MMU_SWAP_SLOT_SHIFT) & MMU_SWAP_SLOT_MASK;
}

static inline uint16_t mmu_swap_pte_prot(uint64_t pte) {
  return (uint16_t)((pte >> MMU_SWAP_PROT_SHIFT) & MMU_SWAP_PROT_MASK);
}

static inline uint16_t mmu_swap_pte_kind(uint64_t pte) {
  return (uint16_t)((pte >> MMU_SWAP_KIND_SHIFT) & MMU_SWAP_KIND_MASK);
}

static inline uint8_t mmu_swap_pte_flags(uint64_t pte) {
  return (uint8_t)((pte >> MMU_SWAP_FLAGS_SHIFT) & MMU_SWAP_FLAGS_MASK);
}

/* ---------------------------------------------------------------------
 * Portable Arch MMU Primitives for Swap & Page Aging (ARM64 + x86_64).
 * ------------------------------------------------------------------- */

/* Walk PTE slot without requiring Present bit: returns 0 + *pte_out when
 * the leaf is present OR a swap PTE; returns -1 (and *pte_out = 0) when
 * unmapped or an intermediate table is absent. */
int vm_arch_walk_raw(struct addr_space *as, uint64_t va, uint64_t *pte_out);

/* Install swap_pte at va (replacing an existing present/swap leaf or an
 * absent slot, allocating intermediate page tables if needed for fork()).
 * Flushes va locally (inner-shareable broadcast on ARM64; caller runs
 * vm_arch_shootdown(as) unlocked on x86_64).
 * If old_phys_out != NULL, receives the replaced private physical frame
 * (0 if previously absent, swap, or SHARED) without freeing it.
 * Returns 0 on success, -1 on invalid VA/swap_pte or table alloc OOM. */
int vm_arch_set_swap_pte(struct addr_space *as, uint64_t va, uint64_t swap_pte,
                         uint64_t *old_phys_out);

/* If va holds a swap PTE, clear it to 0 and return the old swap PTE;
 * otherwise return 0 without modifying the PTE. */
uint64_t vm_arch_clear_swap_pte(struct addr_space *as, uint64_t va);

/* Table-skipping range scan over [va, end) that clears every swap PTE and
 * invokes on_swap(ctx, swap_pte) for each. Returns number of swap PTEs cleared. */
int vm_arch_swap_collect_and_clear(struct addr_space *as, uint64_t va,
                                   uint64_t end,
                                   void (*on_swap)(void *ctx, uint64_t swap_pte),
                                   void *ctx);

/* Register a non-blocking safety-net callback invoked by unmap/zap/pt_drain/
 * teardown if a swap PTE is still present when a leaf or table is destroyed. */
void vm_arch_register_swap_free_cb(void (*cb)(uint64_t slot));

/* Clock / second-chance page aging.
 * Returns 1 if the bit was set (and has now been cleared + local/broadcast TLB
 * flushed), 0 if present and already clear, -1 if not present. */
int vm_arch_test_and_clear_accessed(struct addr_space *as, uint64_t va);
int vm_arch_test_and_clear_dirty(struct addr_space *as, uint64_t va);

/* Read-only leaf predicates for present leaves returned by vm_arch_walk /
 * vm_arch_walk_raw. */
int vm_arch_leaf_is_shared(uint64_t leaf);
int vm_arch_leaf_is_writable(uint64_t leaf);
int vm_arch_leaf_accessed(uint64_t leaf);
int vm_arch_leaf_dirty(uint64_t leaf);

#endif // MMU_H
