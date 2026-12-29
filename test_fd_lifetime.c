#define _POSIX_C_SOURCE 200809L
#include "ermfs/ermfs.h"
#include "ermfs/ermfs_lockless.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

static pthread_barrier_t barrier;
static atomic_int winners;
static ermfs_fd_t race_fd;

static void *close_worker(void *unused) {
    (void)unused;
    pthread_barrier_wait(&barrier);
    if (ermfs_close_fd(race_fd) == 0)
        atomic_fetch_add(&winners, 1);
    else
        assert(errno == EBADF);
    return NULL;
}

static void *stat_worker(void *unused) {
    (void)unused;
    pthread_barrier_wait(&barrier);
    for (int i = 0; i < 100; ++i) {
        struct ermfs_stat stat;
        if (ermfs_stat(race_fd, &stat) < 0) {
            assert(errno == EBADF);
            break;
        }
        assert(stat.size == 4);
    }
    return NULL;
}

static void *shared_worker(void *arg) {
    const char *path = arg;
    pthread_barrier_wait(&barrier);
    for (int i = 0; i < 100; ++i) {
        ermfs_fd_t fd = ermfs_open(path, O_RDWR);
        assert(fd >= 0);
        assert(ermfs_seek(fd, 0, SEEK_SET) == 0);
        assert(ermfs_write_fd(fd, "abcd", 4) == 4);
        assert(ermfs_seek(fd, 0, SEEK_SET) == 0);
        char data[4];
        assert(ermfs_read(fd, data, sizeof data) == sizeof data);
        assert(!memcmp(data, "abcd", sizeof data));
        assert(ermfs_close_fd(fd) == 0);
    }
    return NULL;
}

struct create_arg { const char *path; int id; };
static void *create_worker(void *arg) {
    struct create_arg *a = arg;
    pthread_barrier_wait(&barrier);
    ermfs_fd_t fd = ermfs_open(a->path, O_RDWR);
    assert(fd >= 0);
    pthread_barrier_wait(&barrier);
    char byte = 'A' + a->id;
    assert(ermfs_seek(fd, a->id, SEEK_SET) == a->id);
    assert(ermfs_write_fd(fd, &byte, 1) == 1);
    pthread_barrier_wait(&barrier);
    assert(ermfs_close_fd(fd) == 0);
    return NULL;
}

static void run_mode(bool lockless) {
    ermfs_set_lockless_mode(lockless);
    const char *path = lockless ? "/fd-lockless" : "/fd-locked";
    ermfs_fd_t a = ermfs_open(path, O_RDWR);
    assert(a >= 0);
    assert(ermfs_write_fd(a, "abcd", 4) == 4);
    ermfs_fd_t b = ermfs_open(path, O_RDWR);
    assert(b >= 0 && a != b);
    assert(ermfs_seek(a, 0, SEEK_CUR) == 4);
    assert(ermfs_seek(b, 0, SEEK_CUR) == 0);
    char ch;
    assert(ermfs_read(b, &ch, 1) == 1 && ch == 'a');
    assert(ermfs_seek(a, 0, SEEK_CUR) == 4);
    assert(ermfs_close_fd(a) == 0);
    assert(ermfs_seek(b, 0, SEEK_CUR) == 1);
    assert(ermfs_close_fd(b) == 0);

    for (int i = 0; i < 100; ++i) {
        race_fd = ermfs_open(path, O_RDWR);
        assert(race_fd >= 0);
        assert(ermfs_write_fd(race_fd, "abcd", 4) == 4);
        atomic_store(&winners, 0);
        assert(pthread_barrier_init(&barrier, NULL, 3) == 0);
        pthread_t t[3];
        assert(!pthread_create(&t[0], NULL, close_worker, NULL));
        assert(!pthread_create(&t[1], NULL, close_worker, NULL));
        assert(!pthread_create(&t[2], NULL, stat_worker, NULL));
        for (int j = 0; j < 3; ++j) assert(!pthread_join(t[j], NULL));
        assert(atomic_load(&winners) == 1);
        pthread_barrier_destroy(&barrier);
        assert(ermfs_close_fd(race_fd) == -1 && errno == EBADF);
    }
    assert(!pthread_barrier_init(&barrier, NULL, 8));
    pthread_t shared[8];
    for (int j = 0; j < 8; ++j)
        assert(!pthread_create(&shared[j], NULL, shared_worker, (void *)path));
    for (int j = 0; j < 8; ++j) assert(!pthread_join(shared[j], NULL));
    pthread_barrier_destroy(&barrier);

    const char *new_path = lockless ? "/new-lockless" : "/new-locked";
    assert(!pthread_barrier_init(&barrier, NULL, 8));
    struct create_arg args[8];
    for (int j = 0; j < 8; ++j) {
        args[j] = (struct create_arg){new_path, j};
        assert(!pthread_create(&shared[j], NULL, create_worker, &args[j]));
    }
    for (int j = 0; j < 8; ++j) assert(!pthread_join(shared[j], NULL));
    pthread_barrier_destroy(&barrier);
    ermfs_fd_t combined = ermfs_open(new_path, O_RDONLY);
    assert(combined >= 0);
    char joined[8];
    assert(ermfs_read(combined, joined, sizeof joined) == sizeof joined);
    assert(!memcmp(joined, "ABCDEFGH", sizeof joined));
    assert(ermfs_close_fd(combined) == 0);

    for (int i = 0; i < 1024; ++i) {
        char empty_path[64];
        snprintf(empty_path, sizeof empty_path, "/empty-%d-%d", lockless, i);
        ermfs_fd_t empty = ermfs_open(empty_path, O_RDWR);
        assert(empty >= 0);
        assert(ermfs_close_fd(empty) == 0);
    }
}
int main(void) {
    run_mode(false);
#ifdef ERMFS_LOCKLESS
    run_mode(true);
#endif
    return 0;
}
