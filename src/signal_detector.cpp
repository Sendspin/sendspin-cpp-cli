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

#include "signal_detector.h"

#include <algorithm>
#include <cmath>

namespace sendspin_cli {

namespace {

/// One little-endian signed sample of `bytes` bytes, scaled to -1.0..1.0.
double sample_at(const uint8_t* p, size_t bytes) {
    switch (bytes) {
        case 2: {
            const auto value = static_cast<int16_t>(static_cast<uint16_t>(p[0]) |
                                                    static_cast<uint16_t>(p[1]) << 8U);
            return static_cast<double>(value) / 32768.0;
        }
        case 3: {
            // Shifted to the top of 32 bits so the sign comes along.
            const auto value = static_cast<int32_t>(static_cast<uint32_t>(p[0]) << 8U |
                                                    static_cast<uint32_t>(p[1]) << 16U |
                                                    static_cast<uint32_t>(p[2]) << 24U);
            return static_cast<double>(value) / 2147483648.0;
        }
        case 4: {
            const auto value = static_cast<int32_t>(
                static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8U |
                static_cast<uint32_t>(p[2]) << 16U | static_cast<uint32_t>(p[3]) << 24U);
            return static_cast<double>(value) / 2147483648.0;
        }
        default:
            return 0.0;
    }
}

}  // namespace

double pcm_rms_level(const uint8_t* data, size_t len, uint8_t bit_depth) {
    const size_t bytes = bit_depth / 8U;
    if (bit_depth % 8U != 0 || bytes < 2 || bytes > 4 || len < bytes) {
        return 0.0;
    }
    const size_t samples = len / bytes;
    double sum = 0.0;
    for (size_t i = 0; i < samples; ++i) {
        const double sample = sample_at(data + i * bytes, bytes);
        sum += sample * sample;
    }
    return std::min(1.0, std::sqrt(sum / static_cast<double>(samples)));
}

SignalDetector::SignalDetector(int threshold_db, StreamFormat format)
    : threshold_(std::pow(10.0, static_cast<double>(threshold_db) / 20.0)), format_(format) {}

bool SignalDetector::feed(const uint8_t* data, size_t len) {
    const size_t bytes_per_frame =
        static_cast<size_t>(this->format_.channels) * (this->format_.bit_depth / 8U);
    if (bytes_per_frame == 0 || this->format_.sample_rate == 0) {
        return this->present_;
    }
    const uint64_t duration_us =
        static_cast<uint64_t>(len / bytes_per_frame) * 1'000'000U / this->format_.sample_rate;

    if (pcm_rms_level(data, len, this->format_.bit_depth) >= this->threshold_) {
        this->above_us_ += duration_us;
        this->below_us_ = 0;
        if (this->above_us_ >= SIGNAL_ATTACK_US) {
            this->present_ = true;
        }
    } else {
        this->below_us_ += duration_us;
        this->above_us_ = 0;
        if (this->below_us_ >= SIGNAL_RELEASE_US) {
            this->present_ = false;
        }
    }
    return this->present_;
}

void SignalDetector::reset() {
    this->above_us_ = 0;
    this->below_us_ = 0;
    this->present_ = false;
}

}  // namespace sendspin_cli
