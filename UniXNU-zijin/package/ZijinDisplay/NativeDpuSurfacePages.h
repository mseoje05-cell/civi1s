// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace NativeDpuPages {

constexpr uint64_t PageBytes = 4096;
constexpr uint64_t PhysicalLimit = UINT64_C(1) << 36;

// A prepared descriptor reports the contiguous byte count from each lookup.
// Use only whole pages from that run. Each 4 KiB leaf still needs its own
// bounds, occupancy and cache-attribute checks, even inside a single run.
// On failure the caller clears the unpublished table before releasing memory.
template <typename Lookup, typename Describe>
inline bool map(uint64_t *leaves, uint64_t bytes, uint64_t ramBase, uint64_t ramBytes,
    uint64_t &first, Lookup lookup, Describe describe) {
    if (!bytes || bytes % PageBytes) {
        return false;
    }
    uint64_t physical = 0;
    uint64_t available = 0;
    for (uint64_t offset = 0; offset < bytes; offset += PageBytes) {
        if (available < PageBytes) {
            physical = lookup(offset, available);
        }
        if (!physical || available < PageBytes || (physical & (PageBytes - 1)) ||
            physical >= PhysicalLimit || physical < ramBase ||
            physical - ramBase >= ramBytes || PageBytes > ramBytes - (physical - ramBase) ||
            leaves[offset / PageBytes]) {
            return false;
        }
        const uint64_t descriptor = describe(physical);
        if (!descriptor) {
            return false;
        }
        leaves[offset / PageBytes] = descriptor;
        if (!offset) {
            first = physical;
        }
        physical += PageBytes;
        available -= PageBytes;
    }
    return true;
}

} // namespace NativeDpuPages
