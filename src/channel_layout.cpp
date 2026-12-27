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
#include <utility>

namespace sendspin_cli {

namespace {

/// The channel order FLAC gives 7.1; 5.1 is its first six.
constexpr std::array<Speaker, 8> STREAM_ORDER{
    Speaker::FrontLeft, Speaker::FrontRight, Speaker::FrontCenter, Speaker::Lfe,
    Speaker::RearLeft,  Speaker::RearRight,  Speaker::SideLeft,    Speaker::SideRight};

constexpr std::array<uint8_t, 2> MULTICHANNEL_COUNTS{6, 8};

/// How --channel-map spells each Speaker, indexed by its value.
constexpr std::array<const char*, 8> SPEAKER_NAMES{"fl", "fr", "fc", "lfe", "rl", "rr", "sl", "sr"};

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

std::vector<uint8_t> multichannel_counts(uint32_t outputs, std::span<const Speaker> map) {
    std::vector<uint8_t> counts;
    for (const uint8_t count : MULTICHANNEL_COUNTS) {
        if (count <= outputs && (map.empty() || map.size() == count)) {
            counts.push_back(count);
        }
    }
    return counts;
}

bool parse_channel_map(const std::string& list, std::vector<Speaker>& out, std::string& error) {
    std::vector<Speaker> map;
    size_t begin = 0;
    while (true) {
        const size_t comma = list.find(',', begin);
        const std::string name = list.substr(begin, comma - begin);
        const auto known = std::find(SPEAKER_NAMES.begin(), SPEAKER_NAMES.end(), name);
        if (known == SPEAKER_NAMES.end()) {
            error = "unknown speaker '" + name + "' -- expected fl, fr, fc, lfe, rl, rr, sl or sr";
            return false;
        }
        map.push_back(static_cast<Speaker>(known - SPEAKER_NAMES.begin()));
        if (comma == std::string::npos) {
            break;
        }
        begin = comma + 1;
    }

    std::vector<uint8_t> order;
    if (!channel_order(map, order)) {
        error = "expected the six speakers of 5.1 (fl, fr, fc, lfe, rl, rr) or the eight of 7.1 "
                "(those and sl, sr), each once, in the order of the device's outputs";
        return false;
    }
    out = std::move(map);
    return true;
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
