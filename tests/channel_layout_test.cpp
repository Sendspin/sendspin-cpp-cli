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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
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

TEST(ChannelLayout, ADeviceInStreamOrderNeedsNoReorder) {
    std::vector<uint8_t> order{9};
    ASSERT_TRUE(channel_order(stream_layout(6), order));
    EXPECT_TRUE(order.empty());
    ASSERT_TRUE(channel_order(stream_layout(8), order));
    EXPECT_TRUE(order.empty());
}

TEST(ChannelLayout, OrderNamesTheStreamChannelPerDeviceChannel) {
    // ALSA's own 5.1 order: the back pair before the center and LFE.
    const std::vector<Speaker> device{Speaker::FrontLeft, Speaker::FrontRight,  Speaker::RearLeft,
                                      Speaker::RearRight, Speaker::FrontCenter, Speaker::Lfe};
    std::vector<uint8_t> order;
    ASSERT_TRUE(channel_order(device, order));
    EXPECT_EQ(order, (std::vector<uint8_t>{0, 1, 4, 5, 2, 3}));
}

TEST(ChannelLayout, SevenPointOneOrderCoversAllEightChannels) {
    const std::vector<Speaker> device{Speaker::SideRight,   Speaker::SideLeft, Speaker::FrontLeft,
                                      Speaker::FrontRight,  Speaker::RearLeft, Speaker::RearRight,
                                      Speaker::FrontCenter, Speaker::Lfe};
    std::vector<uint8_t> order;
    ASSERT_TRUE(channel_order(device, order));
    EXPECT_EQ(order, (std::vector<uint8_t>{7, 6, 0, 1, 4, 5, 2, 3}));
}

TEST(ChannelLayout, OrderRefusesWhatIsNotTheStreamsSpeakers) {
    std::vector<uint8_t> order{9};
    // A speaker twice.
    EXPECT_FALSE(channel_order(
        std::vector<Speaker>{Speaker::FrontLeft, Speaker::FrontLeft, Speaker::FrontCenter,
                             Speaker::Lfe, Speaker::RearLeft, Speaker::RearRight},
        order));
    EXPECT_TRUE(order.empty());
    // Side speakers in a 5.1 layout.
    EXPECT_FALSE(channel_order(
        std::vector<Speaker>{Speaker::FrontLeft, Speaker::FrontRight, Speaker::FrontCenter,
                             Speaker::Lfe, Speaker::SideLeft, Speaker::SideRight},
        order));
    // A count without a layout.
    EXPECT_FALSE(
        channel_order(std::vector<Speaker>{Speaker::FrontLeft, Speaker::FrontRight}, order));
    EXPECT_FALSE(channel_order(std::vector<Speaker>(9, Speaker::FrontLeft), order));
}

/// Frames whose every byte names its stream channel in the high nibble and its byte in the low.
std::vector<uint8_t> tagged_frames(size_t frames, size_t channels, size_t bytes_per_sample) {
    std::vector<uint8_t> pcm;
    for (size_t frame = 0; frame < frames; ++frame) {
        for (size_t channel = 0; channel < channels; ++channel) {
            for (size_t byte = 0; byte < bytes_per_sample; ++byte) {
                pcm.push_back(static_cast<uint8_t>((channel << 4U) | byte));
            }
        }
    }
    return pcm;
}

TEST(ChannelLayout, ReorderMovesWholeSamplesAtEveryDepth) {
    const std::vector<uint8_t> order{0, 1, 4, 5, 2, 3};
    for (const size_t bytes_per_sample : {size_t{1}, size_t{2}, size_t{3}, size_t{4}}) {
        std::vector<uint8_t> pcm = tagged_frames(3, order.size(), bytes_per_sample);
        reorder_channels(pcm.data(), 3, bytes_per_sample, order);

        size_t at = 0;
        for (size_t frame = 0; frame < 3; ++frame) {
            for (const uint8_t stream_channel : order) {
                for (size_t byte = 0; byte < bytes_per_sample; ++byte, ++at) {
                    EXPECT_EQ(pcm[at], static_cast<uint8_t>((stream_channel << 4U) | byte))
                        << bytes_per_sample << " bytes/sample, frame " << frame;
                }
            }
        }
    }
}

TEST(ChannelLayout, ReorderTouchesOnlyTheFramesGiven) {
    const std::vector<uint8_t> order{7, 6, 0, 1, 4, 5, 2, 3};
    const std::vector<uint8_t> original = tagged_frames(2, order.size(), 2);
    std::vector<uint8_t> pcm = original;
    reorder_channels(pcm.data(), 1, 2, order);

    const size_t frame_bytes = order.size() * 2;
    EXPECT_EQ(pcm[0], uint8_t{7U << 4U});
    EXPECT_TRUE(std::equal(pcm.begin() + frame_bytes, pcm.end(), original.begin() + frame_bytes));
}

TEST(ChannelLayout, AChannelMapLeavesOnlyTheCountItNames) {
    const std::span<const Speaker> six = stream_layout(6);
    const std::span<const Speaker> eight = stream_layout(8);
    EXPECT_EQ(multichannel_counts(8, six), (std::vector<uint8_t>{6}));
    EXPECT_EQ(multichannel_counts(6, six), (std::vector<uint8_t>{6}));
    EXPECT_EQ(multichannel_counts(8, eight), (std::vector<uint8_t>{8}));
    EXPECT_TRUE(multichannel_counts(6, eight).empty());
    EXPECT_TRUE(multichannel_counts(2, six).empty());
}

TEST(ChannelLayout, AChannelMapNamesTheSpeakerOnEachOutput) {
    std::vector<Speaker> map;
    std::string error;
    ASSERT_TRUE(parse_channel_map("fl,fr,rl,rr,fc,lfe", map, error)) << error;
    EXPECT_EQ(map, (std::vector<Speaker>{Speaker::FrontLeft, Speaker::FrontRight, Speaker::RearLeft,
                                         Speaker::RearRight, Speaker::FrontCenter, Speaker::Lfe}));

    ASSERT_TRUE(parse_channel_map("sl,sr,fl,fr,fc,lfe,rl,rr", map, error)) << error;
    EXPECT_EQ(map, (std::vector<Speaker>{Speaker::SideLeft, Speaker::SideRight, Speaker::FrontLeft,
                                         Speaker::FrontRight, Speaker::FrontCenter, Speaker::Lfe,
                                         Speaker::RearLeft, Speaker::RearRight}));
}

TEST(ChannelLayout, ABadChannelMapIsRefusedWithTheReason) {
    const std::pair<const char*, const char*> cases[] = {
        {"fl,fr,xx,rr,fc,lfe", "unknown speaker 'xx'"},
        {"fl,fr,FC,lfe,rl,rr", "unknown speaker 'FC'"},
        {"", "unknown speaker ''"},
        {"fl,fr,fc,lfe,rl,rr,", "unknown speaker ''"},
        {"fl,fr", "the six speakers of 5.1"},
        {"fl,fl,fc,lfe,rl,rr", "each once"},
        {"fl,fr,fc,lfe,sl,sr", "the six speakers of 5.1 (fl, fr, fc, lfe, rl, rr)"},
        {"fl,fr,fc,lfe,rl,rr,sl", "the eight of 7.1"},
    };
    for (const auto& [list, reason] : cases) {
        std::vector<Speaker> map{Speaker::Lfe};
        std::string error;
        EXPECT_FALSE(parse_channel_map(list, map, error)) << list;
        EXPECT_NE(error.find(reason), std::string::npos) << list << ": " << error;
        EXPECT_EQ(map, (std::vector<Speaker>{Speaker::Lfe})) << list;
    }
}

}  // namespace
}  // namespace sendspin_cli
