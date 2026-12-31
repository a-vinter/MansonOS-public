#ifndef MANSON_FRAMEBUFFER_H
#define MANSON_FRAMEBUFFER_H

#include <manson/types.h>
#include <manson/display_abi.h>
struct limine_framebuffer;

bool fb_init(struct limine_framebuffer *fb);
bool fb_available(void);
void fb_putc(char c);
void fb_write(const char *s);
void fb_clear(void);
void fb_set_colors(uint32_t fg, uint32_t bg);
bool fb_scanout_begin(void);
void fb_scanout_end(void);
bool fb_scanout_active(void);
bool fb_scanout_xrgb_row(uint32_t row, const uint32_t *pixels,
                         size_t count);

#endif
