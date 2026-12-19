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

/// Whether captured PCM carries a signal, for the source role's `signal` state.

#pragma once

#include "audio_sink.h"

#include <cstddef>
#include <cstdint>

namespace sendspin_cli {

/// How long the level must stay above the threshold before a signal counts as present.
inline constexpr uint64_t SIGNAL_ATTACK_US = 500'000;
/// How long the level must stay below it before the signal counts as gone.
inline constexpr uint64_t SIGNAL_RELEASE_US = 5'000'000;

/// RMS of little-endian signed PCM against full scale, 0.0 to 1.0.
/// @param bit_depth 16, 24 (packed) or 32; anything else reads as silence.
double pcm_rms_level(const uint8_t* data, size_t len, uint8_t bit_depth);

/// Turns a stream of PCM buffers into present/absent, holding each state through short changes.
class SignalDetector {
public:
    SignalDetector(int threshold_db, StreamFormat format);

    /// Feeds one buffer of whole frames.
    /// @return Whether a signal is present after it.
    bool feed(const uint8_t* data, size_t len);

    bool present() const {
        return this->present_;
    }

    /// Back to absent, as for a device that went away.
    void reset();

private:
    double threshold_;
    StreamFormat format_;
    uint64_t above_us_{0};
    uint64_t below_us_{0};
    bool present_{false};
};

}  // namespace sendspin_cli
