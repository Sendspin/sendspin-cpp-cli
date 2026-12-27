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

/// The channel layout of a 5.1 or 7.1 stream, without an audio device.

#include "channel_layout.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <vector>

namespace sendspin_cli {
namespace {

std::vector<Speaker> as_vector(std::span<const Speaker> layout) {
    return {layout.begin(), layout.end()};
}

TEST(ChannelLayout, FivePointOneIsInFlacOrder) {
    EXPECT_EQ(as_vector(stream_layout(6)),
              (std::vector<Speaker>{Speaker::FrontLeft, Speaker::FrontRight, Speaker::FrontCenter,
                                    Speaker::Lfe, Speaker::RearLeft, Speaker::RearRight}));
}

TEST(ChannelLayout, SevenPointOneAddsTheSidesLast) {
    EXPECT_EQ(as_vector(stream_layout(8)),
              (std::vector<Speaker>{Speaker::FrontLeft, Speaker::FrontRight, Speaker::FrontCenter,
                                    Speaker::Lfe, Speaker::RearLeft, Speaker::RearRight,
                                    Speaker::SideLeft, Speaker::SideRight}));
}

TEST(ChannelLayout, OtherCountsHaveNoLayout) {
    for (const uint8_t channels : {0, 1, 2, 4, 5, 7, 9}) {
        EXPECT_TRUE(stream_layout(channels).empty()) << "channels " << int{channels};
    }
}

TEST(ChannelLayout, ADeviceCarriesTheCountsItHasOutputsFor) {
    EXPECT_TRUE(multichannel_counts(2).empty());
    EXPECT_TRUE(multichannel_counts(5).empty());
    EXPECT_EQ(multichannel_counts(6), (std::vector<uint8_t>{6}));
    EXPECT_EQ(multichannel_counts(7), (std::vector<uint8_t>{6}));
    EXPECT_EQ(multichannel_counts(8), (std::vector<uint8_t>{6, 8}));
    EXPECT_EQ(multichannel_counts(32), (std::vector<uint8_t>{6, 8}));
}

}  // namespace
}  // namespace sendspin_cli
