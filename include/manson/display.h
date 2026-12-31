#ifndef MANSON_DISPLAY_H
#define MANSON_DISPLAY_H

#include <manson/display_abi.h>
#include <manson/types.h>

struct process;

int64_t display_acquire(struct process *process);
int64_t display_info(struct process *process, struct manson_display_info *info);
int64_t display_present(struct process *process, uintptr_t source,
                        uint32_t width, uint32_t height, uint32_t pitch);
int64_t display_release(struct process *process);
void display_process_cleanup(struct process *process);
bool display_owner_active(void);
bool display_selftest(void);

#endif
