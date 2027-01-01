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

/// How a PCM's channel map orders 5.1 and 7.1; built only with the ALSA backend.

#ifdef SENDSPIN_CLI_HAVE_ALSA

#include "alsa_sink.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

namespace sendspin_cli {
namespace {

using Positions = std::vector<unsigned int>;

TEST(AlsaChannelOrder, ADeviceInAlsaOrderTakesTheStreamChannelOfEachPosition) {
    std::vector<uint8_t> order;

    ASSERT_TRUE(alsa_channel_order(Positions{SND_CHMAP_FL, SND_CHMAP_FR, SND_CHMAP_RL, SND_CHMAP_RR,
                                             SND_CHMAP_FC, SND_CHMAP_LFE},
                                   order));
    EXPECT_EQ(order, (std::vector<uint8_t>{0, 1, 4, 5, 2, 3}));

    ASSERT_TRUE(
        alsa_channel_order(Positions{SND_CHMAP_FL, SND_CHMAP_FR, SND_CHMAP_RL, SND_CHMAP_RR,
                                     SND_CHMAP_FC, SND_CHMAP_LFE, SND_CHMAP_SL, SND_CHMAP_SR},
                           order));
    EXPECT_EQ(order, (std::vector<uint8_t>{0, 1, 4, 5, 2, 3, 6, 7}));
}

TEST(AlsaChannelOrder, ADeviceInStreamOrderNeedsNoReordering) {
    std::vector<uint8_t> order{9};

    ASSERT_TRUE(alsa_channel_order(Positions{SND_CHMAP_FL, SND_CHMAP_FR, SND_CHMAP_FC,
                                             SND_CHMAP_LFE, SND_CHMAP_RL, SND_CHMAP_RR},
                                   order));
    EXPECT_TRUE(order.empty());
}

TEST(AlsaChannelOrder, ASidePairOnA51DeviceIsItsRearPair) {
    std::vector<uint8_t> order{9};

    // The stream's rear pair plays on SL SR, so center and LFE stay where the device has them.
    ASSERT_TRUE(alsa_channel_order(Positions{SND_CHMAP_FL, SND_CHMAP_FR, SND_CHMAP_FC,
                                             SND_CHMAP_LFE, SND_CHMAP_SL, SND_CHMAP_SR},
                                   order));
    EXPECT_TRUE(order.empty());

    ASSERT_TRUE(alsa_channel_order(Positions{SND_CHMAP_FL, SND_CHMAP_FR, SND_CHMAP_SL, SND_CHMAP_SR,
                                             SND_CHMAP_FC, SND_CHMAP_LFE},
                                   order));
    EXPECT_EQ(order, (std::vector<uint8_t>{0, 1, 4, 5, 2, 3}));
}

TEST(AlsaChannelOrder, A71DeviceKeepsItsSideAndRearPairsApart) {
    std::vector<uint8_t> order;

    ASSERT_TRUE(
        alsa_channel_order(Positions{SND_CHMAP_FL, SND_CHMAP_FR, SND_CHMAP_SL, SND_CHMAP_SR,
                                     SND_CHMAP_FC, SND_CHMAP_LFE, SND_CHMAP_RL, SND_CHMAP_RR},
                           order));
    EXPECT_EQ(order, (std::vector<uint8_t>{0, 1, 6, 7, 2, 3, 4, 5}));
}

TEST(AlsaChannelOrder, PositionsThatNameNoLayoutAreRefused) {
    std::vector<uint8_t> order;

    // What a PCM without a channel map of its own reports.
    EXPECT_FALSE(
        alsa_channel_order(Positions{SND_CHMAP_UNKNOWN, SND_CHMAP_UNKNOWN, SND_CHMAP_UNKNOWN,
                                     SND_CHMAP_UNKNOWN, SND_CHMAP_UNKNOWN, SND_CHMAP_UNKNOWN},
                           order));
    // Six channels with a rear and a side pair and no center or LFE.
    EXPECT_FALSE(alsa_channel_order(Positions{SND_CHMAP_FL, SND_CHMAP_FR, SND_CHMAP_RL,
                                              SND_CHMAP_RR, SND_CHMAP_SL, SND_CHMAP_SR},
                                    order));
    EXPECT_FALSE(alsa_channel_order(Positions{SND_CHMAP_FL, SND_CHMAP_FR}, order));
    EXPECT_TRUE(order.empty());
}

}  // namespace
}  // namespace sendspin_cli

#endif  // SENDSPIN_CLI_HAVE_ALSA
