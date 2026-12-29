#ifndef ERMFS_TEST_MODE_H
#define ERMFS_TEST_MODE_H
/* Test binaries can run the existing suite against either runtime backend.
 * The production library does not read this environment variable. */
#ifdef ERMFS_LOCKLESS
#include <stdlib.h>
#include "ermfs/ermfs_lockless.h"
__attribute__((constructor)) static void enable_test_atomic_mode(void) {
    const char *mode = getenv("ERMFS_TEST_ATOMIC_MODE");
    if (mode && mode[0] == '1' && mode[1] == '\0')
        ermfs_set_lockless_mode(true);
}
#endif
#endif
