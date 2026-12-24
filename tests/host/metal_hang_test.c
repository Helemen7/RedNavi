// The recorder of the hang: the digests of the submissions, the state of the card and the file that is written when the GPU stops.
#include "../../RedNaviMTL/rn_hang.c"
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// The check of the test: a failure is counted and printed, and the test fails at the end.
static int failures;

#define CHECK(cond) do { if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

// The description of the command buffer that hung, written by the caller.
static int described;
static void describe(void *ctx, void *records, FILE *out) {
    (void)ctx;
    described++;
    fprintf(out, "records %s\n", records ? "here" : "none");
}

// The description of the command buffer that hung, written by a callback that uses the recorder. The callback belongs to the caller, so it must
// not be able to deadlock the recorder.
static rn_hang *described_in;
static uint64_t described_number;
static void describe_with_the_recorder(void *ctx, void *records, FILE *out) {
    (void)ctx;
    (void)records;
    described_number = rn_hang_current_number(described_in);
    rn_hang_state(described_in, "callback", "was here");
    fprintf(out, "records here\n");
}

// Reads a file into the buffer of the caller.
static void slurp(const char *path, char *out, size_t size) {
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    const size_t n = fread(out, 1, size - 1, f);
    out[n] = 0;
    fclose(f);
}

// The file of the dump cannot be written: the stream of the dump is one that cannot be written to.
#ifdef RN_HANG_TEST_SEAMS
static FILE *open_that_cannot_be_written(const char *path, const char *mode) {
    (void)path;
    (void)mode;
    return fopen("/dev/null", "r");
}

// The clock of the dump fails.
static int clock_fails;
static struct timespec clock_fixed;
static int clock_of_the_test(struct timespec *ts) {
    if (clock_fails) return -1;
    *ts = clock_fixed;
    return 0;
}
#endif

int main(void) {
    char dir[] = "/tmp/rn_hang_test_XXXXXX";
    assert(mkdtemp(dir));

    char text[65536];
    char other[65536];

    rn_hang *h = rn_hang_create();
    assert(h);

    // The state of the card is kept, line by line.
    rn_hang_state(h, "navi33-mmhub-vm.gfx_fault_status", "0x0");
    rn_hang_state(h, "navi33-mmhub-vm.gfx_fault_addr_lo", "0x1d");
    CHECK(rn_hang_current_number(h) == 0);

    // The submissions are kept, and the oldest is dropped when the ring is full.
    for (unsigned i = 0; i < RN_HANG_HISTORY + 5; i++) {
        rn_hang_set_current(h, (void *)(uintptr_t)(i + 1));
        char digest[64];
        snprintf(digest, sizeof(digest), "digest %u", i);
        rn_hang_submit(h, digest);
        rn_hang_clear_current(h);
    }

    // The dump writes the header, the state, the description of the command buffer in flight and the digests.
    rn_hang_set_current(h, (void *)(uintptr_t)0x1234);
    described = 0;
    const char *file = rn_hang_dump(h, dir, 4242, "render", -4, -4, describe, NULL);
    CHECK(file != NULL);
    if (!file) return 1;
    CHECK(described == 1);
    CHECK(strstr(file, "rednavi-hang-") != NULL);

    slurp(file, text, sizeof(text));
    // The dump is not written by the Vulkan layer alone: the label does not say so.
    CHECK(strstr(text, "serial 4242") != NULL);
    CHECK(strstr(text, "vulkan serial") == NULL);
    CHECK(strstr(text, "wait render") != NULL);
    CHECK(strstr(text, "wait result -4") != NULL);
    CHECK(strstr(text, "navi33-mmhub-vm.gfx_fault_status = 0x0") != NULL);
    CHECK(strstr(text, "records here") != NULL);
    // The oldest digest that is kept is the one of the fifth submission; the newest is the last.
    CHECK(strstr(text, "digest 5") != NULL);
    CHECK(strstr(text, "digest 68") != NULL);
    CHECK(strstr(text, "digest 4\n") == NULL);

    // A directory that does not exist gives no file.
    rn_hang *h2 = rn_hang_create();
    assert(h2);
    CHECK(rn_hang_dump(h2, "/nonexistent-directory-for-the-test", 1, "render", -4, -4, describe, NULL) == NULL);

    // Two dumps of the same process do not write over each other, and the name of the first one stays readable after the second one.
    rn_hang *h3 = rn_hang_create();
    assert(h3);
    const char *first = rn_hang_dump(h3, dir, 21, "render", -4, -4, describe, NULL);
    const char *second = rn_hang_dump(h3, dir, 22, "render", -4, -4, describe, NULL);
    CHECK(first != NULL);
    CHECK(second != NULL);
    if (!first || !second) return 1;
    CHECK(strcmp(first, second) != 0);
    // The name of the first dump is still the name of the first dump.
    CHECK(strstr(first, "rednavi-hang-") != NULL);
    slurp(first, text, sizeof(text));
    slurp(second, other, sizeof(other));
    // Neither of the two files erased the other.
    CHECK(strstr(text, "serial 21") != NULL);
    CHECK(strstr(text, "serial 22") == NULL);
    CHECK(strstr(other, "serial 22") != NULL);
    CHECK(strstr(other, "serial 21") == NULL);

    // The description of the command buffer is written by the caller, and the callback may use the recorder. The dump runs in a child process,
    // so that a recorder that holds its lock while the callback runs does not hang the test.
    described_in = rn_hang_create();
    assert(described_in);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        int ok = 1;
        const char *name = rn_hang_dump(described_in, dir, 23, "render", -4, -4, describe_with_the_recorder, NULL);
        ok = ok && name != NULL;
        // The callback read the number of the command buffer that is in flight, under the lock of the recorder.
        ok = ok && described_number == 0;
        if (ok) {
            // The state that the callback added is in the state of the card, and the next dump writes it.
            const char *again = rn_hang_dump(described_in, dir, 24, "render", -4, -4, describe, NULL);
            ok = again != NULL;
            if (ok) {
                slurp(again, text, sizeof(text));
                ok = strstr(text, "callback = was here") != NULL;
            }
        }
        _exit(ok ? 0 : 1);
    }
    int status = 0;
    for (unsigned waited = 0;; waited++) {
        const pid_t done = waitpid(child, &status, WNOHANG);
        if (done == child || done < 0) break;
        if (waited > 500) {
            // The callback of the caller cannot get the lock of the recorder: the recorder holds it while the callback runs.
            printf("FAIL the callback of the caller deadlocked the recorder\n");
            kill(child, SIGKILL);
            waitpid(child, &status, 0);
            break;
        }
        usleep(10000);
    }
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // The state of the card does not fit: the lines that are left out are counted, and the dump says so.
    rn_hang *h4 = rn_hang_create();
    assert(h4);
    for (unsigned i = 0; i < RN_HANG_STATE_LINES + 3; i++) {
        char name[64];
        snprintf(name, sizeof(name), "state %u", i);
        rn_hang_state(h4, name, "0x0");
    }
    const char *statefile = rn_hang_dump(h4, dir, 25, "render", -4, -4, describe, NULL);
    CHECK(statefile != NULL);
    if (statefile) {
        slurp(statefile, text, sizeof(text));
        CHECK(strstr(text, "3 lines of the state of the card were dropped") != NULL);
    }

    // A line of the state that does not fit is cut, and the cut is marked.
    rn_hang *h5 = rn_hang_create();
    assert(h5);
    char longvalue[RN_HANG_STATE_TEXT + 32];
    memset(longvalue, 'v', sizeof(longvalue) - 1);
    longvalue[sizeof(longvalue) - 1] = 0;
    rn_hang_state(h5, "navi33-mmhub-vm.gfx_fault_addr_hi", longvalue);
    const char *cutfile = rn_hang_dump(h5, dir, 26, "render", -4, -4, describe, NULL);
    CHECK(cutfile != NULL);
    if (cutfile) {
        slurp(cutfile, text, sizeof(text));
        CHECK(strstr(text, "navi33-mmhub-vm.gfx_fault_addr_hi = vvv") != NULL);
        CHECK(strstr(text, "line cut") != NULL);
    }

    // A digest that does not fit is cut, and the cut is marked.
    rn_hang *h6 = rn_hang_create();
    assert(h6);
    char longdigest[RN_HANG_TEXT + 32];
    memset(longdigest, 'd', sizeof(longdigest) - 1);
    longdigest[sizeof(longdigest) - 1] = 0;
    rn_hang_submit(h6, longdigest);
    const char *digestfile = rn_hang_dump(h6, dir, 27, "render", -4, -4, describe, NULL);
    CHECK(digestfile != NULL);
    if (digestfile) {
        slurp(digestfile, text, sizeof(text));
        CHECK(strstr(text, "line cut") != NULL);
    }

#ifdef RN_HANG_TEST_SEAMS
    // The clock of the dump can fail: the file is still written, and the time in it is not a number that means nothing.
    rn_hang *h7 = rn_hang_create();
    assert(h7);
    clock_fixed.tv_sec = 1800000000;
    clock_fixed.tv_nsec = 123456789;
    rn_hang_clock = clock_of_the_test;
    const char *clockfile = rn_hang_dump(h7, dir, 28, "render", -4, -4, describe, NULL);
    clock_fails = 1;
    const char *broken = rn_hang_dump(h7, dir, 29, "render", -4, -4, describe, NULL);
    clock_fails = 0;
    CHECK(clockfile != NULL);
    CHECK(broken != NULL);
    if (clockfile && broken) {
        CHECK(strcmp(clockfile, broken) != 0);
        slurp(clockfile, text, sizeof(text));
        slurp(broken, other, sizeof(other));
        CHECK(strstr(text, "time 1800000000") != NULL);
        CHECK(strstr(other, "time unknown") != NULL);
        CHECK(strstr(other, "time 0\n") == NULL);
    }
    rn_hang_clock = rn_hang_now;

    // A file that cannot be written is reported: the dump gives no name.
    rn_hang *h8 = rn_hang_create();
    assert(h8);
    rn_hang_fopen = open_that_cannot_be_written;
    CHECK(rn_hang_dump(h8, dir, 30, "render", -4, -4, describe, NULL) == NULL);
    rn_hang_fopen = fopen;

    // The note that says that the file of the dump is not whole is in the file.
    char notefile[512];
    snprintf(notefile, sizeof(notefile), "%s/note", dir);
    FILE *note = fopen(notefile, "w");
    assert(note);
    rn_hang_truncated(note);
    fclose(note);
    slurp(notefile, text, sizeof(text));
    CHECK(strstr(text, "the dump is truncated") != NULL);
#endif

    // Summary helper formats high-signal card fault/queue state and recent submission digests into a bounded line for os_log_fault.
    {
        CHECK(RN_HANG_STATE_LINES >= 128);
        rn_hang *hs = rn_hang_create();
        assert(hs);
        rn_hang_state(hs, "navi33-mmhub-vm.gfx_fault_status", "0x101");
        rn_hang_state(hs, "navi33-mmhub-vm.gfx_fault_addr_lo", "0xdeadbeef");
        rn_hang_state(hs, "navi33-gfx-queue.cp_stat", "0x80000001");
        rn_hang_state(hs, "navi33-vm.pool_free", "0xe5c");
        rn_hang_set_current(hs, (void *)1);
        rn_hang_submit(hs, "vs_a/fs_a");
        rn_hang_set_current(hs, (void *)2);
        rn_hang_submit(hs, "vs_b/fs_b");
        char summary[512];
        const size_t slen = rn_hang_summary(hs, summary, sizeof(summary));
        CHECK(slen > 0 && slen < sizeof(summary));
        CHECK(strstr(summary, "navi33-mmhub-vm.gfx_fault_status = 0x101") != NULL);
        CHECK(strstr(summary, "navi33-gfx-queue.cp_stat = 0x80000001") != NULL);
        CHECK(strstr(summary, "navi33-vm.pool_free") == NULL);
        CHECK(strstr(summary, "#2[vs_b/fs_b]") != NULL);
        CHECK(strstr(summary, "#1[vs_a/fs_a]") != NULL);
        char tiny[32];
        const size_t tlen = rn_hang_summary(hs, tiny, sizeof(tiny));
        CHECK(tlen == sizeof(tiny) - 1 && tiny[sizeof(tiny) - 1] == '\0');
        rn_hang_destroy(hs);
    }

    rn_hang_destroy(h);
    rn_hang_destroy(h2);
    rn_hang_destroy(h3);
    rn_hang_destroy(h4);
    rn_hang_destroy(h5);
    rn_hang_destroy(h6);
    rn_hang_destroy(described_in);
#ifdef RN_HANG_TEST_SEAMS
    rn_hang_destroy(h7);
    rn_hang_destroy(h8);
#endif

    if (failures) {
        printf("metal_hang_test: %d failures\n", failures);
        return 1;
    }
    printf("metal_hang_test: PASS\n");
    return 0;
}
