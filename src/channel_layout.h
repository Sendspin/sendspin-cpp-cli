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

/// The speaker each channel of a 5.1 or 7.1 stream plays on.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace sendspin_cli {

/// A speaker of a 5.1 or 7.1 layout.
enum class Speaker : uint8_t {
    FrontLeft,
    FrontRight,
    FrontCenter,
    Lfe,
    RearLeft,
    RearRight,
    SideLeft,
    SideRight,
};

/// The speakers of a 5.1 (6-channel) or 7.1 (8-channel) stream, one per channel in stream order.
/// @return Empty for any other channel count.
std::span<const Speaker> stream_layout(uint8_t channels);

/// The 5.1 and 7.1 channel counts a device with `outputs` channels has a speaker each for.
/// @param map A --channel-map, which leaves only the count it names; empty for none.
std::vector<uint8_t> multichannel_counts(uint32_t outputs, std::span<const Speaker> map = {});

/// Parses a --channel-map: the speaker on each device output, e.g. `fl,fr,rl,rr,fc,lfe`.
/// @param error Set to the reason, without the flag's name.
/// @return true when the list names the speakers of 5.1 or of 7.1, each exactly once.
bool parse_channel_map(const std::string& list, std::vector<Speaker>& out, std::string& error);

/// Finds the stream channel each device channel plays, from the speaker on each device channel.
/// @param order One stream channel per device channel; empty when the device is in stream order.
/// @return false when `device` is not the speakers of a 5.1 or 7.1 stream, each exactly once.
bool channel_order(std::span<const Speaker> device, std::vector<uint8_t>& order);

/// Rewrites interleaved frames in place from stream order into device order.
/// @param order From channel_order(): one entry per channel of a frame, at most 8.
void reorder_channels(uint8_t* data, size_t frames, size_t bytes_per_sample,
                      std::span<const uint8_t> order);

}  // namespace sendspin_cli
