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

#include <algorithm>
#include <array>
#include <cstring>

namespace sendspin_cli {

namespace {

/// The channel order FLAC gives 7.1; 5.1 is its first six.
constexpr std::array<Speaker, 8> STREAM_ORDER{
    Speaker::FrontLeft, Speaker::FrontRight, Speaker::FrontCenter, Speaker::Lfe,
    Speaker::RearLeft,  Speaker::RearRight,  Speaker::SideLeft,    Speaker::SideRight};

constexpr std::array<uint8_t, 2> MULTICHANNEL_COUNTS{6, 8};

/// Widest sample the decoders emit, in bytes.
constexpr size_t MAX_BYTES_PER_SAMPLE = 4;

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

bool channel_order(std::span<const Speaker> device, std::vector<uint8_t>& order) {
    order.clear();
    if (device.size() > STREAM_ORDER.size()) {
        return false;
    }
    const std::span<const Speaker> stream = stream_layout(static_cast<uint8_t>(device.size()));
    if (!std::is_permutation(device.begin(), device.end(), stream.begin(), stream.end())) {
        return false;
    }
    if (std::equal(device.begin(), device.end(), stream.begin())) {
        return true;
    }
    for (const Speaker speaker : device) {
        order.push_back(static_cast<uint8_t>(std::find(stream.begin(), stream.end(), speaker) -
                                             stream.begin()));
    }
    return true;
}

void reorder_channels(uint8_t* data, size_t frames, size_t bytes_per_sample,
                      std::span<const uint8_t> order) {
    std::array<uint8_t, STREAM_ORDER.size() * MAX_BYTES_PER_SAMPLE> frame{};
    const size_t bytes_per_frame = order.size() * bytes_per_sample;
    if (bytes_per_frame == 0 || bytes_per_frame > frame.size()) {
        return;
    }
    for (size_t index = 0; index < frames; ++index, data += bytes_per_frame) {
        std::memcpy(frame.data(), data, bytes_per_frame);
        for (size_t channel = 0; channel < order.size(); ++channel) {
            std::memcpy(data + (channel * bytes_per_sample),
                        frame.data() + (order[channel] * bytes_per_sample), bytes_per_sample);
        }
    }
}

}  // namespace sendspin_cli
