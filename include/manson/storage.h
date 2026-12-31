#ifndef MANSON_STORAGE_H
#define MANSON_STORAGE_H

#include <manson/types.h>

/* Opens and publishes every supported backend found during boot. */
bool storage_init(void);

/*
 * Begins unpublication for every device. A false result may mean references
 * are still draining; callers may retry without reopening the backends.
 */
bool storage_shutdown(void);

bool storage_selftest(void);
void storage_print_devices(void);
void storage_print_volumes(void);

#endif
