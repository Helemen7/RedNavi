// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors

// Host tests for compat/include/rn/core.h. Run with `make test`. What must not compile is in core_misuse_test.py.
#include <rn/core.h>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(const char *what, bool ok) { if (!ok) { printf("FAIL %s\n", what); failures++; } }

// Runs f in a child: it has to abort, and to say `message` before it does.
template <typename F> static void panics(const char *what, const char *message, F f) {
    int fd[2];
    if (pipe(fd) != 0) { check(what, false); return; }
    fflush(stdout);
    const pid_t child = fork();
    if (child == 0) {
        dup2(fd[1], 2);
        signal(SIGABRT, SIG_DFL);
        f();
        _exit(0);
    }
    close(fd[1]);
    std::string said;
    char buf[256];
    for (ssize_t n; (n = read(fd[0], buf, sizeof(buf))) > 0;) said.append(buf, static_cast<size_t>(n));
    close(fd[0]);
    int status = 0;
    waitpid(child, &status, 0);
    check(what, child > 0 && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && said.find(message) != std::string::npos);
}

struct Object {                                    // the two calls of OSObject that Ref uses
    int refs {1};
    void retain() { refs++; }
    void release() { refs--; }
};

static rn::Result<uint32_t> half(uint32_t v) { if (v & 1) return rn::Err{kIOReturnBadArgument}; return v / 2; }
static rn::Result<void> even(uint32_t v) { const auto r = half(v); if (!r) return rn::Err{r.error()}; return {}; }

static void result() {
    check("a value comes back", half(8) && half(8).value() == 4);
    check("an error keeps its code", !half(3) && half(3).error() == kIOReturnBadArgument);
    check("an error passes through Result<void>", even(4) && even(3).error() == kIOReturnBadArgument);
    panics("the value of a failure panics where it is taken", "core_test.cpp:", [] { half(3).value(); });
    panics("a failure cannot say success", "holds success", [] { rn::Result<void> r = rn::Err{kIOReturnSuccess}; (void)r; });
}

static void span() {
    uint32_t words[4] = {10, 11, 12, 13};
    const rn::Span<uint32_t> s(words);
    const rn::Span<const uint32_t> c = s;
    uint32_t sum = 0;
    for (uint32_t w : c) sum += w;
    check("size, index and iteration", s.size() == 4 && s[3] == 13 && sum == 46);
    check("at() the end is an error", s.at(3).value() == 13 && s.at(4).error() == kIOReturnBadArgument);
    check("a slice sees its part", s.slice(1, 2).value().size() == 2 && s.slice(1, 2).value()[0] == 11);
    check("an empty slice at the end is fine", s.slice(4, 0) && s.slice(4, 0).value().empty());
    check("a slice past the end is an error", !s.slice(3, 2) && !s.slice(5, 0));
    check("offset + count cannot wrap", !s.slice(2, SIZE_MAX) && !s.slice(SIZE_MAX, 2));
    panics("our own bad index panics with index, size and place", "index 4 of a Span of 4 at tests/host/core_test.cpp:", [&] { s[4] = 0; });
    panics("a negative index panics", "of a Span of 4", [&] { const int i = -1; s[static_cast<size_t>(i)] = 0; });
    panics("a length without a pointer panics", "null pointer", [] { rn::Span<uint8_t> bad(nullptr, 1); (void)bad; });
}

static void owners() {
    Object a, b;
    {
        auto one = rn::Ref<Object>::adopt(&a);
        auto two = rn::Ref<Object>::share(&b);
        check("adopt takes the reference, share adds one", a.refs == 1 && b.refs == 2);
        auto moved = rn::move(one);
        check("a move leaves nothing behind", !one && moved.get() == &a && a.refs == 1);
        two = rn::move(moved);
        check("assignment releases what was held", b.refs == 1 && a.refs == 1);
    }
    check("the scope releases", a.refs == 0 && b.refs == 1);
    a.refs = 1;
    { auto kept = rn::Ref<Object>::adopt(&a); (void)kept.take(); }
    check("take() hands the reference out", a.refs == 1);
    panics("a null Ref panics", "null Ref", [] { rn::Ref<Object> none; none->retain(); });

    auto made = rn::Buffer<uint32_t>::make(8);
    check("a buffer is there and zeroed", made && made.value().span().size() == 8 && made.value().span()[7] == 0);
    auto buffer = rn::move(made).value();
    buffer.span()[0] = 5;
    auto next = rn::move(buffer);
    check("a moved buffer has one owner", !buffer && buffer.span().empty() && next.span()[0] == 5);
    check("size overflow and zero are errors", rn::Buffer<uint64_t>::make(SIZE_MAX / 4).error() == kIOReturnBadArgument && !rn::Buffer<uint8_t>::make(0));

    std::string order;
    { rn::Defer first([&] { order += "1"; }); rn::Defer second([&] { order += "2"; }); rn::Defer never([&] { order += "x"; }); never.dismiss(); }
    check("deferred actions run in reverse, dismissed ones do not", order == "21");
}

struct Count { uint32_t n {0}; };
static void *count(void *arg) {
    auto *shared = static_cast<rn::Locked<Count> *>(arg);
    for (int i = 0; i < 20000; i++) { auto g = shared->lock(); g->n++; }
    return nullptr;
}

static void locked() {
    rn::Locked<Count> shared;
    check("init works", static_cast<bool>(shared.init()));
    pthread_t threads[4];
    int started = 0;
    for (auto &t : threads) started += pthread_create(&t, nullptr, count, &shared) == 0;
    check("threads started", started == 4);
    if (started == 4) {
        for (auto &t : threads) pthread_join(t, nullptr);
        auto g = shared.lock();
        check("no increment is lost", (*g).n == 80000);
    }
    panics("a lock before init() panics", "before init()", [] { rn::Locked<Count> raw; auto g = raw.lock(); });
    panics("a second init() panics", "twice", [&] { (void)shared.init(); });
}

int main() {
    result();
    span();
    owners();
    locked();
    if (failures) { printf("%d core test(s) failed\n", failures); return 1; }
    printf("core tests passed\n");
    return 0;
}
