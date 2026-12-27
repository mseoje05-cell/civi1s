// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ZijinThermal.h"
#include "NativeQcomTsens.h"
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>

static constexpr unsigned kIntervalMs = 200;
extern "C" void zijin_pause(uint32_t us, uint32_t restMs); // ZijinRest.c
static constexpr uint64_t kStaleMs = 1000;
static constexpr uint16_t kSensorMasks[3] = {0x001e, 0x1f80, 0x6000};
static constexpr int32_t kTripMilliC[3] = {110000, 108000, 108000};
static constexpr int32_t kReleaseMilliC = 100000;
static constexpr uint16_t kGpuSensorMask = 0x0006;
static constexpr int32_t kGpuTripMilliC = 95000;
static constexpr int32_t kGpuReleaseMilliC = 90000;
// Under the trips a slope: from 90 C on 5 % of the full clock less per sample (10 % from 95 C on), down to 40 %; under 85 C 2 % more again.
static int32_t kSlopeMilliC = 90000, kSteepMilliC = 95000, kCoolMilliC = 85000; // zijin-hot=MILLIDEGREES: another slope, for trying it
static constexpr int32_t kSlopeLeastPercent = 40;
static constexpr uint32_t kFullKhz[3] = {1804800, 2400000, 2515200};
static constexpr uint32_t kGpuMinimumHz = 315000000;
static constexpr uint32_t kGpuMaximumHz = 608000000;

// ThermalGroup represents a CPU or GPU sensor group and its hysteresis state.
// A complete sample permits release. Missing sensors retain an active limit;
// one second without complete coverage also requests the minimum frequency.
struct ThermalGroup {
    int32_t maximumMilliC;
    uint64_t lastCompleteMs;
    uint64_t invalidSamples;
    uint64_t transitions;
    bool haveComplete;
    bool complete;
    bool hot;
    bool stale;
    bool capped;
    int32_t percent; // of the full clock, under the trip
};

struct ThermalStatistics {
    QcomTsensSample controller[2];
    ThermalGroup group[3];
    ThermalGroup gpu; // Controller 1 sensors 1 and 2 cover the GPU.
    uint64_t samples;
    uint64_t sampledMs;
    uint64_t mappingFailures[2];
    uint64_t invalidSensorSamples[2];
};

static uint32_t started;
static uint32_t statsReady;
static uint32_t caps[3];
static IOLock *statsLock;
static ThermalStatistics statistics;

static uint64_t monotonicMs()
{
    uint64_t ticks;
    uint64_t rate;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(ticks) :: "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(rate));
    return rate >= 1000 ? ticks / (rate / 1000) : 0;
}

static void updateGroup(ThermalGroup &group, const QcomTsensSample &sample,
                        uint16_t wanted, int32_t tripMilliC,
                        int32_t releaseMilliC, uint64_t now)
{
    group.complete = (sample.validMask & wanted) == wanted;
    int32_t maximum = -2147483647;
    bool any = false;
    for (unsigned sensor = 0; sensor < 16; ++sensor) {
        if (!(wanted & sample.validMask & (1u << sensor))) {
            continue;
        }
        any = true;
        if (sample.milliC[sensor] > maximum) {
            maximum = sample.milliC[sensor];
        }
    }

    if (any && maximum >= tripMilliC) {
        group.hot = true;
    }
    if (group.complete) {
        group.maximumMilliC = maximum;
        group.lastCompleteMs = now;
        group.haveComplete = true;
        if (maximum <= releaseMilliC) {
            group.hot = false;
        }
    } else {
        ++group.invalidSamples;
    }

    group.stale = !group.haveComplete || now - group.lastCompleteMs >= kStaleMs;
    bool capped = group.hot || group.stale;
    if (group.capped && (!group.complete || maximum > releaseMilliC)) {
        capped = true;
    }
    if (capped != group.capped) {
        ++group.transitions;
    }
    group.capped = capped;
    if (any) {
        const int32_t step = maximum >= kSteepMilliC ? -10 : maximum >= kSlopeMilliC ? -5 : maximum < kCoolMilliC ? 2 : 0;
        const int32_t percent = group.percent + step;
        group.percent = percent > 100 ? 100 : percent < kSlopeLeastPercent ? kSlopeLeastPercent : percent;
    }
}

static uint32_t slopeCap(const ThermalGroup &group, unsigned domain)
{
    return group.percent >= 100 ? UINT32_MAX : kFullKhz[domain] / 100 * uint32_t(group.percent);
}

static void thermalWorker(void *, wait_result_t)
{
    NativeQcomTsens controllers[2] = {};
    ThermalStatistics next = {};
    const uint64_t srot[2] = {0x0c222000, 0x0c223000};
    const uint64_t tm[2] = {0x0c263000, 0x0c265000};
    const uint16_t masks[2] = {0x7fff, 0x0fff};
    bool mapped[2] = {};
    uint32_t previousCaps[3] = {};
    bool previousGpuCapped = true;
    for (unsigned group = 0; group < 3; ++group) {
        next.group[group].capped = true;
        next.group[group].percent = 100;
    }
    next.gpu.capped = true;
    next.gpu.percent = 100;

    // selected-stock.dts CPU step trips supply these thresholds. The minimum
    // ordinary EPSS row is this port's response to a trip. The stock shared
    // apc1 voltage cooling device couples sensors 7..12 to CPU4 and CPU7.
    printf("thermal: TSENS v2 poll=%u ms trips_mC=110000,108000,108000 release_mC=100000 stale_ms=1000 cap=lowest-ordinary-row\n",
           kIntervalMs);
    printf("thermal: GPU controller=1 sensors=1,2 trip_mC=%d release_mC=%d stale_ms=%llu cap_hz=%u\n",
           kGpuTripMilliC, kGpuReleaseMilliC, kStaleMs, kGpuMinimumHz);

    for (;;) {
        for (unsigned controller = 0; controller < 2; ++controller) {
            if (!mapped[controller] && next.samples % 25 == 0) {
                mapped[controller] = controllers[controller].initialize(
                    srot[controller], tm[controller], masks[controller]);
                if (!mapped[controller]) {
                    ++next.mappingFailures[controller];
                }
            }
            controllers[controller].sample(next.controller[controller]);
            uint16_t missing = masks[controller] &
                               ~next.controller[controller].validMask;
            for (unsigned sensor = 0; sensor < 16; ++sensor) {
                if (missing & (1u << sensor)) {
                    ++next.invalidSensorSamples[controller];
                }
            }
        }

        next.sampledMs = monotonicMs();
        ++next.samples;
        for (unsigned group = 0; group < 3; ++group) {
            updateGroup(next.group[group], next.controller[0], kSensorMasks[group],
                        kTripMilliC[group], kReleaseMilliC, next.sampledMs);
        }

        // A worker delay also requires a complete cool GPU sample to release.
        if (next.gpu.haveComplete &&
            next.sampledMs - next.gpu.lastCompleteMs >= kStaleMs) {
            next.gpu.capped = true;
        }
        updateGroup(next.gpu, next.controller[1], kGpuSensorMask,
                    kGpuTripMilliC, kGpuReleaseMilliC, next.sampledMs);

        uint32_t requested[3] = {
            next.group[0].capped ? 0u : slopeCap(next.group[0], 0),
            next.group[1].capped ? 0u : slopeCap(next.group[1], 1),
            (next.group[1].capped || next.group[2].capped) ? 0u
                : slopeCap(next.group[1].percent < next.group[2].percent ? next.group[1] : next.group[2], 2),
        };
        for (unsigned domain = 0; domain < 3; ++domain) {
            __atomic_store_n(&caps[domain], requested[domain], __ATOMIC_RELEASE);
        }

        IOLockLock(statsLock);
        statistics = next;
        IOLockUnlock(statsLock);

        const auto limited = [](uint32_t cap) { return cap == UINT32_MAX ? 0 : cap ? 1 : 2; };
        if (next.samples == 1 || limited(requested[0]) != limited(previousCaps[0]) ||
            limited(requested[1]) != limited(previousCaps[1]) || limited(requested[2]) != limited(previousCaps[2])) {
            printf("thermal: sample=%llu valid=%04x max_mC=%d,%d,%d complete=%u,%u,%u cap=%u,%u,%u\n",
                   next.samples, next.controller[0].validMask,
                   next.group[0].maximumMilliC, next.group[1].maximumMilliC,
                   next.group[2].maximumMilliC, next.group[0].complete,
                   next.group[1].complete, next.group[2].complete,
                   requested[0], requested[1], requested[2]);
        }
        for (unsigned domain = 0; domain < 3; ++domain) {
            previousCaps[domain] = requested[domain];
        }
        if (next.samples == 1 || next.gpu.capped != previousGpuCapped) {
            printf("thermal: GPU sample=%llu valid=%04x max_mC=%d complete=%u hot=%u stale=%u cap_hz=%u\n",
                   next.samples, next.controller[1].validMask & kGpuSensorMask,
                   next.gpu.maximumMilliC, next.gpu.complete, next.gpu.hot,
                   next.gpu.stale, next.gpu.capped ? kGpuMinimumHz : kGpuMaximumHz);
        }
        previousGpuCapped = next.gpu.capped;

        zijin_pause(kIntervalMs * 1000, 1000);
    }
}

extern "C" void zijin_thermal_start(void)
{
    if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    if (PE_parse_boot_argn("zijin-hot", &kSlopeMilliC, sizeof(kSlopeMilliC))) {
        kSteepMilliC = kSlopeMilliC + 5000;
        kCoolMilliC = kSlopeMilliC - 5000;
    }
    statsLock = IOLockAlloc();
    if (!statsLock) {
        printf("thermal: lock allocation failed; minimum CPU and GPU frequencies retained\n");
        __atomic_store_n(&started, 0u, __ATOMIC_RELEASE);
        return;
    }

    thread_t thread = THREAD_NULL;
    kern_return_t result = kernel_thread_start(thermalWorker, nullptr, &thread);
    if (result != KERN_SUCCESS) {
        IOLockFree(statsLock);
        statsLock = nullptr;
        __atomic_store_n(&started, 0u, __ATOMIC_RELEASE);
        printf("thermal: worker start failed=%d; minimum CPU and GPU frequencies retained\n", result);
        return;
    }
    thread_deallocate(thread);
    __atomic_store_n(&statsReady, 1u, __ATOMIC_RELEASE);
}

extern "C" uint32_t zijin_thermal_cap_khz(unsigned domain)
{
    if (domain >= 3) {
        return UINT32_MAX;
    }
    return __atomic_load_n(&caps[domain], __ATOMIC_ACQUIRE);
}

extern "C" uint32_t native_adreno_thermal_cap_hz(int32_t *temperatureMilliC,
                                               uint32_t *validMask,
                                               uint32_t *flags)
{
    ThermalGroup gpu = {};
    uint64_t sampledMs = 0;
    uint32_t valid = 0;
    int32_t temperature = 0;
    if (__atomic_load_n(&statsReady, __ATOMIC_ACQUIRE)) {
        IOLockLock(statsLock);
        gpu = statistics.gpu;
        sampledMs = statistics.sampledMs;
        valid = statistics.controller[1].validMask & kGpuSensorMask;
        temperature = gpu.maximumMilliC;
        if (valid) {
            temperature = -2147483647;
            for (unsigned sensor = 1; sensor <= 2; ++sensor) {
                if ((valid & (1u << sensor)) &&
                    statistics.controller[1].milliC[sensor] > temperature) {
                    temperature = statistics.controller[1].milliC[sensor];
                }
            }
        }
        IOLockUnlock(statsLock);
    }

    // Both ages use the worker's CNTVCT clock, sampled after copying its data.
    const uint64_t now = monotonicMs();
    const bool stale = !gpu.haveComplete || now - gpu.lastCompleteMs >= kStaleMs;
    const bool sampleStale = now - sampledMs >= kStaleMs;
    if (sampleStale) {
        valid = 0;
        temperature = gpu.maximumMilliC;
    }

    uint32_t resultFlags = 0;
    if (gpu.hot) {
        resultFlags |= ZijinGpuThermalHot;
    }
    if (stale) {
        resultFlags |= ZijinGpuThermalStale;
    }
    if (gpu.complete && !sampleStale) {
        resultFlags |= ZijinGpuThermalComplete;
    }

    if (temperatureMilliC) {
        *temperatureMilliC = temperature;
    }
    if (validMask) {
        *validMask = valid;
    }
    if (flags) {
        *flags = resultFlags;
    }

    const uint32_t slope = kGpuMaximumHz / 100 * uint32_t(gpu.percent);
    return gpu.capped || stale || slope < kGpuMinimumHz ? kGpuMinimumHz : gpu.percent >= 100 ? kGpuMaximumHz : slope;
}

extern "C" void zijin_thermal_dump_stats(void)
{
    if (!__atomic_load_n(&statsReady, __ATOMIC_ACQUIRE)) {
        printf("thermal: ready=0 cap=minimum\n");
        return;
    }

    ThermalStatistics snapshot;
    IOLockLock(statsLock);
    snapshot = statistics;
    IOLockUnlock(statsLock);
    uint64_t now = monotonicMs();
    printf("thermal: samples=%llu age_ms=%llu poll_ms=%u\n",
           snapshot.samples, now - snapshot.sampledMs, kIntervalMs);
    for (unsigned controller = 0; controller < 2; ++controller) {
        const QcomTsensSample &sample = snapshot.controller[controller];
        printf("thermal: controller=%u version=%08x control=%08x trdy=%08x requested=%04x enabled=%04x valid=%04x map_fail=%llu invalid_sensor_samples=%llu\n",
               controller, sample.version, sample.control, sample.ready,
               sample.requestedMask, sample.enabledMask, sample.validMask,
               snapshot.mappingFailures[controller],
               snapshot.invalidSensorSamples[controller]);
        for (unsigned sensor = 0; sensor < 16; ++sensor) {
            if (!(sample.requestedMask & (1u << sensor))) {
                continue;
            }
            printf("thermal: controller=%u sensor=%u status=%s valid=%u milliC=%d raw=%08x\n",
                   controller, sensor,
                   native_qcom_tsens_status_name(sample.status[sensor]),
                   (sample.validMask >> sensor) & 1, sample.milliC[sensor],
                   sample.raw[sensor]);
        }
    }
    for (unsigned domain = 0; domain < 3; ++domain) {
        const ThermalGroup &group = snapshot.group[domain];
        printf("thermal: domain=%u mask=%04x trip_mC=%d release_mC=%d max_mC=%d have_value=%u complete=%u hot=%u stale=%u age_ms=%llu invalid_samples=%llu transitions=%llu cap_khz=%u\n",
               domain, kSensorMasks[domain], kTripMilliC[domain], kReleaseMilliC,
               group.maximumMilliC, group.haveComplete, group.complete,
               group.hot, group.stale,
               group.haveComplete ? now - group.lastCompleteMs : UINT64_MAX,
               group.invalidSamples, group.transitions,
               zijin_thermal_cap_khz(domain));
    }
}
