#include <manson/print.h>
#include <manson/serial.h>
#include <manson/framebuffer.h>
#include <manson/io.h>
#include <manson/cpu.h>

typedef void (*putc_fn)(char, void *);
static _Atomic uint32_t output_owner;
#define PRINT_RECORD_REENTRANT BIT(63)

static void emit_unsigned(putc_fn out, void *ctx, uint64_t value, unsigned base,
                          unsigned width, char pad, bool upper) {
    char buf[32];
    unsigned n = 0;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do {
        buf[n++] = digits[value % base];
        value /= base;
    } while (value && n < sizeof(buf));
    while (n < width) { out(pad, ctx); width--; }
    while (n) out(buf[--n], ctx);
}

static void vformat(putc_fn out, void *ctx, const char *fmt, va_list ap) {
    while (*fmt) {
        if (*fmt != '%') { out(*fmt++, ctx); continue; }
        fmt++;
        char pad = ' ';
        unsigned width = 0;
        if (*fmt == '0') { pad = '0'; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (unsigned)(*fmt++ - '0');
        unsigned length = 0;
        if (*fmt == 'l') { length = 1; fmt++; if (*fmt == 'l') { length = 2; fmt++; } }
        else if (*fmt == 'z') { length = 2; fmt++; }
        char spec = *fmt ? *fmt++ : '\0';
        if (spec == '%') { out('%', ctx); continue; }
        if (spec == 'c') { out((char)va_arg(ap, int), ctx); continue; }
        if (spec == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s) out(*s++, ctx);
            continue;
        }
        if (spec == 'p') {
            out('0', ctx); out('x', ctx);
            emit_unsigned(out, ctx, (uintptr_t)va_arg(ap, void *), 16,
                          sizeof(uintptr_t) * 2, '0', false);
            continue;
        }
        bool sign = spec == 'd' || spec == 'i';
        unsigned base = (spec == 'x' || spec == 'X') ? 16 : 10;
        if (sign) {
            int64_t value = length >= 1 ? va_arg(ap, int64_t) : va_arg(ap, int);
            uint64_t magnitude;
            if (value < 0) { out('-', ctx); magnitude = (uint64_t)(-(value + 1)) + 1; }
            else magnitude = (uint64_t)value;
            emit_unsigned(out, ctx, magnitude, base, width, pad, spec == 'X');
        } else if (spec == 'u' || spec == 'x' || spec == 'X') {
            uint64_t value = length >= 1 ? va_arg(ap, uint64_t) : va_arg(ap, unsigned);
            emit_unsigned(out, ctx, value, base, width, pad, spec == 'X');
        } else {
            out('%', ctx);
            if (spec) out(spec, ctx);
        }
    }
}

static void console_putc(char c, void *ctx) {
    (void)ctx;
    serial_putc(c);
    if (fb_available()) fb_putc(c);
}

static void serial_only_putc(char c, void *ctx) {
    (void)ctx;
    serial_putc(c);
}

uint64_t print_record_begin(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    uint32_t owner = cpu_id() + 1U;
    if (atomic_load_explicit(&output_owner, memory_order_acquire) == owner)
        return flags | PRINT_RECORD_REENTRANT;

    uint32_t expected = 0;
    while (!atomic_compare_exchange_weak_explicit(
               &output_owner, &expected, owner,
               memory_order_acquire, memory_order_relaxed)) {
        if (expected == owner) return flags | PRINT_RECORD_REENTRANT;
        expected = 0;
        cpu_pause();
    }
    return flags;
}

void print_record_end(uint64_t record_token) {
    if (!(record_token & PRINT_RECORD_REENTRANT))
        atomic_store_explicit(&output_owner, 0, memory_order_release);
    if (record_token & BIT(9)) irq_enable();
}

void kvprintf_record(const char *fmt, va_list ap) {
    vformat(console_putc, NULL, fmt, ap);
}

void kprintf_record(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kvprintf_record(fmt, ap);
    va_end(ap);
}

void kserial_vprintf_record(const char *fmt, va_list ap) {
    vformat(serial_only_putc, NULL, fmt, ap);
}

void kserial_printf_record(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kserial_vprintf_record(fmt, ap);
    va_end(ap);
}

void kvprintf(const char *fmt, va_list ap) {
    uint64_t flags = print_record_begin();
    kvprintf_record(fmt, ap);
    print_record_end(flags);
}

void kprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
}

void kserial_vprintf(const char *fmt, va_list ap) {
    uint64_t flags = print_record_begin();
    kserial_vprintf_record(fmt, ap);
    print_record_end(flags);
}

void kserial_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kserial_vprintf(fmt, ap);
    va_end(ap);
}

void console_write(const char *data, size_t length) {
    uint64_t flags = print_record_begin();
    for (size_t i = 0; i < length; i++) console_putc(data[i], NULL);
    print_record_end(flags);
}

struct buffer_ctx { char *dst; size_t cap; size_t pos; };
static void buffer_putc(char c, void *opaque) {
    struct buffer_ctx *ctx = opaque;
    if (ctx->pos + 1 < ctx->cap) ctx->dst[ctx->pos] = c;
    ctx->pos++;
}

int ksnprintf(char *dst, size_t cap, const char *fmt, ...) {
    struct buffer_ctx ctx = { .dst = dst, .cap = cap, .pos = 0 };
    va_list ap;
    va_start(ap, fmt);
    vformat(buffer_putc, &ctx, fmt, ap);
    va_end(ap);
    if (cap) dst[ctx.pos < cap ? ctx.pos : cap - 1] = '\0';
    return (int)ctx.pos;
}
