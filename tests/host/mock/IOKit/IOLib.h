// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Only the single-threaded boot path of gfx11.cpp runs on the host.
#pragma once
#ifndef RN_HOST_TEST
#error This shim must never be used by a kernel build
#endif
#include <stdlib.h>
struct IOLock {};
inline IOLock *IOLockAlloc() { abort(); }
inline void IOLockFree(IOLock *) { abort(); }
inline void IOLockLock(IOLock *) { abort(); }
inline void IOLockUnlock(IOLock *) { abort(); }
