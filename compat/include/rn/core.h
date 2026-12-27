// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors

// The vocabulary types of docs/CODING_RULES.md: Result, Span, Ref, Buffer, Defer and Locked. Header-only, so every kext can use them without linking the compat layer.
// A wrong index of our own panics in every build; a number from user space, firmware or hardware goes through at() or slice(), which answer with an error.
// Ordinary memory only: registers, VRAM and write-combined mappings need accessors that say width and order.
#ifndef RN_CORE_H
#define RN_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <kern/debug.h>
#include <string.h>
#define RN_FATAL(fmt, ...) panic("RedNavi: " fmt, __VA_ARGS__)
#else
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define RN_FATAL(fmt, ...) do { fprintf(stderr, "RedNavi: " fmt "\n", __VA_ARGS__); abort(); } while (0)
#ifdef __APPLE__
#include <IOKit/IOReturn.h>
#else
typedef int IOReturn;
enum : IOReturn {
    kIOReturnSuccess = 0,
    kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bdu),
    kIOReturnNoDevice = static_cast<IOReturn>(0xe00002c0u),
    kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2u),
    kIOReturnTimeout = static_cast<IOReturn>(0xe00002d6u),
};
#endif
#endif

namespace rn {

namespace detail {
template <typename T> struct NoRef { using type = T; };
template <typename T> struct NoRef<T &> { using type = T; };
template <typename T> struct NoRef<T &&> { using type = T; };
template <typename T> struct NoConst { using type = T; };
template <typename T> struct NoConst<const T> { using type = T; };
template <typename T> struct IsVolatile { static constexpr bool value = false; };
template <typename T> struct IsVolatile<volatile T> { static constexpr bool value = true; };
template <typename T> struct IsVolatile<const volatile T> { static constexpr bool value = true; };

#ifdef KERNEL
using Mutex = IOLock;
inline Mutex *mutexAlloc() { return IOLockAlloc(); }
inline void mutexFree(Mutex *m) { IOLockFree(m); }
inline void mutexLock(Mutex *m) { IOLockLock(m); }
inline void mutexUnlock(Mutex *m) { IOLockUnlock(m); }
inline void *memAlloc(size_t bytes) { return IOMalloc(bytes); }
inline void memFree(void *p, size_t bytes) { IOFree(p, bytes); }
#else
using Mutex = pthread_mutex_t;
inline Mutex *mutexAlloc() {
    Mutex *m = static_cast<Mutex *>(malloc(sizeof(Mutex)));
    if (m && pthread_mutex_init(m, nullptr) != 0) { free(m); return nullptr; }
    return m;
}
inline void mutexFree(Mutex *m) { pthread_mutex_destroy(m); free(m); }
inline void mutexLock(Mutex *m) { pthread_mutex_lock(m); }
inline void mutexUnlock(Mutex *m) { pthread_mutex_unlock(m); }
inline void *memAlloc(size_t bytes) { return malloc(bytes); }
inline void memFree(void *p, size_t) { free(p); }
#endif
}

template <typename T> constexpr typename detail::NoRef<T>::type &&move(T &&v) { return static_cast<typename detail::NoRef<T>::type &&>(v); }

// A failure on its way into a Result: `return rn::Err{kIOReturnTimeout};`
struct Err { IOReturn code; };

// A value or the reason there is none. The value of a failed Result is a bug, not an error.
template <typename T> class [[nodiscard]] Result {
    T v {};
    IOReturn e {kIOReturnSuccess};
    void need(const char *file, int line) const { if (e != kIOReturnSuccess) RN_FATAL("value of a failed Result (0x%08x) at %s:%d", static_cast<unsigned>(e), file, line); }
public:
    Result(T value) : v(rn::move(value)) {}
    Result(Err err, const char *file = __builtin_FILE(), int line = __builtin_LINE()) : e(err.code) {
        if (e == kIOReturnSuccess) RN_FATAL("Err holds success at %s:%d", file, line);
    }
    explicit operator bool() const { return e == kIOReturnSuccess; }
    IOReturn error() const { return e; }
    T &value(const char *file = __builtin_FILE(), int line = __builtin_LINE()) & { need(file, line); return v; }
    const T &value(const char *file = __builtin_FILE(), int line = __builtin_LINE()) const & { need(file, line); return v; }
    T value(const char *file = __builtin_FILE(), int line = __builtin_LINE()) && { need(file, line); return rn::move(v); }
};

template <> class [[nodiscard]] Result<void> {
    IOReturn e {kIOReturnSuccess};
public:
    Result() = default;
    Result(Err err, const char *file = __builtin_FILE(), int line = __builtin_LINE()) : e(err.code) {
        if (e == kIOReturnSuccess) RN_FATAL("Err holds success at %s:%d", file, line);
    }
    explicit operator bool() const { return e == kIOReturnSuccess; }
    IOReturn error() const { return e; }
};

// An index that remembers where it was used, for the panic message of operator[].
struct Index {
    size_t i;
    const char *file;
    int line;
    constexpr Index(size_t index, const char *f = __builtin_FILE(), int l = __builtin_LINE()) : i(index), file(f), line(l) {}
};

// A pointer with its length. It owns nothing.
template <typename T> class Span {
    static_assert(!detail::IsVolatile<T>::value, "Span is for ordinary memory: device memory needs accessors that say width and order");
    using Value = typename detail::NoConst<T>::type;
    T *p {nullptr};
    size_t n {0};
public:
    constexpr Span() = default;
    Span(T *ptr, size_t count, const char *file = __builtin_FILE(), int line = __builtin_LINE()) : p(ptr), n(count) {
        if (!p && n) RN_FATAL("Span of %llu over a null pointer at %s:%d", static_cast<unsigned long long>(n), file, line);
    }
    template <size_t N> constexpr Span(T (&array)[N]) : p(array), n(N) {}
    constexpr operator Span<const T>() const { return Span<const T>::trusted(p, n); }
    static constexpr Span trusted(T *ptr, size_t count) { Span s; s.p = ptr; s.n = count; return s; }     // the pair comes from another Span

    constexpr size_t size() const { return n; }
    constexpr bool empty() const { return n == 0; }
    constexpr T *data() const { return p; }
    constexpr T *begin() const { return p; }
    constexpr T *end() const { return p + n; }

    T &operator[](Index at) const {
        if (at.i >= n) RN_FATAL("index %llu of a Span of %llu at %s:%d", static_cast<unsigned long long>(at.i), static_cast<unsigned long long>(n), at.file, at.line);
        return p[at.i];
    }
    Result<Value> at(size_t i) const { if (i >= n) return Err{kIOReturnBadArgument}; return Result<Value>(p[i]); }
    Result<Span> slice(size_t offset, size_t count) const {
        if (offset > n || count > n - offset) return Err{kIOReturnBadArgument};      // no sum, so nothing can wrap
        return trusted(p + offset, count);
    }
};

// One reference to an OSObject, released with the scope.
template <typename T> class [[nodiscard]] Ref {
    T *p {nullptr};
    explicit Ref(T *ptr) : p(ptr) {}
public:
    Ref() = default;
    static Ref adopt(T *ptr) { return Ref(ptr); }                                  // the caller's reference moves in (withX(), copyX(), new objects)
    static Ref share(T *ptr) { if (ptr) ptr->retain(); return Ref(ptr); }          // the owner keeps its own (getX(), OSDynamicCast)
    Ref(Ref &&o) : p(o.take()) {}
    Ref &operator=(Ref &&o) { if (this != &o) { reset(); p = o.take(); } return *this; }
    Ref(const Ref &) = delete;
    Ref &operator=(const Ref &) = delete;
    ~Ref() { reset(); }
    void reset() { T *old = p; p = nullptr; if (old) old->release(); }
    [[nodiscard]] T *take() { T *old = p; p = nullptr; return old; }
    T *get() const { return p; }
    explicit operator bool() const { return p != nullptr; }
    T *operator->() const { if (!p) RN_FATAL("%s", "null Ref used"); return p; }
};

// A zeroed array from the kernel allocator that knows its own size. Memory the GPU can reach is not a Buffer: its owner has to stop the GPU first.
template <typename T> class [[nodiscard]] Buffer {
    static_assert(__is_trivially_copyable(T), "Buffer runs no constructors or destructors");
    T *p {nullptr};
    size_t n {0};
public:
    Buffer() = default;
    static Result<Buffer> make(size_t count) {
        size_t bytes = 0;
        if (count == 0 || __builtin_mul_overflow(count, sizeof(T), &bytes)) return Err{kIOReturnBadArgument};
        Buffer b;
        b.p = static_cast<T *>(detail::memAlloc(bytes));
        if (!b.p) return Err{kIOReturnNoMemory};
        b.n = count;
        memset(static_cast<void *>(b.p), 0, bytes);
        return Result<Buffer>(rn::move(b));
    }
    Buffer(Buffer &&o) : p(o.p), n(o.n) { o.p = nullptr; o.n = 0; }
    Buffer &operator=(Buffer &&o) {
        if (this != &o) { reset(); p = o.p; n = o.n; o.p = nullptr; o.n = 0; }
        return *this;
    }
    Buffer(const Buffer &) = delete;
    Buffer &operator=(const Buffer &) = delete;
    ~Buffer() { reset(); }
    void reset() { if (p) detail::memFree(p, n * sizeof(T)); p = nullptr; n = 0; }
    explicit operator bool() const { return p != nullptr; }
    Span<T> span() { return Span<T>::trusted(p, n); }
    Span<const T> span() const { return Span<const T>::trusted(p, n); }
};

// Undoes an action when the scope ends, unless dismissed: `rn::Defer undo([&] { ... });`
template <typename F> class [[nodiscard]] Defer {
    F f;
    bool armed {true};
public:
    explicit Defer(F fn) : f(rn::move(fn)) {}
    Defer(const Defer &) = delete;
    Defer &operator=(const Defer &) = delete;
    ~Defer() { if (armed) f(); }
    void dismiss() { armed = false; }
};

// State that can only be reached with its lock held. The guard has to have a name, so the lock lives as long as the block that uses the state.
template <typename T> class Locked {
    detail::Mutex *m {nullptr};
    T v {};
public:
    class [[nodiscard]] Guard {
        Locked &o;
        friend class Locked;
        explicit Guard(Locked &owner) : o(owner) { detail::mutexLock(o.m); }
    public:
        Guard(const Guard &) = delete;
        Guard &operator=(const Guard &) = delete;
        ~Guard() { detail::mutexUnlock(o.m); }
        T &operator*() & { return o.v; }
        T *operator->() & { return &o.v; }
        T &operator*() && = delete;
        T *operator->() && = delete;
    };

    Locked() = default;
    Locked(const Locked &) = delete;
    Locked &operator=(const Locked &) = delete;
    ~Locked() { if (m) detail::mutexFree(m); }
    Result<void> init() {
        if (m) RN_FATAL("%s", "Locked initialised twice");
        m = detail::mutexAlloc();
        if (!m) return Err{kIOReturnNoMemory};
        return {};
    }
    Guard lock() {
        if (!m) RN_FATAL("%s", "Locked used before init()");
        return Guard(*this);
    }
};

}

#endif
