// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "accel_abi.h"

struct FakeRange {
    static inline unsigned live = 0;
    static inline unsigned allocCalls = 0;
    static inline unsigned failAtAlloc = 0;
    static inline unsigned failReserveAt = 0;
    bool reserved = false;

    static FakeRange *withRange(uint64_t max, uint64_t align, uint64_t, uint64_t) {
        assert(max == rn_accel::kGpuVaMax && align == 0x1000);
        ++allocCalls;
        if (failAtAlloc && allocCalls == failAtAlloc) return nullptr;
        ++live;
        return new FakeRange();
    }
    bool allocateRange(uint64_t start, uint64_t len) {
        assert(start == 0 && len == rn_accel::kLowVaReserveBytes);
        if (failReserveAt && allocCalls == failReserveAt) return false;
        reserved = true;
        return true;
    }
    void release() {
        assert(live > 0);
        --live;
        delete this;
    }
};

static void resetRanges() {
    FakeRange::live = 0;
    FakeRange::allocCalls = 0;
    FakeRange::failAtAlloc = 0;
    FakeRange::failReserveAt = 0;
}

int main() {
    using namespace rn_accel;

    const AccelAbiProfile *tahoe = findAbiProfile(25, 6);
    assert(tahoe && !strcmp(tahoe->name, "darwin-25.6-x86_64"));
    assert(!findAbiProfile(24, 6));
    assert(!findAbiProfile(25, 5));
    assert(!findAbiProfile(26, 0));
    assert(!strcmp(abiStatusName(AbiStatus::UnsupportedOs), "unsupported-os"));

    // configureDisplayClient validation
    uint8_t accel[3544] = {};
    uint8_t other[3544] = {};
    assert(configureDisplayClient(false, tahoe, accel, sizeof(accel), accel + tahoe->configOffset) == AbiStatus::Disabled);
    assert(configureDisplayClient(true, nullptr, accel, sizeof(accel), accel + tahoe->configOffset) == AbiStatus::UnsupportedOs);
    assert(configureDisplayClient(true, tahoe, accel, 0xc88, accel + tahoe->configOffset) == AbiStatus::BadObject);
    assert(configureDisplayClient(true, tahoe, accel, sizeof(accel), other + tahoe->configOffset) == AbiStatus::BadOffset);
    assert(configureDisplayClient(true, tahoe, accel, sizeof(accel), accel + tahoe->configOffset) == AbiStatus::Ok);
    assert(accel[tahoe->configOffset + tahoe->displayClientByteOffset] == 1);

    // iosurfaceCacheBytes validation
    alignas(8) uint8_t resource[0xd8] = {};
    resource[tahoe->resourceTypeOffset] = tahoe->iosurfaceCacheResourceType;
    const uint64_t expectedLen = 8355840;
    memcpy(resource + tahoe->resourceLengthOffset, &expectedLen, sizeof(expectedLen));
    auto *bytesOut = reinterpret_cast<unsigned long long *>(resource + tahoe->resourceCacheOutOffset);
    auto *auxOut = reinterpret_cast<unsigned long long *>(resource + tahoe->resourceAuxOutOffset);
    uint64_t out = 0;
    assert(iosurfaceCacheBytes(nullptr, resource, sizeof(resource), bytesOut, auxOut, &out) == AbiStatus::UnsupportedOs);
    assert(iosurfaceCacheBytes(tahoe, resource, sizeof(resource) - 1, bytesOut, auxOut, &out) == AbiStatus::BadObject);
    assert(iosurfaceCacheBytes(tahoe, resource, sizeof(resource), bytesOut, auxOut, nullptr) == AbiStatus::BadObject);
    assert(iosurfaceCacheBytes(tahoe, resource, sizeof(resource), auxOut, bytesOut, &out) == AbiStatus::BadOffset);
    resource[tahoe->resourceTypeOffset] = 0xc1;
    assert(iosurfaceCacheBytes(tahoe, resource, sizeof(resource), bytesOut, auxOut, &out) == AbiStatus::BadOffset);
    resource[tahoe->resourceTypeOffset] = 0xc0;
    const uint64_t zero = 0, huge = kMaxCacheBytes + 1;
    memcpy(resource + tahoe->resourceLengthOffset, &zero, sizeof(zero));
    assert(iosurfaceCacheBytes(tahoe, resource, sizeof(resource), bytesOut, auxOut, &out) == AbiStatus::BadLength);
    memcpy(resource + tahoe->resourceLengthOffset, &huge, sizeof(huge));
    assert(iosurfaceCacheBytes(tahoe, resource, sizeof(resource), bytesOut, auxOut, &out) == AbiStatus::BadLength);
    memcpy(resource + tahoe->resourceLengthOffset, &expectedLen, sizeof(expectedLen));
    assert(iosurfaceCacheBytes(tahoe, resource, sizeof(resource), bytesOut, auxOut, &out) == AbiStatus::Ok);
    assert(out == expectedLen && *bytesOut == expectedLen && *auxOut == 1);

    // makeLowVaReservedRanges success, invalid counts, and rollback with zero leaks
    FakeRange *ra[4] = {};
    resetRanges();
    assert(!makeLowVaReservedRanges(ra, 0) && FakeRange::live == 0);
    assert(!makeLowVaReservedRanges(ra, 2) && FakeRange::live == 0);
    assert(!makeLowVaReservedRanges(ra, 5) && FakeRange::live == 0);
    assert(makeLowVaReservedRanges(ra, 1) && ra[0] && ra[0]->reserved && !ra[1] && FakeRange::live == 1);
    ra[0]->release();
    assert(FakeRange::live == 0);

    resetRanges();
    assert(makeLowVaReservedRanges(ra, 4) && FakeRange::live == 4);
    for (FakeRange *&r : ra) { assert(r && r->reserved); r->release(); r = nullptr; }
    assert(FakeRange::live == 0);

    resetRanges();
    FakeRange::failAtAlloc = 3;
    assert(!makeLowVaReservedRanges(ra, 4) && FakeRange::live == 0);
    for (FakeRange *r : ra) assert(!r);

    resetRanges();
    FakeRange::failReserveAt = 2;
    assert(!makeLowVaReservedRanges(ra, 4) && FakeRange::live == 0);
    for (FakeRange *r : ra) assert(!r);

    // Separate presentation counters
    PresentationCounters counters;
    assert(counters.recordCache(AbiStatus::Ok, 8355840) == 1);
    assert(counters.recordCache(AbiStatus::BadLength, 0) == 1);
    assert(counters.recordCache(AbiStatus::UnsupportedOs, 0) == 1);
    assert(counters.recordTx(true) == 1);
    assert(counters.recordTx(false) == 1);
    assert(counters.cacheOk == 1 && counters.cacheZero == 1 && counters.cacheError == 1);
    assert(counters.txOk == 1 && counters.txSkipped == 1);

    puts("accel_abi_test: ok");
    return 0;
}
