#include "rn_hang.h"
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// The names of the last dumps. The name of a dump stays readable until RN_HANG_FILES further dumps have been made.
#define RN_HANG_FILES 8

// The mark of a line that did not fit into the buffer of the recorder.
#define RN_HANG_CUT " <line cut>"

// The seams of the host test: the clock of the dump and the file of the dump can be replaced, so that the host can make them fail. The marker
// tells the host test that the seams are there.
#define RN_HANG_TEST_SEAMS 1

struct rn_hang {
    pthread_mutex_t lock;
    _Atomic(void *) current;                   // the records of the command buffer that is in flight
    _Atomic uint64_t counter;                  // the number the recorder gives to the command buffers
    _Atomic uint64_t current_number;
    char state[RN_HANG_STATE_LINES][RN_HANG_STATE_TEXT];
    unsigned nstate;
    unsigned dropped;                          // the lines of the state of the card that did not fit
    char digests[RN_HANG_HISTORY][RN_HANG_TEXT];
    uint64_t numbers[RN_HANG_HISTORY];
    unsigned next, count;                      // where the next digest goes, and how many there are
    uint64_t dumps;                            // the number of the dumps that were made
    char files[RN_HANG_FILES][512];            // the names of the last dumps
    unsigned next_file;
};

// Reads the clock of the dump.
static int rn_hang_now(struct timespec *ts) { return clock_gettime(CLOCK_REALTIME, ts); }

// The clock of the dump. The host test replaces it, to make the clock fail.
static int (*rn_hang_clock)(struct timespec *ts) = rn_hang_now;

// The file of the dump. The host test replaces it, to make the write fail.
static FILE *(*rn_hang_fopen)(const char *path, const char *mode) = fopen;

// Puts the name of the file of the dump into the buffer of the caller. Returns 0 when the name fits, -1 when it does not.
static int rn_hang_path(char *buf, size_t size, const char *dir, const char *base, unsigned attempt) {
    const int n = attempt == 0 ? snprintf(buf, size, "%s/%s", dir, base) : snprintf(buf, size, "%s/%s-%u", dir, base, attempt);
    return (n < 0 || (size_t)n >= size) ? -1 : 0;
}

// Opens the file of the dump without writing over a file that is already there. The name of the file is put into the buffer of the caller.
static FILE *rn_hang_open(const char *dir, const char *base, char *path, size_t size) {
    for (unsigned attempt = 0; attempt < 1000; attempt++) {
        if (rn_hang_path(path, size, dir, base, attempt) != 0) return NULL;
        FILE *f = rn_hang_fopen(path, "wx");
        if (f) return f;
        if (errno != EEXIST) return NULL;
    }
    return NULL;
}

// Writes one line into the file of the dump and remembers that a write failed.
static void rn_hang_line(FILE *f, int *failed, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (vfprintf(f, fmt, ap) < 0) *failed = 1;
    va_end(ap);
}

// Marks a line that did not fit: the tail of the buffer is replaced by the mark, so that the reader of the file sees the cut.
static void rn_hang_mark_cut(char *buf, size_t size) {
    const size_t m = strlen(RN_HANG_CUT);
    memcpy(buf + size - 1 - m, RN_HANG_CUT, m);
    buf[size - 1] = 0;
}

// Puts one line of the state of the card into the buffer of the recorder. A line that does not fit is cut and marked.
static void rn_hang_state_line(char *buf, size_t size, const char *name, const char *value) {
    const int n = snprintf(buf, size, "%s = %s", name, value);
    if (n < 0) {
        buf[0] = 0;
        return;
    }
    if ((size_t)n >= size) rn_hang_mark_cut(buf, size);
}

// Puts the digest of a submission into the buffer of the recorder. A digest that does not fit is cut and marked.
static void rn_hang_digest_line(char *buf, size_t size, const char *digest) {
    if (!size) return;
    if (!digest || !digest[0]) {
        buf[0] = 0;
        return;
    }
    const size_t n = strnlen(digest, size);
    if (n < size) {
        memcpy(buf, digest, n + 1);
        return;
    }
    memcpy(buf, digest, size - 1);
    buf[size - 1] = 0;
    rn_hang_mark_cut(buf, size);
}

// Puts the note that says that the file of the dump is not whole into the file. It is the last thing in the file, and it can fail too.
static void rn_hang_truncated(FILE *f) { fprintf(f, "--- the dump is truncated: a write failed ---\n"); }

// Writes the dump into an open file: the header, the state of the card, the description of the command buffer in flight and the digests of the
// last submissions. Returns 0 when everything was written, -1 when a write failed.
static int rn_hang_dump_to(rn_hang *h, FILE *f, const struct timespec *ts, int time_known, uint64_t serial, const char *wait_path,
                            int wait_result, int recovered, rn_hang_describe_fn describe, void *ctx) {
    int failed = 0;
    void *records = NULL;

    pthread_mutex_lock(&h->lock);
    records = atomic_load_explicit(&h->current, memory_order_acquire);
    const uint64_t curNum = atomic_load_explicit(&h->current_number, memory_order_acquire);
    rn_hang_line(f, &failed, "rednavi hang dump\n");
    rn_hang_line(f, &failed, "pid %d\n", (int)getpid());
    if (time_known)
        rn_hang_line(f, &failed, "time %lld\n", (long long)ts->tv_sec);
    else
        rn_hang_line(f, &failed, "time unknown\n");
    rn_hang_line(f, &failed, "serial %llu\n", (unsigned long long)serial);
    rn_hang_line(f, &failed, "recorder number %llu\n", (unsigned long long)curNum);
    rn_hang_line(f, &failed, "wait %s\n", wait_path ? wait_path : "-");
    rn_hang_line(f, &failed, "wait result %d\n", wait_result);
    rn_hang_line(f, &failed, "recovery result %d\n", recovered);
    rn_hang_line(f, &failed, "--- the state of the card ---\n");
    for (unsigned i = 0; i < h->nstate; i++) rn_hang_line(f, &failed, "%s\n", h->state[i]);
    if (h->dropped) rn_hang_line(f, &failed, "--- %u lines of the state of the card were dropped ---\n", h->dropped);
    pthread_mutex_unlock(&h->lock);

    // The description is written by the caller, into the file of the dump. The lock of the recorder is not held here: the callback belongs to
    // the caller and must not be able to deadlock the recorder.
    rn_hang_line(f, &failed, "--- the command buffer in flight ---\n");
    if (describe) {
        describe(ctx, records, f);
        if (ferror(f)) failed = 1;
    } else {
        rn_hang_line(f, &failed, "no description\n");
    }

    pthread_mutex_lock(&h->lock);
    rn_hang_line(f, &failed, "--- the last submissions ---\n");
    for (unsigned i = 0; i < h->count; i++) {
        const unsigned k = (h->next + RN_HANG_HISTORY - h->count + i) % RN_HANG_HISTORY;
        rn_hang_line(f, &failed, "%llu %s\n", (unsigned long long)h->numbers[k], h->digests[k]);
    }
    pthread_mutex_unlock(&h->lock);

    if (ferror(f)) failed = 1;
    return failed ? -1 : 0;
}

rn_hang *rn_hang_create(void) {
    rn_hang *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    pthread_mutex_init(&h->lock, NULL);
    return h;
}

void rn_hang_destroy(rn_hang *h) {
    if (!h) return;
    pthread_mutex_destroy(&h->lock);
    free(h);
}

void rn_hang_set_current(rn_hang *h, void *records) {
    if (!h) return;
    atomic_store_explicit(&h->current, records, memory_order_release);
    const uint64_t num = atomic_fetch_add_explicit(&h->counter, 1, memory_order_relaxed) + 1;
    atomic_store_explicit(&h->current_number, num, memory_order_release);
}

void rn_hang_clear_current(rn_hang *h) {
    if (!h) return;
    atomic_store_explicit(&h->current, NULL, memory_order_release);
}

uint64_t rn_hang_current_number(const rn_hang *h) {
    if (!h) return 0;
    return atomic_load_explicit(&h->current_number, memory_order_acquire);
}

void rn_hang_clear_state(rn_hang *h) {
    if (!h) return;
    pthread_mutex_lock(&h->lock);
    h->nstate = 0;
    h->dropped = 0;
    pthread_mutex_unlock(&h->lock);
}

void rn_hang_state(rn_hang *h, const char *name, const char *value) {
    if (!h || !name || !value) return;
    pthread_mutex_lock(&h->lock);
    if (h->nstate < RN_HANG_STATE_LINES) {
        rn_hang_state_line(h->state[h->nstate], RN_HANG_STATE_TEXT, name, value);
        h->nstate++;
    } else {
        // The state of the card does not fit: count the lines that are left out, so that the dump can say that it is not the whole state.
        h->dropped++;
    }
    pthread_mutex_unlock(&h->lock);
}

void rn_hang_submit(rn_hang *h, const char *digest) {
    if (!h) return;
    const uint64_t num = atomic_load_explicit(&h->counter, memory_order_acquire);
    pthread_mutex_lock(&h->lock);
    rn_hang_digest_line(h->digests[h->next], RN_HANG_TEXT, digest);
    h->numbers[h->next] = num;
    h->next = (h->next + 1) % RN_HANG_HISTORY;
    if (h->count < RN_HANG_HISTORY) h->count++;
    pthread_mutex_unlock(&h->lock);
}

const char *rn_hang_dump(rn_hang *h, const char *dir, uint64_t serial, const char *wait_path, int wait_result, int recovered,
                         rn_hang_describe_fn describe, void *ctx) {
    if (!h || !dir) return NULL;

    struct timespec ts;
    memset(&ts, 0, sizeof(ts));
    const int time_known = rn_hang_clock(&ts) == 0;

    pthread_mutex_lock(&h->lock);
    const uint64_t seq = ++h->dumps;
    pthread_mutex_unlock(&h->lock);

    // The name carries the pid, the time and the number of the dump, so that two dumps of the same process never write over each other.
    char base[256];
    snprintf(base, sizeof(base), "rednavi-hang-%d-%lld-%lld-%llu.log", (int)getpid(), (long long)ts.tv_sec, (long long)ts.tv_nsec,
             (unsigned long long)seq);

    char path[512];
    FILE *f = rn_hang_open(dir, base, path, sizeof(path));
    if (!f) return NULL;

    int failed = rn_hang_dump_to(h, f, &ts, time_known, serial, wait_path, wait_result, recovered, describe, ctx) != 0;
    if (failed) {
        // The file is not whole: say so in it, as far as the disk allows.
        rn_hang_truncated(f);
    }
    if (fflush(f) != 0) failed = 1;
    const int fd = fileno(f);
    if (!failed && fd >= 0) (void)fsync(fd);
    if (fclose(f) != 0) failed = 1;
    if (failed) return NULL;

    // The name of the file is kept in a ring, so that the name of an earlier dump stays readable after a later one.
    pthread_mutex_lock(&h->lock);
    h->next_file = (h->next_file + 1) % RN_HANG_FILES;
    snprintf(h->files[h->next_file], sizeof(h->files[0]), "%s", path);
    pthread_mutex_unlock(&h->lock);
    return h->files[h->next_file];
}

static void rn_hang_append(char *out, size_t size, size_t *used, const char *fmt, ...) {
    if (!out || !size || *used >= size - 1) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(out + *used, size - *used, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= size - *used) {
        *used = size - 1;
        out[*used] = 0;
    } else {
        *used += (size_t)n;
    }
}

static int rn_hang_is_summary_state(const char *line) {
    static const char *const keys[] = {
        "navi33-mmhub-vm.gfx_fault_status = ",
        "navi33-mmhub-vm.gfx_fault_addr_lo = ",
        "navi33-mmhub-vm.gfx_fault_addr_hi = ",
        "navi33-mmhub-vm.fault_status = ",
        "navi33-mmhub-vm.fault_addr_lo = ",
        "navi33-mmhub-vm.fault_addr_hi = ",
        "navi33-gfx-queue.cp_stat = ",
        "navi33-gfx-queue.rptr_word = ",
        "navi33-gfx-queue.wptr = ",
        "navi33-queue-stall.stalls = ",
        "navi33-queue-stall.mes_resets = ",
    };
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (strncmp(line, keys[i], strlen(keys[i])) == 0) return 1;
    }
    return 0;
}

size_t rn_hang_summary(rn_hang *h, char *out, size_t size) {
    if (!out || !size) return 0;
    out[0] = 0;
    if (!h) return 0;

    size_t used = 0;
    pthread_mutex_lock(&h->lock);
    for (unsigned i = 0; i < h->nstate; i++) {
        if (!rn_hang_is_summary_state(h->state[i])) continue;
        rn_hang_append(out, size, &used, "%s%s", used ? "; " : "", h->state[i]);
    }
    unsigned shown = 0;
    for (unsigned i = 0; i < h->count && shown < 3; i++) {
        const unsigned k = (h->next + RN_HANG_HISTORY - 1 - i) % RN_HANG_HISTORY;
        if (!h->digests[k][0]) continue;
        rn_hang_append(out, size, &used, "%s#%llu[%s]", used ? "; " : "",
                       (unsigned long long)h->numbers[k], h->digests[k]);
        shown++;
    }
    pthread_mutex_unlock(&h->lock);
    return used;
}
