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

/// The level meter and hold times behind the source role's `signal` state.

#include "signal_detector.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace sendspin_cli {
namespace {

constexpr StreamFormat STEREO_16{48000, 2, 16};

/// `ms` of 16-bit stereo, every sample at `amplitude` of full scale with alternating sign.
std::vector<uint8_t> square_16(double amplitude, uint32_t ms) {
    const size_t samples = static_cast<size_t>(STEREO_16.sample_rate) * ms / 1000U * 2U;
    const auto peak = static_cast<int16_t>(std::lround(amplitude * 32767.0));
    std::vector<uint8_t> pcm;
    pcm.reserve(samples * 2U);
    for (size_t i = 0; i < samples; ++i) {
        const auto value = static_cast<uint16_t>(i % 4U < 2U ? peak : -peak);
        pcm.push_back(static_cast<uint8_t>(value & 0xFFU));
        pcm.push_back(static_cast<uint8_t>(value >> 8U));
    }
    return pcm;
}

/// Feeds `total_ms` of square_16(`amplitude`) in 20 ms reads.
bool feed_for(SignalDetector& detector, double amplitude, uint32_t total_ms) {
    const std::vector<uint8_t> chunk = square_16(amplitude, 20);
    bool present = detector.present();
    for (uint32_t elapsed = 0; elapsed < total_ms; elapsed += 20) {
        present = detector.feed(chunk.data(), chunk.size());
    }
    return present;
}

/// -40 dBFS, well above a -50 threshold.
constexpr double LOUD = 0.01;
/// -60 dBFS, below it.
constexpr double QUIET = 0.001;

TEST(PcmRmsLevel, SilenceIsZero) {
    const std::vector<uint8_t> pcm(960, 0);
    EXPECT_EQ(pcm_rms_level(pcm.data(), pcm.size(), 16), 0.0);
    EXPECT_EQ(pcm_rms_level(pcm.data(), pcm.size(), 24), 0.0);
    EXPECT_EQ(pcm_rms_level(pcm.data(), pcm.size(), 32), 0.0);
}

TEST(PcmRmsLevel, ASquareWaveReadsAsItsAmplitude) {
    const std::vector<uint8_t> pcm = square_16(0.5, 20);
    EXPECT_NEAR(pcm_rms_level(pcm.data(), pcm.size(), 16), 0.5, 0.001);
}

TEST(PcmRmsLevel, NegativeFullScaleIsReadSignedAtEveryDepth) {
    // The most negative sample at each depth, little-endian.
    const std::vector<uint8_t> s16{0x00, 0x80};
    const std::vector<uint8_t> s24{0x00, 0x00, 0x80};
    const std::vector<uint8_t> s32{0x00, 0x00, 0x00, 0x80};
    EXPECT_DOUBLE_EQ(pcm_rms_level(s16.data(), s16.size(), 16), 1.0);
    EXPECT_DOUBLE_EQ(pcm_rms_level(s24.data(), s24.size(), 24), 1.0);
    EXPECT_DOUBLE_EQ(pcm_rms_level(s32.data(), s32.size(), 32), 1.0);
}

TEST(PcmRmsLevel, PackedTwentyFourBitHalfScale) {
    // 0x400000 is half of 24-bit full scale; -0x400000 is 0xC00000.
    const std::vector<uint8_t> pcm{0x00, 0x00, 0x40, 0x00, 0x00, 0xC0};
    EXPECT_NEAR(pcm_rms_level(pcm.data(), pcm.size(), 24), 0.5, 1e-9);
}

TEST(PcmRmsLevel, AnUnknownDepthOrShortBufferIsSilence) {
    const std::vector<uint8_t> pcm{0xFF, 0x7F, 0xFF, 0x7F};
    EXPECT_EQ(pcm_rms_level(pcm.data(), pcm.size(), 8), 0.0);
    EXPECT_EQ(pcm_rms_level(pcm.data(), pcm.size(), 20), 0.0);
    EXPECT_EQ(pcm_rms_level(pcm.data(), 1, 16), 0.0);
}

TEST(SignalDetector, StartsAbsent) {
    const SignalDetector detector(-50, STEREO_16);
    EXPECT_FALSE(detector.present());
}

TEST(SignalDetector, ASignalCountsAfterHalfASecond) {
    SignalDetector detector(-50, STEREO_16);
    EXPECT_FALSE(feed_for(detector, LOUD, 480));
    EXPECT_TRUE(feed_for(detector, LOUD, 20));
}

TEST(SignalDetector, QuietInputNeverCounts) {
    SignalDetector detector(-50, STEREO_16);
    EXPECT_FALSE(feed_for(detector, QUIET, 10'000));
}

TEST(SignalDetector, TheThresholdIsWhatDecides) {
    SignalDetector strict(-30, STEREO_16);
    SignalDetector lenient(-70, STEREO_16);
    EXPECT_FALSE(feed_for(strict, LOUD, 1000));
    EXPECT_TRUE(feed_for(lenient, QUIET, 1000));
}

TEST(SignalDetector, AShortSoundDoesNotCount) {
    SignalDetector detector(-50, STEREO_16);
    feed_for(detector, LOUD, 400);
    feed_for(detector, QUIET, 20);
    EXPECT_FALSE(feed_for(detector, LOUD, 400));
}

TEST(SignalDetector, TheSignalGoesAfterFiveSecondsOfQuiet) {
    SignalDetector detector(-50, STEREO_16);
    ASSERT_TRUE(feed_for(detector, LOUD, 500));
    EXPECT_TRUE(feed_for(detector, QUIET, 4980));
    EXPECT_FALSE(feed_for(detector, QUIET, 20));
}

TEST(SignalDetector, AShortPauseKeepsTheSignal) {
    SignalDetector detector(-50, STEREO_16);
    ASSERT_TRUE(feed_for(detector, LOUD, 500));
    feed_for(detector, QUIET, 4000);
    feed_for(detector, LOUD, 20);
    EXPECT_TRUE(feed_for(detector, QUIET, 4000));
}

TEST(SignalDetector, ResetGoesBackToAbsent) {
    SignalDetector detector(-50, STEREO_16);
    ASSERT_TRUE(feed_for(detector, LOUD, 500));
    detector.reset();
    EXPECT_FALSE(detector.present());
    EXPECT_FALSE(feed_for(detector, LOUD, 480));
}

}  // namespace
}  // namespace sendspin_cli
