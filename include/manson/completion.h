#ifndef MANSON_COMPLETION_H
#define MANSON_COMPLETION_H

#include <manson/types.h>

struct completion {
    _Atomic uint32_t tokens;
    _Atomic uintptr_t waiter;
};

enum completion_result {
    COMPLETION_OK = 0,
    COMPLETION_BUSY = -16,
    COMPLETION_INVALID = -22,
    COMPLETION_TIMEOUT = -110,
};

void completion_init(struct completion *completion);
bool completion_complete(struct completion *completion);
int completion_wait_timeout(struct completion *completion, uint64_t timeout_ns);
bool completion_selftest(void);

#endif
