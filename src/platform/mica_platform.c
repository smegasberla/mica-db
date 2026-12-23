/*
 * mica_platform.c - operating system glue, allocator, buffers, CRC32.
 *
 * Everything that touches the OS lives here so the rest of the engine stays
 * portable.  No third party code is used.
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "mica_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

/* =========================================================================
 * Errors
 * ====================================================================== */

int mica_err_set(mica_err *err, int code, const char *fmt, ...) {
    if (err) {
        err->code = code;
        err->msg[0] = '\0';
        if (fmt) {
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(err->msg, sizeof(err->msg), fmt, ap);
            va_end(ap);
        }
    }
    return code;
}

void mica_err_clear(mica_err *err) {
    if (err) {
        err->code = MICA_OK;
        err->msg[0] = '\0';
    }
}

const char *mica_strerror(int code) {
    switch (code) {
        case MICA_OK:                   return "success";
        case MICA_DONE:                 return "end of iteration";
        case MICA_ERR_INVALID_ARG:      return "invalid argument";
        case MICA_ERR_NOMEM:            return "out of memory";
        case MICA_ERR_IO:               return "input/output error";
        case MICA_ERR_NOT_FOUND:        return "not found";
        case MICA_ERR_EXISTS:           return "already exists";
        case MICA_ERR_DUPLICATE_KEY:    return "duplicate primary key";
        case MICA_ERR_UNIQUE_VIOLATION: return "unique index violation";
        case MICA_ERR_TXN_ACTIVE:       return "a transaction is already open";
        case MICA_ERR_NO_TXN:           return "no transaction is open";
        case MICA_ERR_BUSY:             return "database busy";
        case MICA_ERR_CORRUPT:          return "database is corrupt";
        case MICA_ERR_FORMAT:           return "not a MicaDB database file";
        case MICA_ERR_VERSION:          return "unsupported database format version";
        case MICA_ERR_KEY_TOO_LARGE:    return "key too large for the page size";
        case MICA_ERR_VALUE_TOO_LARGE:  return "value too large";
        case MICA_ERR_NOT_INDEXABLE:    return "field value cannot be indexed";
        case MICA_ERR_READONLY:         return "database is read-only";
        case MICA_ERR_LIMIT:            return "documented engine limit exceeded";
        case MICA_ERR_INTERNAL:         return "internal error";
        case MICA_ERR_TXN_ABORTED:      return "transaction was rolled back";
        case MICA_ERR_CHECKSUM:         return "checksum mismatch";
        case MICA_ERR_LOCKED:           return "database file is locked";
        case MICA_ERR_NOT_EMPTY:        return "collection is not empty";
        default:                        return "unknown error";
    }
}

const char *mica_version(void) { return MICA_VERSION_STRING; }

/* =========================================================================
 * Tracked allocator
 *
 * Every block carries a 16 byte header holding its size so the engine can
 * report its own memory usage exactly.  16 bytes keeps the payload aligned
 * the way malloc() would have.
 * ====================================================================== */

#define MICA_ALLOC_HDR 16

static atomic_uint_fast64_t g_mem_used = 0;

void *mica_malloc(size_t size) {
    size_t total;
    if (mica_add_ovf(size, MICA_ALLOC_HDR, &total)) return NULL;
    uint8_t *raw = (uint8_t *)malloc(total);
    if (!raw) return NULL;
    mica_wr64(raw, (uint64_t)size);
    atomic_fetch_add_explicit(&g_mem_used, (uint64_t)size, memory_order_relaxed);
    return raw + MICA_ALLOC_HDR;
}

void *mica_calloc(size_t count, size_t size) {
    size_t bytes;
    if (mica_mul_ovf(count, size, &bytes)) return NULL;
    void *p = mica_malloc(bytes);
    if (p) memset(p, 0, bytes);
    return p;
}

void *mica_realloc(void *ptr, size_t size) {
    if (!ptr) return mica_malloc(size);
    if (size == 0) {
        mica_mfree(ptr);
        return NULL;
    }
    uint8_t *raw = (uint8_t *)ptr - MICA_ALLOC_HDR;
    size_t old = (size_t)mica_rd64(raw);
    size_t total;
    if (mica_add_ovf(size, MICA_ALLOC_HDR, &total)) return NULL;
    uint8_t *nraw = (uint8_t *)realloc(raw, total);
    if (!nraw) return NULL;
    mica_wr64(nraw, (uint64_t)size);
    if (size > old)
        atomic_fetch_add_explicit(&g_mem_used, (uint64_t)(size - old), memory_order_relaxed);
    else
        atomic_fetch_sub_explicit(&g_mem_used, (uint64_t)(old - size), memory_order_relaxed);
    return nraw + MICA_ALLOC_HDR;
}

void mica_mfree(void *ptr) {
    if (!ptr) return;
    uint8_t *raw = (uint8_t *)ptr - MICA_ALLOC_HDR;
    size_t size = (size_t)mica_rd64(raw);
    atomic_fetch_sub_explicit(&g_mem_used, (uint64_t)size, memory_order_relaxed);
    free(raw);
}

uint64_t mica_mem_used(void) {
    return (uint64_t)atomic_load_explicit(&g_mem_used, memory_order_relaxed);
}

/* Public: bytes currently held by the library's own allocator. */
uint64_t mica_memory_usage(void) {
    return mica_mem_used();
}

void mica_free(void *ptr) { mica_mfree(ptr); }

char *mica_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char *)mica_malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n + 1);
    return p;
}

char *mica_strndup(const char *s, size_t len) {
    char *p = (char *)mica_malloc(len + 1);
    if (!p) return NULL;
    if (len) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

/* =========================================================================
 * Growable buffer
 * ====================================================================== */

void mica_buf_init(mica_buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

void mica_buf_free(mica_buf *b) {
    mica_mfree(b->data);
    mica_buf_init(b);
}

void mica_buf_reset(mica_buf *b) {
    b->len = 0;
    b->oom = 0;
}

int mica_buf_reserve(mica_buf *b, size_t extra) {
    if (b->oom) return MICA_ERR_NOMEM;
    size_t need;
    if (mica_add_ovf(b->len, extra, &need)) {
        b->oom = 1;
        return MICA_ERR_NOMEM;
    }
    if (need <= b->cap) return MICA_OK;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    uint8_t *n = (uint8_t *)mica_realloc(b->data, cap);
    if (!n) {
        b->oom = 1;
        return MICA_ERR_NOMEM;
    }
    b->data = n;
    b->cap = cap;
    return MICA_OK;
}

int mica_buf_append(mica_buf *b, const void *data, size_t len) {
    if (b->oom) return MICA_ERR_NOMEM;
    if (len == 0) return MICA_OK;
    int rc = mica_buf_reserve(b, len);
    if (rc != MICA_OK) return rc;
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return MICA_OK;
}

int mica_buf_append_u8(mica_buf *b, uint8_t v) { return mica_buf_append(b, &v, 1); }

int mica_buf_append_u16(mica_buf *b, uint16_t v) {
    uint8_t tmp[2];
    mica_wr16(tmp, v);
    return mica_buf_append(b, tmp, 2);
}

int mica_buf_append_u32(mica_buf *b, uint32_t v) {
    uint8_t tmp[4];
    mica_wr32(tmp, v);
    return mica_buf_append(b, tmp, 4);
}

int mica_buf_append_u64(mica_buf *b, uint64_t v) {
    uint8_t tmp[8];
    mica_wr64(tmp, v);
    return mica_buf_append(b, tmp, 8);
}

int mica_buf_append_str(mica_buf *b, const char *s) {
    return mica_buf_append(b, s, strlen(s));
}

int mica_buf_append_zeros(mica_buf *b, size_t n) {
    if (b->oom) return MICA_ERR_NOMEM;
    int rc = mica_buf_reserve(b, n);
    if (rc != MICA_OK) return rc;
    memset(b->data + b->len, 0, n);
    b->len += n;
    return MICA_OK;
}

void mica_buf_detach(mica_buf *b, void **out, size_t *len) {
    *out = b->data;
    *len = b->len;
    mica_buf_init(b);
}

/* =========================================================================
 * Arena
 * ====================================================================== */

#define MICA_ARENA_MIN_CHUNK 4096

void mica_arena_init(mica_arena *a) {
    a->head = NULL;
    a->total = 0;
}

void *mica_arena_alloc(mica_arena *a, size_t size) {
    size_t aligned = (size + 15u) & ~(size_t)15u;
    if (aligned < size) return NULL; /* overflow */
    if (!a->head || a->head->cap - a->head->used < aligned) {
        size_t cap = aligned > MICA_ARENA_MIN_CHUNK ? aligned : MICA_ARENA_MIN_CHUNK;
        size_t total;
        if (mica_add_ovf(sizeof(mica_arena_chunk), cap, &total)) return NULL;
        mica_arena_chunk *c = (mica_arena_chunk *)mica_malloc(total);
        if (!c) return NULL;
        c->next = a->head;
        c->used = 0;
        c->cap = cap;
        a->head = c;
        a->total += total;
    }
    void *p = (uint8_t *)(a->head + 1) + a->head->used;
    a->head->used += aligned;
    return p;
}

void *mica_arena_calloc(mica_arena *a, size_t size) {
    void *p = mica_arena_alloc(a, size);
    if (p) memset(p, 0, size);
    return p;
}

void mica_arena_free(mica_arena *a) {
    mica_arena_chunk *c = a->head;
    while (c) {
        mica_arena_chunk *next = c->next;
        mica_mfree(c);
        c = next;
    }
    a->head = NULL;
    a->total = 0;
}

/* =========================================================================
 * Fault injection (test builds only)
 * ====================================================================== */

#ifdef MICA_FAULT_INJECTION
static long fi_writes = 0;
static long fi_crash_at = -1;
static long fi_fail_at = -1;
static long fi_fsyncs = 0;
static long fi_crash_fsync_at = -1;

void mica_fi_reset(void) {
    fi_writes = 0;
    fi_crash_at = -1;
    fi_fail_at = -1;
    fi_fsyncs = 0;
    fi_crash_fsync_at = -1;
}
void mica_fi_crash_after_writes(long n) { fi_crash_at = n; }
void mica_fi_fail_after_writes(long n) { fi_fail_at = n; }
void mica_fi_crash_after_fsyncs(long n) { fi_crash_fsync_at = n; }
long mica_fi_write_count(void) { return fi_writes; }

/* Returns 1 when the caller must not perform the write itself. */
static int fi_before_write(int fd, const void *buf, size_t len, int *err_out) {
    long n = ++fi_writes;
    if (fi_crash_at >= 0 && n == fi_crash_at) {
        /* Torn write: emit half of the buffer, then vanish without running
         * any cleanup, exactly like a power cut mid-syscall. */
        if (len > 1) {
            ssize_t w = write(fd, buf, len / 2);
            (void)w;
        }
        _exit(9);
    }
    if (fi_fail_at >= 0 && n == fi_fail_at) {
        *err_out = EIO;
        return 1;
    }
    return 0;
}

static int fi_before_fsync(void) {
    long n = ++fi_fsyncs;
    if (fi_crash_fsync_at >= 0 && n == fi_crash_fsync_at) _exit(9);
    return 0;
}
#else
#define fi_before_write(fd, buf, len, err_out) 0
#define fi_before_fsync() 0
#endif

/* =========================================================================
 * File I/O
 * ====================================================================== */

int mica_os_open_rw(const char *path, int create, int *fd, mica_err *err) {
    int flags = O_RDWR | (create ? O_CREAT : 0);
    int f = open(path, flags, 0644);
    if (f < 0) {
        return mica_err_set(err, MICA_ERR_IO, "cannot open '%s': %s", path,
                            strerror(errno));
    }
    *fd = f;
    return MICA_OK;
}

int mica_os_open_ro(const char *path, int *fd, mica_err *err) {
    int f = open(path, O_RDONLY);
    if (f < 0) {
        if (errno == ENOENT)
            return mica_err_set(err, MICA_ERR_NOT_FOUND, "file '%s' does not exist", path);
        return mica_err_set(err, MICA_ERR_IO, "cannot open '%s': %s", path,
                            strerror(errno));
    }
    *fd = f;
    return MICA_OK;
}

int mica_os_close(int fd) {
    if (fd < 0) return MICA_OK;
    if (close(fd) != 0 && errno != EINTR) return MICA_ERR_IO;
    return MICA_OK;
}

int mica_os_pread(int fd, void *buf, size_t len, uint64_t off, mica_err *err) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return mica_err_set(err, MICA_ERR_IO, "read failed at offset %llu: %s",
                                (unsigned long long)(off + done), strerror(errno));
        }
        if (n == 0) break; /* short read: caller validates the length */
        done += (size_t)n;
    }
    if (done != len)
        return mica_err_set(err, MICA_ERR_IO,
                            "short read at offset %llu (%zu of %zu bytes)",
                            (unsigned long long)off, done, len);
    return MICA_OK;
}

int mica_os_pwrite(int fd, const void *buf, size_t len, uint64_t off, mica_err *err) {
    int ioerr = 0;
    if (fi_before_write(fd, buf, len, &ioerr))
        return mica_err_set(err, MICA_ERR_IO, "injected write failure: %s",
                            strerror(ioerr));
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, p + done, len - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return mica_err_set(err, MICA_ERR_IO, "write failed at offset %llu: %s",
                                (unsigned long long)(off + done), strerror(errno));
        }
        done += (size_t)n;
    }
    return MICA_OK;
}

int mica_os_pwritev(int fd, const void *iov, int iovcnt, uint64_t offset, mica_err *err) {
    struct iovec *v = (struct iovec *)iov;
    /* The fault injector only sees the first segment; that is enough to
     * tear a WAL record in half. */
    if (iovcnt > 0) {
        int ioerr = 0;
        if (fi_before_write(fd, v[0].iov_base, v[0].iov_len, &ioerr))
            return mica_err_set(err, MICA_ERR_IO, "injected write failure: %s",
                                strerror(ioerr));
    }
    /* Positional write.  The log has a single writer and every reader uses
     * pread(), so seeking first is safe; pwritev() is not available
     * everywhere, and a plain writev() would depend on the file position,
     * which pwrite() of the header leaves at offset zero. */
    if (lseek(fd, (off_t)offset, SEEK_SET) == (off_t)-1)
        return mica_err_set(err, MICA_ERR_IO, "lseek failed: %s", strerror(errno));
    int idx = 0;
    while (idx < iovcnt) {
        ssize_t n = writev(fd, v + idx, iovcnt - idx);
        if (n < 0) {
            if (errno == EINTR) continue;
            return mica_err_set(err, MICA_ERR_IO, "writev failed: %s", strerror(errno));
        }
        size_t written = (size_t)n;
        while (idx < iovcnt && written >= v[idx].iov_len) {
            written -= v[idx].iov_len;
            idx++;
        }
        if (written > 0 && idx < iovcnt) {
            v[idx].iov_base = (uint8_t *)v[idx].iov_base + written;
            v[idx].iov_len -= written;
        }
    }
    return MICA_OK;
}

int mica_os_writev(int fd, const void *iov, int iovcnt, mica_err *err) {
    struct iovec *v = (struct iovec *)iov;
    /* The fault injector only sees the first segment; that is enough to
     * tear a WAL record in half. */
    if (iovcnt > 0) {
        int ioerr = 0;
        if (fi_before_write(fd, v[0].iov_base, v[0].iov_len, &ioerr))
            return mica_err_set(err, MICA_ERR_IO, "injected write failure: %s",
                                strerror(ioerr));
    }
    int idx = 0;
    while (idx < iovcnt) {
        ssize_t n = writev(fd, v + idx, iovcnt - idx);
        if (n < 0) {
            if (errno == EINTR) continue;
            return mica_err_set(err, MICA_ERR_IO, "writev failed: %s", strerror(errno));
        }
        size_t written = (size_t)n;
        while (idx < iovcnt && written >= v[idx].iov_len) {
            written -= v[idx].iov_len;
            idx++;
        }
        if (written > 0 && idx < iovcnt) {
            v[idx].iov_base = (uint8_t *)v[idx].iov_base + written;
            v[idx].iov_len -= written;
        }
    }
    return MICA_OK;
}

int mica_os_fsync(int fd, mica_err *err) {
    if (fi_before_fsync()) return MICA_ERR_IO;
    int rc;
    do {
        rc = fsync(fd);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0)
        return mica_err_set(err, MICA_ERR_IO, "fsync failed: %s", strerror(errno));
    return MICA_OK;
}

int mica_os_ftruncate(int fd, uint64_t size, mica_err *err) {
    int rc;
    do {
        rc = ftruncate(fd, (off_t)size);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0)
        return mica_err_set(err, MICA_ERR_IO, "truncate failed: %s", strerror(errno));
    return MICA_OK;
}

int mica_os_fsize(int fd, uint64_t *size, mica_err *err) {
    struct stat st;
    if (fstat(fd, &st) != 0)
        return mica_err_set(err, MICA_ERR_IO, "stat failed: %s", strerror(errno));
    if (st.st_size < 0) return mica_err_set(err, MICA_ERR_IO, "negative file size");
    *size = (uint64_t)st.st_size;
    return MICA_OK;
}

int mica_os_lock(int fd, int exclusive, mica_err *err) {
#ifdef __APPLE__
    /* flock() on macOS is fine, but be explicit about the operation. */
#endif
    int rc;
    do {
        rc = flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN)
            return mica_err_set(err, MICA_ERR_LOCKED,
                                "database file is locked by another handle");
        return mica_err_set(err, MICA_ERR_IO, "cannot lock file: %s", strerror(errno));
    }
    return MICA_OK;
}

void mica_os_unlock(int fd) {
    if (fd >= 0) (void)flock(fd, LOCK_UN);
}

int mica_os_sync_dir(const char *path, mica_err *err) {
    const char *slash = strrchr(path, '/');
    char *dir;
    if (slash) {
        size_t n = (size_t)(slash - path);
        if (n == 0) n = 1; /* "/foo" -> "/" */
        dir = mica_strndup(path, n);
    } else {
        dir = mica_strdup(".");
    }
    if (!dir) return mica_err_set(err, MICA_ERR_NOMEM, "out of memory");
    int fd = open(dir, O_RDONLY);
    mica_mfree(dir);
    if (fd < 0) return MICA_ERR_IO;
    int rc = fsync(fd);
    close(fd);
    if (rc != 0 && errno != EINVAL && errno != ENOTSUP)
        return mica_err_set(err, MICA_ERR_IO, "directory fsync failed: %s",
                            strerror(errno));
    return MICA_OK;
}

int mica_os_rename(const char *from, const char *to, mica_err *err) {
    if (rename(from, to) != 0)
        return mica_err_set(err, MICA_ERR_IO, "cannot rename '%s' to '%s': %s", from, to,
                            strerror(errno));
    return MICA_OK;
}

int mica_os_unlink(const char *path) {
    if (unlink(path) != 0 && errno != ENOENT) return MICA_ERR_IO;
    return MICA_OK;
}

int mica_os_exists(const char *path, int *exists) {
    struct stat st;
    *exists = (stat(path, &st) == 0) ? 1 : 0;
    return MICA_OK;
}

int mica_os_mkstemp_path(char *path_buf, size_t buf_len, int *fd) {
    size_t n = strlen(path_buf);
    /* The template needs the six X's *and* the terminating NUL. */
    if (n + 8 > buf_len) return MICA_ERR_INVALID_ARG;
    memcpy(path_buf + n, ".XXXXXX", 8);
    int f = mkstemp(path_buf);
    if (f < 0) return MICA_ERR_IO;
    *fd = f;
    return MICA_OK;
}

int64_t mica_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

void mica_sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

void mica_random_bytes(void *out, size_t len) {
    static int urandom_failed = 0;
    uint8_t *p = (uint8_t *)out;
    if (!urandom_failed) {
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) {
            size_t got = 0;
            while (got < len) {
                ssize_t n = read(fd, p + got, len - got);
                if (n <= 0) break;
                got += (size_t)n;
            }
            close(fd);
            if (got == len) return;
        }
        urandom_failed = 1;
    }
    /* Fallback: xorshift seeded from the clock and the pid.  Only used for
     * generating surrogate keys when /dev/urandom is unavailable. */
    static uint64_t state = 0;
    if (state == 0)
        state = (uint64_t)mica_now_ms() * 6364136223846793005ULL + (uint64_t)getpid();
    for (size_t i = 0; i < len; i++) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        p[i] = (uint8_t)(state >> 24);
    }
}

/* =========================================================================
 * CRC32 (IEEE 802.3, reflected, polynomial 0xEDB88320)
 *
 * Slicing-by-8: eight bytes are consumed per step, which makes the checksum
 * of a 4 KiB page several times cheaper than the byte-at-a-time loop.  The
 * value produced is identical to the simple algorithm, so the on-disk
 * format does not depend on which one is used.
 * ====================================================================== */

static uint32_t g_crc_table[8][256];
static pthread_once_t g_crc_once = PTHREAD_ONCE_INIT;

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crc_table[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = g_crc_table[0][i];
        for (int k = 1; k < 8; k++) {
            c = g_crc_table[0][c & 0xff] ^ (c >> 8);
            g_crc_table[k][i] = c;
        }
    }
}

static inline uint32_t crc_load_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

uint32_t mica_crc32(uint32_t crc, const void *data, size_t len) {
    pthread_once(&g_crc_once, crc_init);
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = crc ^ 0xffffffffu;
    while (len >= 8) {
        uint32_t one = crc_load_le32(p) ^ c;
        uint32_t two = crc_load_le32(p + 4);
        c = g_crc_table[7][one & 0xff] ^ g_crc_table[6][(one >> 8) & 0xff] ^
            g_crc_table[5][(one >> 16) & 0xff] ^ g_crc_table[4][one >> 24] ^
            g_crc_table[3][two & 0xff] ^ g_crc_table[2][(two >> 8) & 0xff] ^
            g_crc_table[1][(two >> 16) & 0xff] ^ g_crc_table[0][two >> 24];
        p += 8;
        len -= 8;
    }
    while (len--) c = g_crc_table[0][(c ^ *p++) & 0xff] ^ (c >> 8);
    return c ^ 0xffffffffu;
}
