// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Versioned IOAcceleratorFamily2 private layout profiles and pure helpers.
// Keeps OS-specific offsets isolated, bounds-checked, and host-testable so
// unsupported macOS builds fail cleanly instead of writing arbitrary offsets.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rn_accel {

constexpr uint64_t kLowVaReserveBytes = 0x100000ULL;
constexpr uint64_t kGpuVaMax = (1ULL << 40) - 1;
constexpr uint64_t kMaxCacheBytes = (1ULL << 40) - kLowVaReserveBytes;

enum class AbiStatus : uint32_t {
    Ok = 0,
    Disabled = 1,
    UnsupportedOs = 2,
    BadObject = 3,
    BadOffset = 4,
    BadLength = 5,
};

inline const char *abiStatusName(AbiStatus status) {
    switch (status) {
    case AbiStatus::Ok: return "ok";
    case AbiStatus::Disabled: return "disabled";
    case AbiStatus::UnsupportedOs: return "unsupported-os";
    case AbiStatus::BadObject: return "bad-object";
    case AbiStatus::BadOffset: return "bad-offset";
    case AbiStatus::BadLength: return "bad-length";
    }
    return "unknown";
}

struct AccelAbiProfile {
    int darwinMajor;
    int darwinMinor;
    size_t minAccelSize;
    size_t configOffset;
    size_t displayClientByteOffset;
    size_t minResourceSize;
    size_t resourceTypeOffset;
    size_t resourceLengthOffset;
    size_t resourceCacheOutOffset;
    size_t resourceAuxOutOffset;
    uint8_t iosurfaceCacheResourceType;
    const char *name;
};

// Verified on x86_64 macOS Tahoe 25G429 (Darwin 25.6). Revalidate before adding
// another OS build.
inline constexpr AccelAbiProfile kAbiProfiles[] = {
    {25, 6, 3544, 0xc88, 0x47, 0xd8, 0x14, 0xd0, 0xc8, 0xb8, 0xc0, "darwin-25.6-x86_64"},
};

inline const AccelAbiProfile *findAbiProfile(int darwinMajor, int darwinMinor) {
    for (const AccelAbiProfile &p : kAbiProfiles) {
        if (p.darwinMajor == darwinMajor && p.darwinMinor == darwinMinor) return &p;
    }
    return nullptr;
}

inline AbiStatus configureDisplayClient(bool enabled, const AccelAbiProfile *profile,
                                        uint8_t *accelerator, size_t accelSize,
                                        uint8_t *config) {
    if (!enabled) return AbiStatus::Disabled;
    if (!profile) return AbiStatus::UnsupportedOs;
    if (!accelerator || !config || accelSize < profile->minAccelSize ||
        accelSize <= profile->configOffset + profile->displayClientByteOffset) {
        return AbiStatus::BadObject;
    }
    if (config != accelerator + profile->configOffset) return AbiStatus::BadOffset;
    config[profile->displayClientByteOffset] = 1;
    return AbiStatus::Ok;
}

inline AbiStatus iosurfaceCacheBytes(const AccelAbiProfile *profile,
                                     const uint8_t *resource, size_t objectBytes,
                                     unsigned long long *bytes,
                                     unsigned long long *aux,
                                     uint64_t *outSize) {
    if (!outSize) return AbiStatus::BadObject;
    *outSize = 0;
    if (!profile) return AbiStatus::UnsupportedOs;
    if (!resource || !bytes || !aux || objectBytes < profile->minResourceSize ||
        objectBytes < profile->resourceLengthOffset + sizeof(uint64_t) ||
        objectBytes <= profile->resourceTypeOffset) {
        return AbiStatus::BadObject;
    }
    if (resource[profile->resourceTypeOffset] != profile->iosurfaceCacheResourceType ||
        reinterpret_cast<const uint8_t *>(bytes) != resource + profile->resourceCacheOutOffset ||
        reinterpret_cast<const uint8_t *>(aux) != resource + profile->resourceAuxOutOffset) {
        return AbiStatus::BadOffset;
    }
    uint64_t size = 0;
    memcpy(&size, resource + profile->resourceLengthOffset, sizeof(size));
    if (!size || size > kMaxCacheBytes) return AbiStatus::BadLength;
    *bytes = size;
    *aux = 1;
    *outSize = size;
    return AbiStatus::Ok;
}

// Reserve [0, 1 MiB) so IOAccelTask never hands out virtual address zero as a
// valid mapping. Releases every range on partial allocation failure so callers
// never leak or pass a partially populated table to IOAccelTask::init.
template <class Range>
inline bool makeLowVaReservedRanges(Range *(&ranges)[4], unsigned count) {
    for (Range *&r : ranges) r = nullptr;
    if (count != 1 && count != 4) return false;
    for (unsigned i = 0; i < count; ++i) {
        ranges[i] = Range::withRange(kGpuVaMax, 0x1000, 0, 0);
        if (!ranges[i] || !ranges[i]->allocateRange(0, kLowVaReserveBytes)) {
            for (Range *&r : ranges) {
                if (r) {
                    r->release();
                    r = nullptr;
                }
            }
            return false;
        }
    }
    return true;
}

// Distinct counters so a failed copy or zero-byte cache query cannot hide behind
// frame notifications or successful compositor selection.
struct PresentationCounters {
    uint32_t txOk = 0;
    uint32_t txSkipped = 0;
    uint32_t cacheOk = 0;
    uint32_t cacheZero = 0;
    uint32_t cacheError = 0;

    uint32_t recordCache(AbiStatus status, uint64_t bytes) {
        if (status == AbiStatus::Ok && bytes > 0) return __atomic_add_fetch(&cacheOk, 1u, __ATOMIC_RELAXED);
        if (bytes == 0 && status == AbiStatus::BadLength) return __atomic_add_fetch(&cacheZero, 1u, __ATOMIC_RELAXED);
        return __atomic_add_fetch(&cacheError, 1u, __ATOMIC_RELAXED);
    }

    uint32_t recordTx(bool progressed) {
        return progressed ? __atomic_add_fetch(&txOk, 1u, __ATOMIC_RELAXED)
                          : __atomic_add_fetch(&txSkipped, 1u, __ATOMIC_RELAXED);
    }
};

} // namespace rn_accel
