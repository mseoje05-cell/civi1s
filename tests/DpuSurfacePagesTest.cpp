// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeDpuSurfacePages.h"
#include <XnuMemoryFixture.h>
#include <cassert>
#include <cstdio>

using NativeDpuPages::PageBytes;
using NativeDpuPages::PhysicalLimit;

static constexpr uint64_t Base = 0x30000000;

// Alternate cache bits even within a single run to catch descriptor reuse.
static uint64_t describe(uint64_t physical) {
    return physical | 3 | ((physical / PageBytes & 1) << 2);
}

static void fixtureWalk(bool scattered) {
    IOBufferMemoryDescriptor memory;
    memory.physical_base = Base;
    memory.bytes = 16 * PageBytes;
    fixture.mode = scattered ? ScatterUnlessContiguous : Contiguous;
    fixture.segment_calls = 0;
    uint64_t leaves[16] = {}, first = 0;
    auto lookup = [&](uint64_t offset, uint64_t &length) {
        IOByteCount bytes = 0;
        const auto physical = memory.getPhysicalSegment(offset, &bytes, kIOMemoryMapperNone);
        length = bytes;
        return physical;
    };
    assert(NativeDpuPages::map(leaves, memory.bytes, gPhysBase, gPhysSize, first, lookup, describe));
    assert(first == Base && fixture.segment_calls == (scattered ? 16u : 1u));
    for (unsigned i = 0; i < 16; ++i) {
        assert(leaves[i] == describe(Base + i * PageBytes * (scattered ? 2 : 1)));
    }
}

static void scanout(uint64_t bytes, uint64_t runBytes) {
    // Compare every leaf against independent per-page translation. Leave a
    // guard after the final leaf when the last run extends past the surface.
    const uint64_t pages = bytes / PageBytes;
    std::vector<uint64_t> leaves(pages + 1);
    uint64_t first = 0, calls = 0;
    auto address = [=](uint64_t offset) { return Base + offset + (offset / runBytes) * PageBytes; };
    auto lookup = [&](uint64_t offset, uint64_t &length) {
        ++calls;
        length = runBytes - offset % runBytes;
        return address(offset);
    };
    assert(NativeDpuPages::map(leaves.data(), bytes, Base, 1u << 26, first, lookup, describe));
    assert(first == Base && calls == (bytes + runBytes - 1) / runBytes && leaves.back() == 0);
    for (uint64_t i = 0; i < pages; ++i) {
        assert(leaves[i] == describe(address(i * PageBytes)));
    }
    std::printf("pages=%llu runKiB=%llu lookups=%llu\n", (unsigned long long)pages,
        (unsigned long long)(runBytes / 1024), (unsigned long long)calls);
}

static bool pair(uint64_t start, uint64_t length, uint64_t ramBytes,
    uint64_t occupied = 0, uint64_t unsupported = 0) {
    uint64_t first = 0, leaves[2] = {0, occupied};
    auto lookup = [=](uint64_t offset, uint64_t &available) {
        available = length - offset;
        return start + offset;
    };
    auto attribute = [=](uint64_t physical) {
        return physical == unsupported ? 0 : describe(physical);
    };
    return NativeDpuPages::map(leaves, 2 * PageBytes, Base, ramBytes, first, lookup, attribute);
}

int main() {
    fixtureWalk(false);
    fixtureWalk(true);
    for (uint64_t bytes : {4352u * 2400, 4352u * 2400 + 128u * 608}) {
        for (uint64_t run : {PageBytes, 4 * PageBytes, 16 * PageBytes, 8192 * PageBytes}) {
            scanout(bytes, run);
        }
    }
    constexpr uint64_t two = 2 * PageBytes;
    uint64_t leaves[2] = {}, first = 0;
    auto unused = [](uint64_t, uint64_t &) { std::abort(); return Base; };
    assert(!NativeDpuPages::map(leaves, two - 1, Base, two, first, unused, describe));
    assert(pair(Base, two, two));
    assert(!pair(0, two, two));
    assert(!pair(Base - PageBytes, two, two));
    assert(!pair(Base + 1, two, two));
    assert(!pair(Base, two - 1, two));
    assert(!pair(Base, two, two - 1));
    assert(!pair(PhysicalLimit - PageBytes, two, PhysicalLimit));
    assert(!pair(Base, two, two, 1));
    assert(!pair(Base, two, two, 0, Base + PageBytes));
}
