#include <limine.h>
#include <manson/framebuffer.h>
#include <manson/print.h>
#include <manson/string.h>
#include <font8x8_basic.h>

static struct {
    uint32_t *pixels;
    uint64_t width, height, pitch_pixels;
    uint32_t fg, bg;
    uint32_t col, row, cols, rows;
    uint8_t red_shift, green_shift, blue_shift;
    uint8_t red_size, green_size, blue_size;
    uint8_t scale;
    bool ready;
} term;

static _Atomic bool scanout_owned;
static uint32_t scanout_scale = 1;
static uint32_t scanout_x;
static uint32_t scanout_y;

/* Keep the expanded source row in cacheable kernel memory.  Re-reading a
 * framebuffer row to duplicate it can be very expensive on real hardware. */
#define SCANOUT_CACHED_MAX_SCALE 16U
static uint32_t scanout_row[MANSON_DISPLAY_WIDTH * SCANOUT_CACHED_MAX_SCALE];
static_assert((ARRAY_LEN(scanout_row) & 7U) == 0);

static void scanout_copy_row(uint32_t *destination, const uint32_t *source,
                             size_t count) {
    size_t column = 0;
    for (; column + 8 <= count; column += 8) {
        destination[column] = source[column];
        destination[column + 1] = source[column + 1];
        destination[column + 2] = source[column + 2];
        destination[column + 3] = source[column + 3];
        destination[column + 4] = source[column + 4];
        destination[column + 5] = source[column + 5];
        destination[column + 6] = source[column + 6];
        destination[column + 7] = source[column + 7];
    }
    for (; column < count; column++) destination[column] = source[column];
}

static void fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    if (x >= term.width || y >= term.height) return;
    if (x + w > term.width) w = (uint32_t)term.width - x;
    if (y + h > term.height) h = (uint32_t)term.height - y;
    for (uint32_t py = 0; py < h; py++) {
        uint32_t *line = term.pixels + (y + py) * term.pitch_pixels + x;
        for (uint32_t px = 0; px < w; px++) line[px] = color;
    }
}

static void cursor(bool visible) {
    uint32_t x = term.col * 8U * term.scale;
    uint32_t y = term.row * 8U * term.scale;
    fill_rect(x, y + 7U * term.scale, 8U * term.scale, term.scale,
              visible ? term.fg : term.bg);
}

static void scroll(void) {
    const uint32_t line_height = 8U * term.scale;
    const size_t row_bytes = (size_t)term.pitch_pixels * sizeof(uint32_t);
    memmove(term.pixels, term.pixels + line_height * term.pitch_pixels,
            (size_t)(term.height - line_height) * row_bytes);
    fill_rect(0, (uint32_t)term.height - line_height, (uint32_t)term.width,
              line_height, term.bg);
}

static void glyph(unsigned char c) {
    if (c >= 128) c = '?';
    uint32_t ox = term.col * 8U * term.scale;
    uint32_t oy = term.row * 8U * term.scale;
    fill_rect(ox, oy, 8U * term.scale, 8U * term.scale, term.bg);
    for (uint32_t y = 0; y < 8; y++) {
        uint8_t bits = (uint8_t)font8x8_basic[c][y];
        for (uint32_t x = 0; x < 8; x++) if (bits & (1U << x))
            fill_rect(ox + x * term.scale, oy + y * term.scale,
                      term.scale, term.scale, term.fg);
    }
}

bool fb_init(struct limine_framebuffer *fb) {
    if (!fb || fb->bpp != 32 || fb->memory_model != LIMINE_FRAMEBUFFER_RGB) return false;
    term.pixels = fb->address;
    term.width = fb->width;
    term.height = fb->height;
    term.pitch_pixels = fb->pitch / sizeof(uint32_t);
    term.red_shift = fb->red_mask_shift;
    term.green_shift = fb->green_mask_shift;
    term.blue_shift = fb->blue_mask_shift;
    term.red_size = fb->red_mask_size;
    term.green_size = fb->green_mask_size;
    term.blue_size = fb->blue_mask_size;
    term.fg = 0xe7eef7;
    term.bg = 0x111318;
    term.scale = fb->width >= 800 ? 2 : 1;
    term.cols = (uint32_t)(term.width / (8U * term.scale));
    term.rows = (uint32_t)(term.height / (8U * term.scale));
    term.ready = term.cols >= 40 && term.rows >= 20;
    atomic_init(&scanout_owned, false);
    if (term.ready) fb_clear();
    return term.ready;
}

bool fb_available(void) { return term.ready; }

bool fb_scanout_active(void) {
    return atomic_load_explicit(&scanout_owned, memory_order_acquire);
}

void fb_set_colors(uint32_t fg, uint32_t bg) { term.fg = fg; term.bg = bg; }

void fb_clear(void) {
    if (!term.ready || fb_scanout_active()) return;
    fill_rect(0, 0, (uint32_t)term.width, (uint32_t)term.height, term.bg);
    term.col = term.row = 0;
    cursor(true);
}

void fb_putc(char c) {
    if (!term.ready || fb_scanout_active()) return;
    cursor(false);
    if (c == '\r') { cursor(true); return; }
    if (c == '\n') { term.col = 0; term.row++; }
    else if (c == '\b') { if (term.col) term.col--; glyph(' '); }
    else {
        glyph((unsigned char)c);
        if (++term.col >= term.cols) { term.col = 0; term.row++; }
    }
    if (term.row >= term.rows) { scroll(); term.row = term.rows - 1; }
    cursor(true);
}

void fb_write(const char *s) { while (*s) fb_putc(*s++); }

static bool scanout_supported(void) {
    if (!term.ready || term.width > UINT32_MAX || term.height > UINT32_MAX ||
        term.pitch_pixels < term.width || term.width < MANSON_DISPLAY_WIDTH ||
        term.height < MANSON_DISPLAY_HEIGHT || term.red_size != 8 ||
        term.green_size != 8 || term.blue_size != 8 || term.red_shift > 24 ||
        term.green_shift > 24 || term.blue_shift > 24)
        return false;
    uint32_t red = UINT32_C(0xff) << term.red_shift;
    uint32_t green = UINT32_C(0xff) << term.green_shift;
    uint32_t blue = UINT32_C(0xff) << term.blue_shift;
    return !(red & green) && !(red & blue) && !(green & blue);
}

bool fb_scanout_begin(void) {
    uint64_t token = print_record_begin();
    bool ok = scanout_supported() && !fb_scanout_active();
    if (ok) {
        uint32_t scale_x = (uint32_t)term.width / MANSON_DISPLAY_WIDTH;
        uint32_t scale_y = (uint32_t)term.height / MANSON_DISPLAY_HEIGHT;
        scanout_scale = scale_x < scale_y ? scale_x : scale_y;
        scanout_x = ((uint32_t)term.width -
                     MANSON_DISPLAY_WIDTH * scanout_scale) / 2U;
        scanout_y = ((uint32_t)term.height -
                     MANSON_DISPLAY_HEIGHT * scanout_scale) / 2U;
        atomic_store_explicit(&scanout_owned, true, memory_order_release);
        fill_rect(0, 0, (uint32_t)term.width, (uint32_t)term.height, 0);
    }
    print_record_end(token);
    return ok;
}

void fb_scanout_end(void) {
    uint64_t token = print_record_begin();
    if (fb_scanout_active()) {
        atomic_store_explicit(&scanout_owned, false, memory_order_release);
        fill_rect(0, 0, (uint32_t)term.width, (uint32_t)term.height, term.bg);
        term.col = term.row = 0;
        cursor(true);
    }
    print_record_end(token);
}

bool fb_scanout_xrgb_row(uint32_t row, const uint32_t *pixels,
                         size_t count) {
    if (!pixels || !fb_scanout_active() || row >= MANSON_DISPLAY_HEIGHT ||
        count != MANSON_DISPLAY_WIDTH || scanout_scale == 0)
        return false;

    uint32_t y = scanout_y + row * scanout_scale;
    if (scanout_scale <= SCANOUT_CACHED_MAX_SCALE) {
        uint32_t *expanded = scanout_row;
        for (size_t column = 0; column < count; column++) {
            uint32_t pixel = pixels[column];
            uint32_t native = (((pixel >> 16) & 0xffU) << term.red_shift) |
                              (((pixel >> 8) & 0xffU) << term.green_shift) |
                              ((pixel & 0xffU) << term.blue_shift);
            for (uint32_t repeat_x = 0; repeat_x < scanout_scale; repeat_x++)
                *expanded++ = native;
        }
        size_t expanded_count = count * scanout_scale;
        for (uint32_t repeat_y = 0; repeat_y < scanout_scale; repeat_y++) {
            uint32_t *destination = term.pixels +
                (y + repeat_y) * term.pitch_pixels + scanout_x;
            scanout_copy_row(destination, scanout_row, expanded_count);
        }
        return true;
    }

    /* Unusually large modes keep the old bounded direct path instead of
     * growing permanent scanout scratch state with framebuffer dimensions. */
    for (uint32_t repeat_y = 0; repeat_y < scanout_scale; repeat_y++) {
        uint32_t *destination = term.pixels +
            (y + repeat_y) * term.pitch_pixels + scanout_x;
        for (size_t column = 0; column < count; column++) {
            uint32_t pixel = pixels[column];
            uint32_t native = (((pixel >> 16) & 0xffU) << term.red_shift) |
                              (((pixel >> 8) & 0xffU) << term.green_shift) |
                              ((pixel & 0xffU) << term.blue_shift);
            for (uint32_t repeat_x = 0; repeat_x < scanout_scale; repeat_x++)
                *destination++ = native;
        }
    }
    return true;
}
