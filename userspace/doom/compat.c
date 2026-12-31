#include <manson/runtime.h>
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define PAGE_BYTES 4096U
#define HEAP_PAGES 4096U
#define HEAP_ALIGNMENT 16U
#define HEAP_MAGIC UINT32_C(0x4d484541)
#define FILE_CAPACITY 16U
#define PRINT_CAPACITY 1024U

struct heap_block {
    size_t size;
    size_t previous_size;
    uint32_t magic;
    uint32_t free;
};

static uint8_t *heap_base;
static size_t heap_size;

static size_t align_up(size_t value) {
    if (value > SIZE_MAX - (HEAP_ALIGNMENT - 1U)) return 0;
    return (value + HEAP_ALIGNMENT - 1U) & ~(HEAP_ALIGNMENT - 1U);
}

static bool heap_init(void) {
    if (heap_base) return true;
    int64_t allocation = manson_vm_alloc(HEAP_PAGES, 0);
    if (allocation < 0) return false;
    heap_base = (uint8_t *)(uintptr_t)allocation;
    heap_size = HEAP_PAGES * PAGE_BYTES;
    struct heap_block *first = (struct heap_block *)heap_base;
    *first = (struct heap_block) {
        .size = heap_size - sizeof(*first),
        .previous_size = 0,
        .magic = HEAP_MAGIC,
        .free = 1,
    };
    return true;
}

static struct heap_block *heap_next(struct heap_block *block) {
    uintptr_t next = (uintptr_t)(block + 1) + block->size;
    uintptr_t end = (uintptr_t)heap_base + heap_size;
    return next < end ? (struct heap_block *)next : NULL;
}

static bool heap_block_valid(const struct heap_block *block) {
    if (!heap_base || (const uint8_t *)block < heap_base ||
        (const uint8_t *)(block + 1) > heap_base + heap_size ||
        block->magic != HEAP_MAGIC)
        return false;
    uintptr_t end = (uintptr_t)(block + 1) + block->size;
    return end >= (uintptr_t)(block + 1) &&
           end <= (uintptr_t)heap_base + heap_size;
}

void *malloc(size_t size) {
    if (!size || !heap_init()) return NULL;
    size = align_up(size);
    if (!size) return NULL;

    for (struct heap_block *block = (struct heap_block *)heap_base;
         heap_block_valid(block); block = heap_next(block)) {
        if (!block->free || block->size < size) {
            if (!heap_next(block)) break;
            continue;
        }
        size_t remainder = block->size - size;
        if (remainder >= sizeof(struct heap_block) + HEAP_ALIGNMENT) {
            block->size = size;
            struct heap_block *split = heap_next(block);
            *split = (struct heap_block) {
                .size = remainder - sizeof(*split),
                .previous_size = size,
                .magic = HEAP_MAGIC,
                .free = 1,
            };
            struct heap_block *after = heap_next(split);
            if (after) after->previous_size = split->size;
        }
        block->free = 0;
        return block + 1;
    }
    return NULL;
}

void free(void *pointer) {
    if (!pointer) return;
    struct heap_block *block = (struct heap_block *)pointer - 1;
    if (!heap_block_valid(block) || block->free) return;
    block->free = 1;

    struct heap_block *next = heap_next(block);
    if (next && heap_block_valid(next) && next->free) {
        block->size += sizeof(*next) + next->size;
        next = heap_next(block);
        if (next) next->previous_size = block->size;
    }
    if (block->previous_size) {
        uintptr_t previous_address = (uintptr_t)block - sizeof(*block) -
                                     block->previous_size;
        struct heap_block *previous = (struct heap_block *)previous_address;
        if (heap_block_valid(previous) && previous->free &&
            heap_next(previous) == block) {
            previous->size += sizeof(*block) + block->size;
            next = heap_next(previous);
            if (next) next->previous_size = previous->size;
        }
    }
}

void *calloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) return NULL;
    size_t bytes = count * size;
    void *result = malloc(bytes);
    if (result) memset(result, 0, bytes);
    return result;
}

void *realloc(void *pointer, size_t size) {
    if (!pointer) return malloc(size);
    if (!size) {
        free(pointer);
        return NULL;
    }
    struct heap_block *block = (struct heap_block *)pointer - 1;
    if (!heap_block_valid(block) || block->free) return NULL;
    if (block->size >= size) return pointer;
    void *replacement = malloc(size);
    if (!replacement) return NULL;
    memcpy(replacement, pointer, block->size);
    free(pointer);
    return replacement;
}

void *memcpy(void *dst, const void *src, size_t length) {
    uint8_t *out = dst;
    const uint8_t *in = src;
    for (size_t i = 0; i < length; i++) out[i] = in[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t length) {
    uint8_t *out = dst;
    const uint8_t *in = src;
    if (out <= in) {
        for (size_t i = 0; i < length; i++) out[i] = in[i];
    } else {
        for (size_t i = length; i; i--) out[i - 1] = in[i - 1];
    }
    return dst;
}

void *memset(void *dst, int value, size_t length) {
    uint8_t *out = dst;
    for (size_t i = 0; i < length; i++) out[i] = (uint8_t)value;
    return dst;
}

int memcmp(const void *left, const void *right, size_t length) {
    const uint8_t *a = left;
    const uint8_t *b = right;
    for (size_t i = 0; i < length; i++)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

size_t strlen(const char *text) {
    size_t length = 0;
    while (text[length]) length++;
    return length;
}

int strcmp(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return (unsigned char)*left - (unsigned char)*right;
}

int strncmp(const char *left, const char *right, size_t length) {
    for (size_t i = 0; i < length; i++) {
        unsigned char a = (unsigned char)left[i];
        unsigned char b = (unsigned char)right[i];
        if (a != b) return a - b;
        if (!a) return 0;
    }
    return 0;
}

char *strcpy(char *dst, const char *src) {
    char *result = dst;
    while ((*dst++ = *src++)) {}
    return result;
}

char *strncpy(char *dst, const char *src, size_t length) {
    size_t i = 0;
    while (i < length && src[i]) { dst[i] = src[i]; i++; }
    while (i < length) dst[i++] = '\0';
    return dst;
}

char *strcat(char *dst, const char *src) {
    strcpy(dst + strlen(dst), src);
    return dst;
}

char *strchr(const char *text, int value) {
    char needle = (char)value;
    do { if (*text == needle) return (char *)text; } while (*text++);
    return NULL;
}

char *strrchr(const char *text, int value) {
    const char *found = NULL;
    char needle = (char)value;
    do { if (*text == needle) found = text; } while (*text++);
    return (char *)found;
}

char *strstr(const char *haystack, const char *needle) {
    size_t length = strlen(needle);
    if (!length) return (char *)haystack;
    for (; *haystack; haystack++)
        if (!strncmp(haystack, needle, length)) return (char *)haystack;
    return NULL;
}

char *strdup(const char *text) {
    size_t length = strlen(text) + 1U;
    char *copy = malloc(length);
    if (copy) memcpy(copy, text, length);
    return copy;
}

int toupper(int value) {
    return value >= 'a' && value <= 'z' ? value - ('a' - 'A') : value;
}

int tolower(int value) {
    return value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value;
}

int isspace(int value) {
    return value == ' ' || (value >= '\t' && value <= '\r');
}

int isprint(int value) { return value >= 0x20 && value <= 0x7e; }

int strcasecmp(const char *left, const char *right) {
    while (*left && tolower((unsigned char)*left) ==
                    tolower((unsigned char)*right)) { left++; right++; }
    return tolower((unsigned char)*left) - tolower((unsigned char)*right);
}

int strncasecmp(const char *left, const char *right, size_t length) {
    for (size_t i = 0; i < length; i++) {
        int a = tolower((unsigned char)left[i]);
        int b = tolower((unsigned char)right[i]);
        if (a != b) return a - b;
        if (!a) return 0;
    }
    return 0;
}

int abs(int value) { return value < 0 ? -value : value; }

long strtol(const char *text, char **end, int base) {
    while (isspace((unsigned char)*text)) text++;
    bool negative = *text == '-';
    if (*text == '-' || *text == '+') text++;
    if ((base == 0 || base == 16) && text[0] == '0' &&
        (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        text += 2;
    } else if (base == 0) {
        base = text[0] == '0' ? 8 : 10;
    }
    const char *start = text;
    unsigned long value = 0;
    while (*text) {
        unsigned digit;
        if (*text >= '0' && *text <= '9') digit = (unsigned)(*text - '0');
        else if (*text >= 'a' && *text <= 'z') digit = (unsigned)(*text - 'a' + 10);
        else if (*text >= 'A' && *text <= 'Z') digit = (unsigned)(*text - 'A' + 10);
        else break;
        if (digit >= (unsigned)base) break;
        if (value > (ULONG_MAX - digit) / (unsigned)base) {
            value = ULONG_MAX;
            errno = ERANGE;
        } else value = value * (unsigned)base + digit;
        text++;
    }
    if (end) *end = (char *)(text == start ? start : text);
    if (negative) {
        if (value >= (unsigned long)LONG_MAX + 1UL) return LONG_MIN;
        return -(long)value;
    }
    return value > LONG_MAX ? LONG_MAX : (long)value;
}

int atoi(const char *text) { return (int)strtol(text, NULL, 10); }

char *getenv(const char *name) { (void)name; return NULL; }
int system(const char *command) { (void)command; return -1; }
int mkdir(const char *path, ...) { (void)path; return -1; }
int remove(const char *path) { (void)path; return -1; }
int rename(const char *old_path, const char *new_path) {
    (void)old_path; (void)new_path; return -1;
}
int unlink(const char *path) { (void)path; return -1; }

struct manson_file {
    int64_t fd;
    uint64_t size;
    uint64_t offset;
    bool active;
};

static struct manson_file file_slots[FILE_CAPACITY];
static struct manson_file console_out = {.fd = 1, .active = true};
static struct manson_file console_err = {.fd = 2, .active = true};
FILE *stdin;
FILE *stdout = &console_out;
FILE *stderr = &console_err;
int errno;

FILE *fopen(const char *path, const char *mode) {
    if (!path || !mode || mode[0] != 'r' ||
        (mode[1] && !(mode[1] == 'b' && mode[2] == '\0')))
        return NULL;
    int64_t fd = manson_open(path);
    if (fd < 3) return NULL;
    int64_t size = manson_file_size(fd);
    if (size < 0) { (void)manson_close(fd); return NULL; }
    for (size_t i = 0; i < FILE_CAPACITY; i++) {
        if (file_slots[i].active) continue;
        file_slots[i] = (struct manson_file) {
            .fd = fd, .size = (uint64_t)size, .offset = 0, .active = true,
        };
        return &file_slots[i];
    }
    (void)manson_close(fd);
    return NULL;
}

int fclose(FILE *stream) {
    if (!stream || !stream->active || stream == stdout || stream == stderr)
        return EOF;
    int result = (int)manson_close(stream->fd);
    *stream = (struct manson_file){0};
    return result;
}

size_t fread(void *ptr, size_t size, size_t count, FILE *stream) {
    if (!stream || !stream->active || !ptr || !size || !count) return 0;
    if (count > SIZE_MAX / size) return 0;
    size_t bytes = count * size;
    if (stream->offset >= stream->size) return 0;
    uint64_t remaining = stream->size - stream->offset;
    if ((uint64_t)bytes > remaining) bytes = (size_t)remaining;
    size_t complete = 0;
    while (complete < bytes) {
        size_t chunk = bytes - complete;
        if (chunk > PAGE_BYTES) chunk = PAGE_BYTES;
        int64_t got = manson_file_read_at(stream->fd,
                                          (uint8_t *)ptr + complete, chunk,
                                          stream->offset);
        if (got <= 0) break;
        stream->offset += (uint64_t)got;
        complete += (size_t)got;
        if ((size_t)got != chunk) break;
    }
    return complete / size;
}

size_t fwrite(const void *ptr, size_t size, size_t count, FILE *stream) {
    (void)ptr; (void)size; (void)count; (void)stream;
    return 0;
}

int fseek(FILE *stream, long offset, int whence) {
    if (!stream || !stream->active || stream == stdout || stream == stderr)
        return -1;
    uint64_t base;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = stream->offset;
    else if (whence == SEEK_END) base = stream->size;
    else return -1;
    uint64_t next;
    if (offset < 0) {
        uint64_t magnitude = (uint64_t)(-(offset + 1L)) + 1U;
        if (magnitude > base) return -1;
        next = base - magnitude;
    } else {
        if (base > UINT64_MAX - (uint64_t)offset) return -1;
        next = base + (uint64_t)offset;
    }
    if (next > stream->size || next > (uint64_t)LONG_MAX) return -1;
    stream->offset = next;
    return 0;
}

long ftell(FILE *stream) {
    if (!stream || !stream->active || stream->offset > (uint64_t)LONG_MAX)
        return -1;
    return (long)stream->offset;
}

struct print_sink { char *dst; size_t capacity; size_t length; };

static void emit_char(struct print_sink *sink, char value) {
    if (sink->capacity && sink->length + 1U < sink->capacity)
        sink->dst[sink->length] = value;
    sink->length++;
}

static unsigned format_unsigned_digits(char digits[32], uint64_t value,
                                       unsigned base, bool uppercase) {
    unsigned count = 0;
    do {
        unsigned digit = (unsigned)(value % base);
        digits[count++] = digit < 10 ? (char)('0' + digit) :
            (char)((uppercase ? 'A' : 'a') + digit - 10);
        value /= base;
    } while (value);
    return count;
}

static void emit_integer(struct print_sink *sink, uint64_t value,
                         unsigned base, bool uppercase, bool negative,
                         unsigned width, char padding, int precision) {
    char digits[32];
    unsigned count = format_unsigned_digits(digits, value, base, uppercase);
    unsigned zeroes = precision > (int)count ? (unsigned)precision - count : 0U;
    unsigned payload = count + zeroes + (negative ? 1U : 0U);

    if (precision >= 0)
        padding = ' ';

    if (padding == ' ')
        while (payload < width) { emit_char(sink, ' '); width--; }

    if (negative)
        emit_char(sink, '-');

    if (padding == '0')
        while (payload < width) { emit_char(sink, '0'); width--; }

    while (zeroes--)
        emit_char(sink, '0');
    while (count)
        emit_char(sink, digits[--count]);
}

static void emit_unsigned(struct print_sink *sink, uint64_t value,
                          unsigned base, bool uppercase, unsigned width,
                          char padding) {
    emit_integer(sink, value, base, uppercase, false, width, padding, -1);
}

int vsnprintf(char *dst, size_t capacity, const char *format, va_list args) {
    struct print_sink sink = {.dst = dst, .capacity = capacity};
    while (*format) {
        if (*format != '%') { emit_char(&sink, *format++); continue; }
        format++;
        if (*format == '%') { emit_char(&sink, *format++); continue; }
        char padding = ' ';
        if (*format == '0') { padding = '0'; format++; }
        unsigned width = 0;
        while (*format >= '0' && *format <= '9') {
            width = width * 10U + (unsigned)(*format++ - '0');
            if (width > 1024U) width = 1024U;
        }
        int precision = -1;
        if (*format == '.') {
            format++;
            precision = 0;
            while (*format >= '0' && *format <= '9') {
                unsigned digit = (unsigned)(*format++ - '0');
                if (precision < 1024) {
                    unsigned next = (unsigned)precision * 10U + digit;
                    precision = next > 1024U ? 1024 : (int)next;
                }
            }
        }
        enum { LEN_DEFAULT, LEN_LONG, LEN_LONG_LONG, LEN_SIZE } length = LEN_DEFAULT;
        if (*format == 'z') { length = LEN_SIZE; format++; }
        else if (*format == 'l') {
            format++;
            if (*format == 'l') { length = LEN_LONG_LONG; format++; }
            else length = LEN_LONG;
        }
        char spec = *format ? *format++ : '\0';
        if (spec == 's') {
            const char *text = va_arg(args, const char *);
            if (!text) text = "(null)";
            size_t length_text = strlen(text);
            if (precision >= 0 && length_text > (size_t)precision)
                length_text = (size_t)precision;
            while (width > length_text) { emit_char(&sink, ' '); width--; }
            for (size_t i = 0; i < length_text; i++) emit_char(&sink, text[i]);
        } else if (spec == 'c') {
            emit_char(&sink, (char)va_arg(args, int));
        } else if (spec == 'p') {
            uintptr_t value = (uintptr_t)va_arg(args, void *);
            emit_char(&sink, '0'); emit_char(&sink, 'x');
            emit_unsigned(&sink, value, 16, false,
                          width > 2 ? width - 2 : 1, '0');
        } else if (spec == 'd' || spec == 'i') {
            int64_t value;
            if (length == LEN_LONG_LONG) value = va_arg(args, long long);
            else if (length == LEN_LONG) value = va_arg(args, long);
            else if (length == LEN_SIZE) value = (int64_t)va_arg(args, size_t);
            else value = va_arg(args, int);
            uint64_t magnitude = value < 0 ? (uint64_t)(-(value + 1)) + 1U :
                                            (uint64_t)value;
            emit_integer(&sink, magnitude, 10, false, value < 0, width, padding,
                         precision);
        } else if (spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o') {
            uint64_t value;
            if (length == LEN_LONG_LONG) value = va_arg(args, unsigned long long);
            else if (length == LEN_LONG) value = va_arg(args, unsigned long);
            else if (length == LEN_SIZE) value = va_arg(args, size_t);
            else value = va_arg(args, unsigned);
            unsigned base = spec == 'o' ? 8U : (spec == 'u' ? 10U : 16U);
            emit_integer(&sink, value, base, spec == 'X', false, width, padding,
                         precision);
        } else if (spec == 'f') {
            const char unavailable[] = "<float>";
            for (size_t i = 0; i < sizeof(unavailable) - 1U; i++)
                emit_char(&sink, unavailable[i]);
        } else {
            emit_char(&sink, '%');
            if (spec) emit_char(&sink, spec);
        }
    }
    if (capacity) dst[sink.length < capacity ? sink.length : capacity - 1U] = '\0';
    return sink.length > (size_t)INT_MAX ? INT_MAX : (int)sink.length;
}

int snprintf(char *dst, size_t capacity, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int result = vsnprintf(dst, capacity, format, args);
    va_end(args);
    return result;
}

int vfprintf(FILE *stream, const char *format, va_list args) {
    if (stream != stdout && stream != stderr) return -1;
    char buffer[PRINT_CAPACITY];
    int length = vsnprintf(buffer, sizeof(buffer), format, args);
    size_t write_length = length < 0 ? 0U : (size_t)length;
    if (write_length >= sizeof(buffer)) write_length = sizeof(buffer) - 1U;
    return manson_debug_write(buffer, write_length) < 0 ? -1 : length;
}

int fprintf(FILE *stream, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int result = vfprintf(stream, format, args);
    va_end(args);
    return result;
}

int printf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int result = vfprintf(stdout, format, args);
    va_end(args);
    return result;
}

int putc(int value, FILE *stream) {
    char byte = (char)value;
    return (stream == stdout || stream == stderr) &&
           manson_debug_write(&byte, 1) == 1 ? (unsigned char)byte : EOF;
}

int putchar(int value) { return putc(value, stdout); }

int puts(const char *text) {
    if (manson_debug_write(text, strlen(text)) < 0 ||
        manson_debug_write("\n", 1) < 0) return EOF;
    return 0;
}

int fflush(FILE *stream) { return stream && stream->active ? 0 : EOF; }

int sscanf(const char *text, const char *format, ...) {
    while (isspace((unsigned char)*format)) format++;
    while (isspace((unsigned char)*text)) text++;
    int base = 10;
    if (!strncmp(format, "0x%x", 4) || !strncmp(format, "0X%x", 4)) {
        base = 16; format += 4;
        if (text[0] != '0' || (text[1] != 'x' && text[1] != 'X')) return 0;
    } else if (!strncmp(format, "0%o", 3)) { base = 8; format += 3; }
    else if (!strncmp(format, "%x", 2)) { base = 16; format += 2; }
    else if (!strncmp(format, "%i", 2)) { base = 0; format += 2; }
    else if (!strncmp(format, "%d", 2)) { base = 10; format += 2; }
    else return 0;
    (void)format;
    char *end;
    long value = strtol(text, &end, base);
    if (end == text) return 0;
    va_list args;
    va_start(args, format);
    int *output = va_arg(args, int *);
    va_end(args);
    *output = (int)value;
    return 1;
}

void exit(int status) {
    (void)manson_syscall1(MANSON_SYS_EXIT, (uint64_t)(int64_t)status);
    for (;;) __asm__ volatile("pause");
}

void __manson_assert_fail(const char *expression, const char *file, int line) {
    fprintf(stderr, "assertion failed: %s (%s:%d)\n", expression, file, line);
    exit(127);
}
