#ifndef GIC_H
#define GIC_H

#include <stdint.h>

/**
 * Initializes the Generic Interrupt Controller (GIC).
 * This sets up both the Distributor and the CPU Interface.
 */
void gic_init(void);

/**
 * Enables a specific interrupt ID in the GIC Distributor.
 */
void gic_enable_interrupt(uint32_t intid);

/**
 * Acknowledges the highest priority pending interrupt.
 *
 * Returns:
 *   The Interrupt ID (INTID).
 */
uint32_t gic_acknowledge_interrupt(void);

/**
 * Signals the End of Interrupt (EOI) for the specified interrupt ID.
 */
void gic_end_interrupt(uint32_t intid);

#ifdef __x86_64__
/* x86_64 Local APIC helpers (transparently use x2APIC MSRs when enabled,
 * falling back to legacy xAPIC MMIO when CPUID.01H:ECX[21] is absent). */
int lapic_is_x2apic(void);
uint32_t lapic_read(uint32_t reg_off);
void lapic_write(uint32_t reg_off, uint32_t val);
uint32_t lapic_get_id(void);
void lapic_send_eoi(void);
void lapic_send_ipi(uint32_t dest_apic_id, uint32_t icr_lo);
void lapic_send_ipi_all_excl_self(uint32_t vector);
void kvm_pv_eoi_stats_drain(uint64_t *fast_out, uint64_t *slow_out);
#endif

#endif // GIC_H
