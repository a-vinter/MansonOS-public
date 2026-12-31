#ifndef MANSON_APIC_H
#define MANSON_APIC_H

#include <manson/types.h>

bool apic_init_global(void);
bool apic_init_local(void);
volatile uint32_t *apic_mmio(void);
uint32_t apic_read_reg(uint32_t reg);
void apic_write_reg(uint32_t reg, uint32_t value);
bool apic_is_x2apic(void);
bool ioapic_init_legacy(void);
bool ioapic_platform_selftest(void);
void apic_eoi(void);
void apic_send_ipi(uint32_t lapic_id, uint8_t vector);
void apic_broadcast_ipi(uint8_t vector, bool include_self);

#endif
