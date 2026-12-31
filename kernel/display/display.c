#include <manson/display.h>
#include <manson/framebuffer.h>
#include <manson/process.h>
#include <manson/spinlock.h>
#include <manson/print.h>

static spinlock_t display_lock = SPINLOCK_INIT;
static _Atomic(struct process *) display_owner;
static uint32_t scanline[MANSON_DISPLAY_WIDTH];

int64_t display_acquire(struct process *process) {
    if (!process) return -22;
    spin_lock(&display_lock);
    if (atomic_load_explicit(&display_owner, memory_order_relaxed)) {
        spin_unlock(&display_lock);
        return -16;
    }
    if (!fb_scanout_begin()) {
        spin_unlock(&display_lock);
        return -19;
    }
    atomic_store_explicit(&display_owner, process, memory_order_release);
    spin_unlock(&display_lock);
    return 0;
}

int64_t display_info(struct process *process, struct manson_display_info *info) {
    if (!process || !info) return -22;
    spin_lock(&display_lock);
    if (atomic_load_explicit(&display_owner, memory_order_acquire) != process) {
        spin_unlock(&display_lock);
        return -1;
    }
    *info = (struct manson_display_info) {
        .width = MANSON_DISPLAY_WIDTH,
        .height = MANSON_DISPLAY_HEIGHT,
        .pitch = MANSON_DISPLAY_PITCH,
        .format = MANSON_DISPLAY_XRGB8888,
    };
    spin_unlock(&display_lock);
    return 0;
}

int64_t display_present(struct process *process, uintptr_t source,
                        uint32_t width, uint32_t height, uint32_t pitch) {
    if (!process || width != MANSON_DISPLAY_WIDTH ||
        height != MANSON_DISPLAY_HEIGHT || pitch != MANSON_DISPLAY_PITCH)
        return -22;
    size_t bytes = (size_t)pitch * height;
    if (height && bytes / height != pitch) return -22;

    spin_lock(&display_lock);
    if (atomic_load_explicit(&display_owner, memory_order_acquire) != process) {
        spin_unlock(&display_lock);
        return -1;
    }

    /* VM_RELEASE takes this same per-process lock.  It keeps the already
     * validated source mapping stable until every row reaches scanout. */
    spin_lock(&process->vm_lock);
    if (!process_user_range_readable(process, source, bytes)) {
        spin_unlock(&process->vm_lock);
        spin_unlock(&display_lock);
        return -14;
    }
    for (uint32_t row = 0; row < height; row++) {
        if (!process_copy_from_user(process, scanline,
                                    source + (uintptr_t)row * pitch,
                                    MANSON_DISPLAY_PITCH) ||
            !fb_scanout_xrgb_row(row, scanline, ARRAY_LEN(scanline))) {
            spin_unlock(&process->vm_lock);
            spin_unlock(&display_lock);
            return -5;
        }
    }
    spin_unlock(&process->vm_lock);
    spin_unlock(&display_lock);
    return 0;
}

static int64_t release_owner(struct process *process, bool cleanup) {
    if (!process) return cleanup ? 0 : -22;
    spin_lock(&display_lock);
    struct process *owner = atomic_load_explicit(&display_owner,
                                                  memory_order_acquire);
    if (owner != process) {
        spin_unlock(&display_lock);
        return cleanup ? 0 : -1;
    }
    atomic_store_explicit(&display_owner, NULL, memory_order_release);
    fb_scanout_end();
    spin_unlock(&display_lock);
    return 0;
}

int64_t display_release(struct process *process) {
    return release_owner(process, false);
}

void display_process_cleanup(struct process *process) {
    (void)release_owner(process, true);
}

bool display_owner_active(void) {
    return atomic_load_explicit(&display_owner, memory_order_acquire) != NULL;
}

bool display_selftest(void) {
    uintptr_t first_cookie = 1;
    uintptr_t second_cookie = 2;
    struct process *first = (struct process *)(void *)&first_cookie;
    struct process *second = (struct process *)(void *)&second_cookie;
    struct manson_display_info info;

    bool ok = !display_owner_active() && display_acquire(NULL) == -22 &&
        display_acquire(first) == 0 && display_owner_active() &&
        display_acquire(second) == -16 && display_info(first, &info) == 0 &&
        info.width == MANSON_DISPLAY_WIDTH &&
        info.height == MANSON_DISPLAY_HEIGHT &&
        info.pitch == MANSON_DISPLAY_PITCH &&
        info.format == MANSON_DISPLAY_XRGB8888 &&
        display_info(second, &info) == -1 && display_release(second) == -1;
    display_process_cleanup(first);
    ok = ok && !display_owner_active() && display_acquire(second) == 0 &&
        display_release(second) == 0 && !display_owner_active();
    display_process_cleanup(first);
    display_process_cleanup(second);
    if (ok)
        kprintf("TEST-DIAG display.owner exclusive=ok cleanup=ok "
                "surface=320x200 format=xrgb8888\n");
    return ok;
}
