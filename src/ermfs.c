#include "ermfs/ermfs.h"
#include "ermfs/erm_alloc.h"
#include "ermfs/erm_compress.h"
#include "ermfs/erm_internal.h"

#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include <sched.h>


erm_file *ermfs_create(size_t initial_size) {
    erm_file *file = malloc(sizeof(*file));
    if (!file) {
        errno = ENOMEM;
        return NULL;
    }
    file->data = erm_alloc(initial_size);
    if (!file->data) {
        free(file);
        errno = ENOMEM;
        return NULL;
    }
    file->size = 0;
    file->capacity = initial_size;
    file->compressed = 0;
    file->original_size = 0;
    file->mode = O_RDWR;  /* Default mode */
    file->path = NULL;
#ifdef ERMFS_LOCKLESS
    atomic_init(&file->ref_count, 1);
    atomic_init(&file->buffer_busy, false);
#else
    file->ref_count = 1;
#endif
    
    /* Initialize mutex */
    if (pthread_mutex_init(&file->mutex, NULL) != 0) {
        erm_free(file->data, file->capacity);
        free(file);
        errno = ENOMEM;
        return NULL;
    }
    
    return file;
}

/* Helper function to ensure file data is decompressed before access */
static int ensure_decompressed(erm_file *file) {
    if (!file || !file->compressed) {
        return 0; /* Nothing to do */
    }
    
    /* Decompress the data */
    size_t decompressed_size;
    void *decompressed_data = erm_decompress(file->data, file->size, &decompressed_size);
    if (!decompressed_data) {
        return -1; /* Decompression failed */
    }
    
    /* Allocate the replacement before releasing the only valid copy. */
    void *replacement = erm_alloc(decompressed_size);
    if (!replacement) {
        free(decompressed_data);
        return -1;
    }

    memcpy(replacement, decompressed_data, decompressed_size);
    free(decompressed_data);
    erm_free(file->data, file->capacity);
    file->data = replacement;

    file->size = decompressed_size;
    file->capacity = decompressed_size;
    file->compressed = 0;
    file->original_size = 0;
    
    return 0;
}

ssize_t ermfs_write(erm_file *file, const void *data, size_t len) {
    if (!file || !data) {
        return -1;
    }
    
    /* Ensure data is decompressed before writing */
    if (ensure_decompressed(file) != 0) {
        return -1;
    }
    
    size_t required = file->size + len;
    if (required > file->capacity) {
        size_t newcap = file->capacity * 2;
        if (newcap < required) {
            newcap = required;
        }
        void *newdata = erm_resize(file->data, file->capacity, newcap);
        if (!newdata) {
            return -1;
        }
        file->data = newdata;
        file->capacity = newcap;
    }
    memcpy((char *)file->data + file->size, data, len);
    file->size += len;
    return (ssize_t)len;
}

void *ermfs_data(erm_file *file) {
    if (!file) {
        return NULL;
    }
    
    /* Ensure data is decompressed before returning pointer */
    if (ensure_decompressed(file) != 0) {
        return NULL;
    }
    
    return file->data;
}

size_t ermfs_size(erm_file *file) {
    if (!file) {
        return 0;
    }
    
    /* Return original size if compressed, current size otherwise */
    return file->compressed ? file->original_size : file->size;
}

void ermfs_close(erm_file *file) {
    if (!file) {
        return;
    }
    
    /* Skip compression if already compressed or no data */
    if (file->compressed || file->size == 0) {
        return;
    }
    
    /* Compress the data */
    size_t compressed_size;
    void *compressed_data = erm_compress(file->data, file->size, &compressed_size);
    if (!compressed_data) {
        /* Compression failed, leave data uncompressed */
        return;
    }
    
    /* Preserve the original buffer and metadata if allocation fails. */
    void *replacement = erm_alloc(compressed_size);
    if (!replacement) {
        free(compressed_data);
        return;
    }

    memcpy(replacement, compressed_data, compressed_size);
    free(compressed_data);
    erm_free(file->data, file->capacity);
    file->data = replacement;
    file->original_size = file->size;
    file->size = compressed_size;
    file->capacity = compressed_size;
    file->compressed = 1;
}

void ermfs_destroy(erm_file *file) {
    if (!file) {
        return;
    }
    
#ifdef ERMFS_LOCKLESS
    /* Each reference is released once; only the 1 -> 0 transition frees. */
    if (atomic_fetch_sub(&file->ref_count, 1) != 1)
        return;
#else
    ermfs_lock_file(file);
    int last = --file->ref_count == 0;
    ermfs_unlock_file(file);
    if (!last)
        return;
#endif
    erm_free(file->data, file->capacity);
    free(file->path);
    pthread_mutex_destroy(&file->mutex);
    free(file);
}

/* === VFS File Descriptor Table === */

#define ERMFS_MAX_FILES 1024
#define ERMFS_FD_OFFSET 1000  /* Start file descriptors at 1000 to avoid conflicts */

/*
 * FD slot state:
 *  0 = free, INT_MIN = reserved during publication,
 *  >0 = live (one base reference plus active operations),
 *  <0 = closing (same outstanding count, negated).
 * Slots are statically zero-initialized. Each operation pins the slot, so close
 * cannot recycle its file pointer or offset until all outstanding calls finish.
 */
typedef struct {
    erm_file *file;
    atomic_int state;
    int fd_mode;
    _Atomic(off_t) position;
} fd_entry;

static fd_entry fd_table[ERMFS_MAX_FILES];

/* === File Registry for Path-Based Lookup === */

#define ERMFS_MAX_REGISTRY_FILES 1024

static struct {
    erm_file *file;
    char *path;
#ifdef ERMFS_LOCKLESS
    atomic_int in_use;
#else
    int in_use;
#endif
} file_registry[ERMFS_MAX_REGISTRY_FILES];

static pthread_mutex_t file_registry_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Serialize first-create/removal for the same hash stripe. This is atomic
 * striping, not a lock-free hashmap; independent stripes can progress. */
#define ERMFS_PATH_STRIPES 64
static atomic_bool path_busy[ERMFS_PATH_STRIPES];

static unsigned path_hash(const char *path) {
    unsigned hash = 2166136261u;
    for (; *path; ++path)
        hash = (hash ^ (unsigned char)*path) * 16777619u;
    return hash;
}

static unsigned path_lock(const char *path) {
    unsigned stripe = path_hash(path) % ERMFS_PATH_STRIPES;
    bool expected = false;
    while (!atomic_compare_exchange_weak(&path_busy[stripe], &expected, true)) {
        expected = false;
        sched_yield();
    }
    return stripe;
}

static void path_unlock(unsigned stripe) {
    atomic_store(&path_busy[stripe], false);
}

#ifdef ERMFS_LOCKLESS
/* Positive registry states contain the registry's own slot reference plus
 * lookup pins. A reserved slot (-1) is neither published nor readable. */
static bool registry_pin(int i) {
    int state = atomic_load(&file_registry[i].in_use);
    while (state > 0 && state < INT_MAX) {
        if (atomic_compare_exchange_weak(&file_registry[i].in_use, &state, state + 1))
            return true;
    }
    return false;
}

static void registry_unpin(int i) {
    int state = atomic_load(&file_registry[i].in_use);
    while (!atomic_compare_exchange_weak(&file_registry[i].in_use, &state,
                                        state > 0 ? state - 1 : state + 1))
        ;
}
#endif

/* Static storage is initialized before any thread can access it. */
/* Find file by path in registry (increments ref_count on success) */
static erm_file *find_file_by_path(const char *path) {
    unsigned start = path_hash(path);
#ifdef ERMFS_LOCKLESS
    if (ermfs_is_lockless()) {
        for (int probe = 0; probe < ERMFS_MAX_REGISTRY_FILES; probe++) {
            int i = (start + probe) % ERMFS_MAX_REGISTRY_FILES;
            if (!registry_pin(i))
                continue;
            if (strcmp(file_registry[i].path, path) == 0) {
                erm_file *file = file_registry[i].file;
                atomic_fetch_add(&file->ref_count, 1);
                registry_unpin(i);
                return file;
            }
            registry_unpin(i);
        }
        return NULL;
    }
#endif
    pthread_mutex_lock(&file_registry_mutex);
    for (int probe = 0; probe < ERMFS_MAX_REGISTRY_FILES; probe++) {
        int i = (start + probe) % ERMFS_MAX_REGISTRY_FILES;
        if (file_registry[i].in_use &&
            file_registry[i].path &&
            strcmp(file_registry[i].path, path) == 0) {
            erm_file *file = file_registry[i].file;
            ermfs_lock_file(file);
#ifdef ERMFS_LOCKLESS
            atomic_fetch_add(&file->ref_count, 1);
#else
            file->ref_count++;
#endif
            ermfs_unlock_file(file);
            pthread_mutex_unlock(&file_registry_mutex);
            return file;
        }
    }
    pthread_mutex_unlock(&file_registry_mutex);
    return NULL;
}

erm_file *ermfs_find_file_by_path(const char *path) {
    if (!path)
        return NULL;
    unsigned stripe = path_lock(path);
    erm_file *file = find_file_by_path(path);
    path_unlock(stripe);
    return file;
}

/* Register file in registry */
static int register_file(erm_file *file, const char *path) {
    unsigned start = path_hash(path);
#ifdef ERMFS_LOCKLESS
    if (ermfs_is_lockless()) {
        for (int probe = 0; probe < ERMFS_MAX_REGISTRY_FILES; probe++) {
            int i = (start + probe) % ERMFS_MAX_REGISTRY_FILES;
            int expected = 0;
            if (atomic_compare_exchange_strong(&file_registry[i].in_use, &expected, -1)) {
                file_registry[i].file = file;
                file_registry[i].path = malloc(strlen(path) + 1);
                if (!file_registry[i].path) {
                    atomic_store(&file_registry[i].in_use, 0);
                    errno = ENOMEM;
                    return -1;
                }
                strcpy(file_registry[i].path, path);

                atomic_fetch_add(&file->ref_count, 1);
                atomic_store(&file_registry[i].in_use, 1);
                return 0;
            }
        }
        errno = ENFILE;
        return -1;
    }
#endif
    pthread_mutex_lock(&file_registry_mutex);
    for (int probe = 0; probe < ERMFS_MAX_REGISTRY_FILES; probe++) {
        int i = (start + probe) % ERMFS_MAX_REGISTRY_FILES;
        if (!file_registry[i].in_use) {
            file_registry[i].file = file;
            file_registry[i].path = malloc(strlen(path) + 1);
            if (!file_registry[i].path) {
                pthread_mutex_unlock(&file_registry_mutex);
                errno = ENOMEM;
                return -1;
            }
            strcpy(file_registry[i].path, path);
#ifdef ERMFS_LOCKLESS
            atomic_store(&file_registry[i].in_use, 1);
#else
            file_registry[i].in_use = 1;
#endif
            
            /* Registry holds a reference to the file */
            ermfs_lock_file(file);
#ifdef ERMFS_LOCKLESS
            atomic_fetch_add(&file->ref_count, 1);
#else
            file->ref_count++;
#endif
            ermfs_unlock_file(file);
            
            pthread_mutex_unlock(&file_registry_mutex);
            return 0;
        }
    }
    pthread_mutex_unlock(&file_registry_mutex);
    errno = ENFILE;  /* Too many open files */
    return -1;
}

/* Remove an uncompressed object only when the closing descriptor and registry
 * own the two remaining file references. The caller still owns its FD ref. */
static void unregister_unused_file(erm_file *file) {
#ifdef ERMFS_LOCKLESS
    if (ermfs_is_lockless()) {
        for (int i = 0; i < ERMFS_MAX_REGISTRY_FILES; i++) {
            if (!registry_pin(i))
                continue;
            if (file_registry[i].file != file) {
                registry_unpin(i);
                continue;
            }
            /* Mark as closing while retaining our own pin. Same-key
             * callers are serialized by path_lock; unrelated lookups may
             * briefly hold a pin and can finish independently. */
            int state = atomic_load(&file_registry[i].in_use);
            while (!atomic_compare_exchange_weak(&file_registry[i].in_use,
                                                &state, -state))
                ;
            registry_unpin(i);
            while (atomic_load(&file_registry[i].in_use) != -1)
                sched_yield();
            if (atomic_load(&file->ref_count) == 2 && !file->compressed) {
                free(file_registry[i].path);
                file_registry[i].file = NULL;
                file_registry[i].path = NULL;
                ermfs_destroy(file);
                atomic_store(&file_registry[i].in_use, 0);
            } else {
                atomic_store(&file_registry[i].in_use, 1);
            }
            return;
        }
        return;
    }
#endif
    pthread_mutex_lock(&file_registry_mutex);
    for (int i = 0; i < ERMFS_MAX_REGISTRY_FILES; i++) {
        if (!file_registry[i].in_use || file_registry[i].file != file)
            continue;
        ermfs_lock_file(file);
        bool unused = file->ref_count == 2 && !file->compressed;
        ermfs_unlock_file(file);
        if (unused) {
            free(file_registry[i].path);
            file_registry[i].file = NULL;
            file_registry[i].path = NULL;
            file_registry[i].in_use = 0;
            ermfs_destroy(file);
        }
        break;
    }
    pthread_mutex_unlock(&file_registry_mutex);
}

/* Lock and unlock helpers for internal modules */
void ermfs_lock_file(erm_file *file) {
    if (!file) return;
#ifdef ERMFS_LOCKLESS
    if (ermfs_is_lockless()) {
        /* Mutable mmap/compression state still requires exclusive access.
         * This per-file atomic gate is NOT a lock-free buffer algorithm; it
         * prevents races until immutable snapshots/reclamation are available. */
        bool expected = false;
        while (!atomic_compare_exchange_weak(&file->buffer_busy, &expected, true)) {
            expected = false;
            sched_yield();
        }
    } else {
        pthread_mutex_lock(&file->mutex);
    }
#else
    pthread_mutex_lock(&file->mutex);
#endif
}

void ermfs_unlock_file(erm_file *file) {
    if (!file) return;
#ifdef ERMFS_LOCKLESS
    if (ermfs_is_lockless()) {
        atomic_store(&file->buffer_busy, false);
    } else {
        pthread_mutex_unlock(&file->mutex);
    }
#else
    pthread_mutex_unlock(&file->mutex);
#endif
}

/* Allocate and publish a descriptor only after initialization is complete. */
static ermfs_fd_t alloc_fd(erm_file *file, int fd_mode) {
    for (int i = 0; i < ERMFS_MAX_FILES; i++) {
        int expected = 0;
        if (atomic_compare_exchange_strong(&fd_table[i].state, &expected, INT_MIN)) {
            fd_table[i].file = file;
            fd_table[i].fd_mode = fd_mode;
            atomic_store(&fd_table[i].position, 0);
            atomic_store(&fd_table[i].state, 1);
            return ERMFS_FD_OFFSET + i;
        }
    }
    errno = EMFILE;
    return -1;
}

static fd_entry *fd_slot(ermfs_fd_t fd) {
    if (fd < ERMFS_FD_OFFSET || fd >= ERMFS_FD_OFFSET + ERMFS_MAX_FILES) {
        errno = EBADF;
        return NULL;
    }
    return &fd_table[fd - ERMFS_FD_OFFSET];
}

static fd_entry *fd_acquire(ermfs_fd_t fd) {
    fd_entry *entry = fd_slot(fd);
    if (!entry)
        return NULL;
    int state = atomic_load(&entry->state);
    while (state > 0 && state < INT_MAX) {
        if (atomic_compare_exchange_weak(&entry->state, &state, state + 1))
            return entry;
    }
    errno = EBADF;
    return NULL;
}

static void fd_release(fd_entry *entry) {
    int state = atomic_load(&entry->state);
    while (!atomic_compare_exchange_weak(&entry->state, &state,
                                        state > 0 ? state - 1 : state + 1))
        ;
}

static fd_entry *fd_begin_close(ermfs_fd_t fd) {
    fd_entry *entry = fd_slot(fd);
    if (!entry)
        return NULL;
    int state = atomic_load(&entry->state);
    while (state > 0) {
        if (atomic_compare_exchange_weak(&entry->state, &state, -state)) {
            /* Existing operations may finish; no new ones can acquire. */
            while (atomic_load(&entry->state) != -1)
                sched_yield();
            return entry;
        }
    }
    errno = EBADF;
    return NULL;
}

static void fd_finish_close(fd_entry *entry) {
    entry->file = NULL;
    entry->fd_mode = 0;
    atomic_store(&entry->position, 0);
    atomic_store(&entry->state, 0);
}

/* === VFS API Implementation === */

ermfs_fd_t ermfs_open(const char *path, int flags) {
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    
    /* Try to find existing file first */
    unsigned stripe = path_lock(path);
    erm_file *file = find_file_by_path(path);
    
    if (!file) {
        /* Create a new file */
        file = ermfs_create(4096);
        if (!file) {
            path_unlock(stripe);
            return -1;  /* errno already set by ermfs_create */
        }
        
        /* Set file properties */
        file->mode = flags & (O_RDONLY | O_WRONLY | O_RDWR);
        if (file->mode == 0) {
            file->mode = O_RDONLY;  /* Default to read-only */
        }
        
        /* Copy the path */
        file->path = malloc(strlen(path) + 1);
        if (!file->path) {
            ermfs_destroy(file);
            errno = ENOMEM;
            path_unlock(stripe);
            return -1;
        }
        strcpy(file->path, path);
        
        /* Register file in registry */
        if (register_file(file, path) != 0) {
            ermfs_destroy(file);
            path_unlock(stripe);
            return -1;  /* errno already set by register_file */
        }
    }
    
    path_unlock(stripe);

    /* Determine FD mode (can be more restrictive than file mode) */
    int fd_mode = flags & (O_RDONLY | O_WRONLY | O_RDWR);
    if (fd_mode == 0) {
        fd_mode = O_RDONLY;
    }
    
    /* Check if requested mode is compatible with file mode */
    if ((fd_mode & O_WRONLY) && (file->mode == O_RDONLY)) {
        errno = EACCES;
        ermfs_destroy(file);  /* This will decrement ref_count */
        return -1;
    }
    if ((fd_mode & O_RDONLY) && (file->mode == O_WRONLY)) {
        errno = EACCES;
        ermfs_destroy(file);  /* This will decrement ref_count */
        return -1;
    }
    
    /* Allocate file descriptor */
    ermfs_fd_t fd = alloc_fd(file, fd_mode);
    if (fd == -1) {
        ermfs_destroy(file);  /* This will decrement ref_count */
        return -1;  /* errno already set by alloc_fd */
    }
    
    return fd;
}

ssize_t ermfs_read(ermfs_fd_t fd, void *buf, size_t len) {
    fd_entry *entry = fd_acquire(fd);
    if (!entry)
        return -1;
    erm_file *file = entry->file;
    if (!file || !buf) {
        errno = file ? EINVAL : EBADF;
        fd_release(entry);
        return -1;
    }
    
    /* Check if file descriptor is open for reading */
    int fd_mode = entry->fd_mode;
    if (fd_mode == -1) {
        errno = EBADF;
        fd_release(entry);
        return -1;
    }
    if (fd_mode == O_WRONLY) {
        errno = EBADF;
        fd_release(entry);
        return -1;  /* File not open for reading */
    }
    
    ermfs_lock_file(file);
    
    /* Ensure data is decompressed before reading */
    if (ensure_decompressed(file) != 0) {
        ermfs_unlock_file(file);
        errno = EIO;
        fd_release(entry);
        return -1;
    }
    
    /* Use one offset snapshot for the bounds check and copy. */
    off_t position = atomic_load(&entry->position);
    if (position >= (off_t)file->size) {
        ermfs_unlock_file(file);
        fd_release(entry);
        return 0;  /* EOF */
    }
    
    /* Calculate how much we can actually read */
    size_t available = file->size - position;
    size_t to_read = (len < available) ? len : available;
    
    /* Copy data to buffer */
    memcpy(buf, (char *)file->data + position, to_read);
    atomic_store(&entry->position, position + (off_t)to_read);
    
    ermfs_unlock_file(file);
    fd_release(entry);
    return (ssize_t)to_read;
}

ssize_t ermfs_write_fd(ermfs_fd_t fd, const void *buf, size_t len) {
    fd_entry *entry = fd_acquire(fd);
    if (!entry)
        return -1;
    erm_file *file = entry->file;
    if (!file || !buf) {
        errno = file ? EINVAL : EBADF;
        fd_release(entry);
        return -1;
    }
    
    /* Check if file descriptor is open for writing */
    int fd_mode = entry->fd_mode;
    if (fd_mode == -1) {
        errno = EBADF;
        fd_release(entry);
        return -1;
    }
    if (fd_mode == O_RDONLY) {
        errno = EBADF;
        fd_release(entry);
        return -1;  /* File not open for writing */
    }
    
    ermfs_lock_file(file);
    
    /* Ensure data is decompressed before writing */
    if (ensure_decompressed(file) != 0) {
        ermfs_unlock_file(file);
        errno = EIO;
        fd_release(entry);
        return -1;
    }
    
    /* Calculate required size using a single offset snapshot. */
    off_t position = atomic_load(&entry->position);
    off_t end;
    if (len > SSIZE_MAX || __builtin_add_overflow(position, (off_t)len, &end)) {
        ermfs_unlock_file(file);
        errno = EFBIG;
        fd_release(entry);
        return -1;
    }
    size_t required_end = (size_t)end;
    
    /* Expand file if necessary */
    if (required_end > file->capacity) {
        size_t newcap = file->capacity * 2;
        if (newcap < required_end) {
            newcap = required_end;
        }
        void *newdata = erm_resize(file->data, file->capacity, newcap);
        if (!newdata) {
            ermfs_unlock_file(file);
            errno = ENOMEM;
            fd_release(entry);
            return -1;
        }
        file->data = newdata;
        file->capacity = newcap;
    }
    
    /* Write data at current position */
    memcpy((char *)file->data + position, buf, len);
    atomic_store(&entry->position, end);
    
    /* Update file size if we wrote past the current end */
    if (end > (off_t)file->size) {
        file->size = end;
    }
    
    ermfs_unlock_file(file);
    fd_release(entry);
    return (ssize_t)len;
}

off_t ermfs_seek(ermfs_fd_t fd, off_t offset, int whence) {
    fd_entry *entry = fd_acquire(fd);
    if (!entry)
        return -1;
    erm_file *file = entry->file;
    if (!file) {
        errno = EBADF;
        fd_release(entry);
        return -1;
    }
    
    ermfs_lock_file(file);
    
    /* Ensure data is decompressed for size calculations */
    if (ensure_decompressed(file) != 0) {
        ermfs_unlock_file(file);
        errno = EIO;
        fd_release(entry);
        return -1;
    }
    
    off_t new_pos;
    switch (whence) {
        case SEEK_SET:
            new_pos = offset;
            break;
        case SEEK_CUR:
            new_pos = entry->position + offset;
            break;
        case SEEK_END:
            new_pos = (off_t)file->size + offset;
            break;
        default:
            ermfs_unlock_file(file);
            errno = EINVAL;
            fd_release(entry);
            return -1;  /* Invalid whence */
    }
    
    /* Validate new position (allow seeking past end for writes) */
    if (new_pos < 0) {
        ermfs_unlock_file(file);
        errno = EINVAL;
        fd_release(entry);
        return -1;
    }
    
    entry->position = new_pos;
    off_t result = new_pos;
    ermfs_unlock_file(file);
    fd_release(entry);
    return result;
}

int ermfs_stat(ermfs_fd_t fd, struct ermfs_stat *stat) {
    fd_entry *entry = fd_acquire(fd);
    if (!entry)
        return -1;
    erm_file *file = entry->file;
    if (!file || !stat) {
        errno = file ? EINVAL : EBADF;
        fd_release(entry);
        return -1;
    }
    
    ermfs_lock_file(file);
    stat->size = ermfs_size(file);  /* Use existing function that handles compression */
    stat->compressed = file->compressed;
    stat->mode = file->mode;
    ermfs_unlock_file(file);
    
    fd_release(entry);
    return 0;
}

int ermfs_close_fd(ermfs_fd_t fd) {
    fd_entry *entry = fd_begin_close(fd);
    if (!entry) {
        errno = EBADF;
        return -1;
    }
    
    erm_file *file = entry->file;

    /* Compression is serialized with other file operations in locked mode. */
    ermfs_lock_file(file);
    ermfs_close(file);
    bool compressed = file->compressed;
    ermfs_unlock_file(file);

    if (!compressed) {
        unsigned stripe = path_lock(file->path);
        unregister_unused_file(file);
        path_unlock(stripe);
    }
    ermfs_destroy(file);
    fd_finish_close(entry);
    return 0;
}

int ermfs_truncate(ermfs_fd_t fd, off_t length) {
    fd_entry *entry = fd_acquire(fd);
    if (!entry)
        return -1;
    erm_file *file = entry->file;
    if (!file) {
        errno = EBADF;
        fd_release(entry);
        return -1;
    }
    
    if (length < 0) {
        errno = EINVAL;
        fd_release(entry);
        return -1;
    }
    
    /* Check if file descriptor is open for writing */
    int fd_mode = entry->fd_mode;
    if (fd_mode == -1) {
        errno = EBADF;
        fd_release(entry);
        return -1;
    }
    if (fd_mode == O_RDONLY) {
        errno = EBADF;
        fd_release(entry);
        return -1;  /* File not open for writing */
    }
    
    ermfs_lock_file(file);
    
    /* Ensure data is decompressed before truncating */
    if (ensure_decompressed(file) != 0) {
        ermfs_unlock_file(file);
        errno = EIO;
        fd_release(entry);
        return -1;
    }
    
    size_t new_size = (size_t)length;
    
    /* If truncating to larger size, we might need to expand capacity */
    if (new_size > file->capacity) {
        size_t newcap = file->capacity * 2;
        if (newcap < new_size) {
            newcap = new_size;
        }
        void *newdata = erm_resize(file->data, file->capacity, newcap);
        if (!newdata) {
            ermfs_unlock_file(file);
            errno = ENOMEM;
            fd_release(entry);
            return -1;
        }
        file->data = newdata;
        file->capacity = newcap;
        
        /* Zero out the new space */
        if (new_size > file->size) {
            memset((char *)file->data + file->size, 0, new_size - file->size);
        }
    }
    
    file->size = new_size;
    
    
    ermfs_unlock_file(file);
    fd_release(entry);
    return 0;
}
