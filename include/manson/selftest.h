#ifndef MANSON_SELFTEST_H
#define MANSON_SELFTEST_H

#include <manson/types.h>

enum selftest_result {
    SELFTEST_FAIL = 0,
    SELFTEST_PASS = 1,
    SELFTEST_SKIP = 2,
};

bool selftest_run(void);

#endif
