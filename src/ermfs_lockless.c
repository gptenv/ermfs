#include "ermfs/ermfs_lockless.h"
#include <stdatomic.h>

static atomic_bool lockless_enabled = false;

void ermfs_set_lockless_mode(bool enable) {
    atomic_store(&lockless_enabled, enable);
}

bool ermfs_is_lockless(void) {
    return atomic_load(&lockless_enabled);
}
