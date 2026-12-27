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

#include "channel_layout.h"

#include <array>

namespace sendspin_cli {

namespace {

/// The channel order FLAC gives 7.1; 5.1 is its first six.
constexpr std::array<Speaker, 8> STREAM_ORDER{
    Speaker::FrontLeft, Speaker::FrontRight, Speaker::FrontCenter, Speaker::Lfe,
    Speaker::RearLeft,  Speaker::RearRight,  Speaker::SideLeft,    Speaker::SideRight};

constexpr std::array<uint8_t, 2> MULTICHANNEL_COUNTS{6, 8};

}  // namespace

std::span<const Speaker> stream_layout(uint8_t channels) {
    for (const uint8_t count : MULTICHANNEL_COUNTS) {
        if (channels == count) {
            return std::span<const Speaker>(STREAM_ORDER).first(count);
        }
    }
    return {};
}

std::vector<uint8_t> multichannel_counts(uint32_t outputs) {
    std::vector<uint8_t> counts;
    for (const uint8_t count : MULTICHANNEL_COUNTS) {
        if (count <= outputs) {
            counts.push_back(count);
        }
    }
    return counts;
}

}  // namespace sendspin_cli
