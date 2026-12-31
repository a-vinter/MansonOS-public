#ifndef MANSON_DOOM_ASSERT_H
#define MANSON_DOOM_ASSERT_H

void __manson_assert_fail(const char *expression, const char *file, int line)
    __attribute__((noreturn));

#define assert(expression) \
    ((expression) ? (void)0 : __manson_assert_fail(#expression, __FILE__, __LINE__))

#endif
