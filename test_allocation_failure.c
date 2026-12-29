#include "ermfs/ermfs.h"
#include "ermfs/erm_alloc.h"
#include "ermfs/erm_internal.h"
#include <assert.h>
#include <errno.h>
#include <string.h>

static int fail_next;
void *__real_erm_alloc(size_t size);
void *__wrap_erm_alloc(size_t size) {
    if (fail_next) {
        fail_next = 0;
        errno = ENOMEM;
        return NULL;
    }
    return __real_erm_alloc(size);
}

int main(void) {
    const char payload[] = "Keep the only copy safe";
    erm_file *file = ermfs_create(4096);
    assert(file);
    assert(ermfs_write(file, payload, sizeof payload) == sizeof payload);
    fail_next = 1;
    ermfs_close(file);
    assert(!file->compressed);
    assert(ermfs_size(file) == sizeof payload);
    assert(memcmp(ermfs_data(file), payload, sizeof payload) == 0);

    ermfs_close(file);
    assert(file->compressed);
    fail_next = 1;
    assert(ermfs_data(file) == NULL);
    assert(file->compressed);
    assert(ermfs_size(file) == sizeof payload);
    assert(memcmp(ermfs_data(file), payload, sizeof payload) == 0);
    ermfs_destroy(file);
    return 0;
}
