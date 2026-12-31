#ifndef MANSON_INTERRUPT_H
#define MANSON_INTERRUPT_H

#include <manson/types.h>
#include <manson/compiler.h>

#define MANSON_IST_NMI 1
#define MANSON_IST_DOUBLE_FAULT 2
#define MANSON_IST_MACHINE_CHECK 3
#define MANSON_DYNAMIC_IRQ_FIRST 64
#define MANSON_DYNAMIC_IRQ_COUNT 64

typedef void (*irq_handler_t)(void *context);

struct irq_registration {
    uint32_t generation;
    uint8_t vector;
    bool active;
};

struct interrupt_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error, rip, cs, rflags;
};

void gdt_init(void);
void gdt_load(void);
void gdt_set_kernel_stack(uint64_t rsp0);
bool gdt_ist_contains(uint8_t ist_index, uintptr_t address);
void idt_init(void);
void idt_load(void);
void interrupt_dispatch(struct interrupt_frame *frame);
bool interrupt_ist_selftest(void);
bool irq_register(irq_handler_t handler, void *context,
                  struct irq_registration *registration);
/* The device source must be masked before unregister.  A handler must not
 * unregister its own vector; teardown waits synchronously for in-flight use. */
bool irq_unregister(struct irq_registration *registration);
bool irq_registration_selftest(void);
void pic_keyboard_init(void);
void keyboard_irq(void);
bool keyboard_getc(char *out);
bool keyboard_selftest(void);
bool ps2_mouse_init(void);
void mouse_irq(void);
bool ps2_mouse_selftest(void);

NORETURN void panic(const char *fmt, ...) PRINTF_LIKE(1, 2);

#endif
