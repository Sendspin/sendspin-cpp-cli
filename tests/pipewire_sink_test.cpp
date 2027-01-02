// Copyright 2026 sendspin-cpp-cli Contributors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/// PipeWire ring sizing and playback timing.

#ifdef SENDSPIN_CLI_HAVE_PIPEWIRE

#include "pipewire_sink.h"

#include "sink_clock.h"

#include <gtest/gtest.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/latency-utils.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace sendspin_cli {
namespace {

class PipeWirePresentation : public testing::Test {
protected:
    pw_time time{};
    PipeWireDriver driver{};
    PipeWireTiming timing;

    void SetUp() override {
        time.rate = {1, 48000};
        time.delay = 1536;
        time.now = 9000000000;
        driver.id = 81;
        const spa_dict_item bus{PW_KEY_DEVICE_BUS, "usb"};
        const spa_dict props = SPA_DICT_INIT(&bus, 1);
        driver.properties(&props);
        uint8_t storage[1024];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        spa_audio_info_raw format{};
        format.rate = 48000;
        driver.param(SPA_PARAM_Format,
                     spa_format_audio_raw_build(&builder, SPA_PARAM_Format, &format));
        spa_latency_info latency{};
        latency.direction = SPA_DIRECTION_INPUT;
        latency.min_quantum = latency.max_quantum = 1;
        latency.min_rate = latency.max_rate = 512;
        driver.param(SPA_PARAM_Latency, spa_latency_build(&builder, SPA_PARAM_Latency, &latency));
        spa_process_latency_info process{};
        driver.param(SPA_PARAM_ProcessLatency,
                     spa_process_latency_build(&builder, SPA_PARAM_ProcessLatency, &process));
        auto& clock = driver.clock;
        clock.id = driver.id;
        std::strcpy(clock.name, "api.alsa.p-3");
        clock.rate = time.rate;
        clock.duration = 1024;
        clock.delay = time.delay;
        clock.nsec = time.now;
    }
};

TEST_F(PipeWirePresentation, ColdQueueGrowthCancelsGraphRampWithoutHidingRealDrift) {
    for (int ppm : {0, -100, 100}) {
        for (int i = 0; i < 1407; ++i) {
            const auto elapsed = std::llround(i * 1024e9 / 48000);
            const auto phase = std::min(720, i * 10);
            const auto actual = elapsed + elapsed * ppm / 1000000;
            time.now = 9000000000 + actual - std::llround(phase * 1e9 / 48000);
            time.ticks = i * 1024;
            driver.clock.nsec = time.now;
            driver.clock.position = time.ticks;
            driver.clock.delay = time.delay - 512 + phase;
            const auto entered = (time.now - 8000000000) / 1000 + 200;
            const auto finish =
                timing.finish_us(time, 48000, 1024, entered, time.now + 200000, driver);
            ASSERT_NEAR(finish, 1000000 + actual / 1000 + 2048e6 / 48000, i < 74 ? 420 : 2);
        }
    }
}

TEST_F(PipeWirePresentation, StableShortQueueHasNoStepAtStartupOrRestart) {
    driver.clock.delay = 1280;
    for (int i = 0; i < 6; ++i) {
        if (i == 3) {
            driver.clock.id = ++driver.id;
        }
        time.ticks += 1024;
        time.now += 21333333;
        driver.clock.nsec = time.now;
        EXPECT_EQ(timing.finish_us(time, 48000, 1024, 1000000, time.now, driver), 1048000);
    }
}

TEST_F(PipeWirePresentation, FireWireAndUnknownBusesKeepFixedHardwareLatency) {
    const spa_dict_item bus{PW_KEY_DEVICE_BUS, "firewire"};
    const spa_dict props = SPA_DICT_INIT(&bus, 1);
    driver.latency.min_rate = driver.latency.max_rate = 512 + 4096;
    time.delay += 4096;
    driver.properties(&props);
    EXPECT_EQ(timing.finish_us(time, 48000, 128, 1000000, time.now, driver), 1120000);
    driver.properties(nullptr);
    EXPECT_EQ(timing.finish_us(time, 48000, 128, 1000000, time.now, driver), 1120000);
}

TEST_F(PipeWirePresentation, PrimingPreservesOpeningWithShortFirstCycleOrLateDiscovery) {
    for (const bool late_peer : {false, true}) {
        for (const int64_t settled : {1280, 1536}) {
            PipeWireStartup startup;
            PipeWireTiming feedback;
            sendspin::SinkClock sink;
            int64_t opening_us = 0;
            uint32_t reported = 0;
            for (int i = 0; i < 20; ++i) {
                auto peer = driver;
                if (late_peer && i == 0) {
                    peer.id = PW_ID_ANY;
                    peer.usb = false;
                }
                const auto elapsed = std::llround(i * 1024e6 / 48000);
                time.ticks = i * 1024;
                time.now = 9000000000 + elapsed * 1000;
                peer.clock.nsec = time.now;
                peer.clock.delay = i == 0 ? 1280 : settled;
                sink.add_written(1024, 48000);
                const auto frames = startup.report_frames(1024, true, 48000, peer);
                const auto finish = feedback.finish_us(time, 48000, 1024, 1000000 + elapsed,
                                                       time.now, peer, frames == 0);
                if (frames == 0) {
                    ASSERT_EQ(i, 0);
                    continue;
                }
                reported += frames;
                EXPECT_EQ(sink.report(finish, 0), i == 1);
                const auto remaining = std::llround((20 - i - 1) * 1024e6 / 48000);
                if (i == 1) {
                    opening_us = sink.playtime_us() + remaining;
                }
                EXPECT_NEAR(sink.playtime_us() + remaining, opening_us, 2);
            }
            EXPECT_EQ(reported, 20U * 1024);
            EXPECT_NEAR(opening_us, 1000000 + (20 * 1024 + settled) * 1e6 / 48000, 2);
        }
    }
}

TEST_F(PipeWirePresentation, PrimingRejectsTwoBatchSpikesBeforeFirstStableReport) {
    PipeWireStartup startup;
    for (int delay : {1536, 1792, 1760, 1536}) {
        time.ticks += 1024;
        time.now += 21333333;
        driver.clock.nsec = time.now;
        driver.clock.delay = delay;
        const auto frames = startup.report_frames(1024, true, 48000, driver);
        const auto finish =
            timing.finish_us(time, 48000, 1024, 1000000, time.now, driver, frames == 0);
        if (frames != 0) {
            EXPECT_EQ(finish, 1053333);
        }
    }
}

TEST_F(PipeWirePresentation, PrimingNeverStrandsShortWritesOrCarriesFramesAcrossClear) {
    PipeWireStartup startup;
    EXPECT_EQ(startup.report_frames(128, false, 48000, driver), 128U);
    startup.clear();
    EXPECT_EQ(startup.report_frames(1024, true, 48000, driver), 0U);
    startup.clear();
    EXPECT_EQ(startup.report_frames(1024, true, 48000, driver), 0U);
    EXPECT_EQ(startup.report_frames(176, false, 48000, driver), 1200U);
    startup.clear();
    EXPECT_EQ(startup.report_frames(1024, true, 44100, driver), 1024U);
    startup.clear();
    driver.usb = false;
    EXPECT_EQ(startup.report_frames(1024, true, 48000, driver), 1024U);
}

TEST_F(PipeWirePresentation, WarmUsesGraphAgeAndOnlyRealFramesWithExtraPathLatency) {
    time.delay += 48;
    time.queued = 240;
    time.buffered = 24;
    EXPECT_EQ(timing.finish_us(time, 48000, 120, 1000000, time.now + 250000, driver), 1040750);
    time.ticks += 1024;
    time.now += 21333333;
    driver.clock.nsec = time.now;
    driver.clock.delay -= 480;
    EXPECT_EQ(timing.finish_us(time, 48000, 120, 1000000, time.now + 250000, driver), 1030750);
}

TEST_F(PipeWirePresentation, ConfiguredLatencyCountsOnceWithEitherDriverClockConvention) {
    for (const auto process :
         {spa_process_latency_info{0.75F, 0, 0}, spa_process_latency_info{0, 768, 0},
          spa_process_latency_info{0, 0, 16000000}}) {
        auto peer = driver;
        uint8_t storage[256];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        peer.param(SPA_PARAM_ProcessLatency,
                   spa_process_latency_build(&builder, SPA_PARAM_ProcessLatency, &process));
        spa_process_latency_info_add(&process, &peer.latency);
        time.delay = 1536 + 768;
        time.queued = 240;
        time.buffered = 24;
        for (int live : {1536, 1536 + 768}) {
            peer.clock.delay = live;
            EXPECT_EQ(timing.finish_us(time, 48000, 120, 1000000, time.now + 250000, peer),
                      1056000);
        }
    }
}

TEST_F(PipeWirePresentation, CalibrationChangeDiscardsLiveDelayHistory) {
    const auto report = [&](decltype(spa_process_latency_info::ns) ns, int64_t live) {
        uint8_t storage[256];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        const spa_process_latency_info process{0, 0, ns};
        driver.param(SPA_PARAM_ProcessLatency,
                     spa_process_latency_build(&builder, SPA_PARAM_ProcessLatency, &process));
        time.ticks += 1024;
        time.now += 21333333;
        time.delay = 1536 + ns * 48000 / 1000000000;
        driver.clock.nsec = time.now;
        driver.clock.delay = live;
        return timing.finish_us(time, 48000, 384, 1000000, time.now, driver);
    };
    EXPECT_EQ(report(0, 1056), 1030000);
    // ProcessLatency and port latency notifications can arrive separately.
    EXPECT_EQ(report(16000000, 2304), 1056000);
    EXPECT_EQ(report(0, 1536), 1040000);
}

TEST_F(PipeWirePresentation, RejectsBatchSpikesButTracksSustainedQueueChanges) {
    const auto report = [&](int64_t delay) {
        time.ticks += 1024;
        time.now += 21333333;
        driver.clock.nsec = time.now;
        driver.clock.delay = delay;
        return timing.finish_us(time, 48000, 384, 1000000, time.now, driver);
    };
    EXPECT_EQ(report(1536), 1040000);
    EXPECT_EQ(report(1776), 1040000);
    EXPECT_EQ(report(1776), 1040000);
    EXPECT_EQ(report(1536), 1040000);
    EXPECT_EQ(report(1056), 1030000);
    EXPECT_EQ(report(1536), 1030000);
    EXPECT_EQ(report(1536), 1030000);
    EXPECT_EQ(report(1536), 1040000);
    EXPECT_EQ(report(1056), 1030000);
    time.ticks += 1024;
    EXPECT_EQ(report(1536), 1040000);
    EXPECT_EQ(report(1056), 1030000);
    driver.clock.id = ++driver.id;
    EXPECT_EQ(report(1536), 1040000);
    EXPECT_EQ(report(1056), 1030000);
    driver.latency.min_rate = driver.latency.max_rate = 752;
    time.delay += 240;
    EXPECT_EQ(report(1776), 1045000);
}

TEST_F(PipeWirePresentation, RequiresCurrentDirectPlaybackClock) {
    driver.clock.delay = 1056;
    const auto fallback = [&](PipeWireDriver other) {
        EXPECT_EQ(timing.finish_us(time, 48000, 384, 1000000, time.now + 250000, other), 1040000);
    };
    fallback({});
    auto changed = driver;
    changed.clock.id++;
    fallback(changed);
    changed = driver;
    changed.clock.nsec--;
    fallback(changed);
    changed = driver;
    changed.clock.flags = 1;
    fallback(changed);
    changed = driver;
    std::strcpy(changed.clock.name, "api.alsa.c-3");
    fallback(changed);
    changed = driver;
    changed.clock.rate.denom = 44100;
    fallback(changed);
    changed = driver;
    changed.clock.delay = -1;
    fallback(changed);
    changed = driver;
    changed.latency.max_rate++;
    fallback(changed);
    EXPECT_EQ(driver.nominal_frames(time, 48000, time.now - 1), 0);
    EXPECT_EQ(driver.nominal_frames(time, 48000, time.now + 22000000), 0);
}

TEST_F(PipeWirePresentation, IncompleteOrReplacedDriverFallsBackUntilRenegotiated) {
    driver.clock.delay = 1056;
    EXPECT_EQ(driver.nominal_frames(time, 48000, time.now), 1536);
    for (auto id : {SPA_PARAM_Format, SPA_PARAM_ProcessLatency, SPA_PARAM_Latency}) {
        auto changed = driver;
        changed.param(id, nullptr);
        EXPECT_EQ(changed.nominal_frames(time, 48000, time.now), 0);
    }
    driver = {};
    driver.id = 81;
    EXPECT_EQ(driver.nominal_frames(time, 48000, time.now), 0);
}

TEST_F(PipeWirePresentation, ResampledStreamKeepsSignedGraphAndStreamUnitsSeparate) {
    time.delay = -480;
    time.queued = 220;
    time.buffered = 21;
    driver.clock.delay = 1056;
    EXPECT_EQ(timing.finish_us(time, 44100, 200, 1000000, time.now + 250000, driver), 1000000);
    time.rate = {2, 48000};
    EXPECT_EQ(timing.finish_us(time, 44100, 200, 1000000, time.now + 250000, driver), 990000);
}

// pipewire_ring_frames

TEST(PipeWireRingFrames, ScalesWithRateAndBufferMs) {
    EXPECT_EQ(pipewire_ring_frames(48000, 100), 4800U);
    EXPECT_EQ(pipewire_ring_frames(44100, 100), 4410U);
    EXPECT_EQ(pipewire_ring_frames(96000, 250), 24000U);
}

TEST(PipeWireRingFrames, FloorsAtMinRingFrames) {
    // 10 ms at 44.1 kHz is 441 frames, well under the floor, so the floor is what a caller gets.
    EXPECT_EQ(pipewire_ring_frames(44100, 10), MIN_RING_FRAMES);
    EXPECT_GT(pipewire_ring_frames(44100, 100), MIN_RING_FRAMES);
}

TEST(PipeWireRingFrames, ZeroBufferMsStillYieldsAUsableRing) {
    // Not a configuration anyone asks for, but --buffer-ms 0 must not produce a ring of nothing.
    EXPECT_EQ(pipewire_ring_frames(48000, 0), MIN_RING_FRAMES);
}

// pipewire_quantum_fit

TEST(PipeWireQuantumFit, ComfortableRingReportsNeitherFault) {
    // The default case: 100 ms at 48 kHz against the graph's usual 1024-frame quantum.
    const PipeWireQuantumFit fit = pipewire_quantum_fit(4800, 1024, 48000);
    EXPECT_FALSE(fit.starves);
    EXPECT_FALSE(fit.tight);
}

TEST(PipeWireQuantumFit, RingUnderThreeQuantaIsTightNotStarving) {
    const PipeWireQuantumFit fit = pipewire_quantum_fit(2048, 1024, 48000);
    EXPECT_FALSE(fit.starves);
    EXPECT_TRUE(fit.tight);
}

TEST(PipeWireQuantumFit, RingSmallerThanOneQuantumStarves) {
    // A forced 8192-frame quantum against a 100 ms ring: every cycle zero-fills.
    const PipeWireQuantumFit fit = pipewire_quantum_fit(4800, 8192, 48000);
    EXPECT_TRUE(fit.starves);
    EXPECT_FALSE(fit.tight);  // starving is reported instead of tight, never as well as
}

TEST(PipeWireQuantumFit, BoundariesFallOnTheRightSide) {
    EXPECT_FALSE(pipewire_quantum_fit(1024, 1024, 48000).starves);
    EXPECT_TRUE(pipewire_quantum_fit(1023, 1024, 48000).starves);
    // Exactly three quanta clears the floor; one frame short of three does not.
    EXPECT_FALSE(pipewire_quantum_fit(3072, 1024, 48000).tight);
    EXPECT_TRUE(pipewire_quantum_fit(3071, 1024, 48000).tight);
}

TEST(PipeWireQuantumFit, RecommendedBufferMsActuallyClearsTheFloor) {
    // The advice must fix the fault when passed back in.
    const uint32_t rate = 48000;
    const uint32_t quantum = 8192;
    const PipeWireQuantumFit bad = pipewire_quantum_fit(4800, quantum, rate);
    ASSERT_TRUE(bad.starves);
    ASSERT_GT(bad.recommended_buffer_ms, 0U);

    const PipeWireQuantumFit fixed =
        pipewire_quantum_fit(pipewire_ring_frames(rate, bad.recommended_buffer_ms), quantum, rate);
    EXPECT_FALSE(fixed.starves);
    EXPECT_FALSE(fixed.tight);
}

TEST(PipeWireQuantumFit, RecommendationRoundsUpAtAwkwardRates) {
    // 69.66 ms: rounding down to 69 would fail the check, so it rounds up.
    const PipeWireQuantumFit fit = pipewire_quantum_fit(1024, 1024, 44100);
    EXPECT_EQ(fit.recommended_buffer_ms, 70U);
    EXPECT_FALSE(
        pipewire_quantum_fit(pipewire_ring_frames(44100, fit.recommended_buffer_ms), 1024, 44100)
            .tight);
}

TEST(PipeWireQuantumFit, UnobservedGraphReportsNothing) {
    // No quantum yet means no verdict.
    const PipeWireQuantumFit no_quantum = pipewire_quantum_fit(4800, 0, 48000);
    EXPECT_FALSE(no_quantum.starves);
    EXPECT_FALSE(no_quantum.tight);
    EXPECT_EQ(no_quantum.recommended_buffer_ms, 0U);

    // And a rate of zero must not divide by it.
    const PipeWireQuantumFit no_rate = pipewire_quantum_fit(4800, 1024, 0);
    EXPECT_FALSE(no_rate.starves);
    EXPECT_FALSE(no_rate.tight);
    EXPECT_EQ(no_rate.recommended_buffer_ms, 0U);
}

}  // namespace
}  // namespace sendspin_cli

#endif  // SENDSPIN_CLI_HAVE_PIPEWIRE
