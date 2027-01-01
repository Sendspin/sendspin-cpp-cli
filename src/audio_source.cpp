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

#include "audio_source.h"

#include "log.h"
#include "null_source.h"
#include "sink_recovery.h"

#ifdef SENDSPIN_CLI_HAVE_ALSA
#include "alsa_source.h"
#endif
#ifdef SENDSPIN_CLI_HAVE_PIPEWIRE
#include "pipewire_source.h"
#endif
#ifdef SENDSPIN_CLI_HAVE_PULSE
#include "pulse_source.h"
#endif
#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
#include "coreaudio_device.h"
#include "coreaudio_source.h"
#endif
#ifdef SENDSPIN_CLI_HAVE_PORTAUDIO
#include "portaudio_source.h"
#endif

#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

namespace sendspin_cli {

using sendspin::LogLevel;

static constexpr const char* LOG_TAG = LOG_TAG_AUDIO;

namespace {

/// Audio per read(); matches the source role's default chunk.
constexpr uint32_t READ_MS = 20;

/// Longest one read() may block, bounding how long a stop waits for the thread.
constexpr uint32_t READ_TIMEOUT_MS = 100;

/// Length of the window the capture rate is checked over.
constexpr int64_t RATE_WINDOW_MS = 1000;

#ifdef SENDSPIN_CLI_HAVE_PULSE
constexpr bool HAVE_PULSE = true;
#else
constexpr bool HAVE_PULSE = false;
#endif
#ifdef SENDSPIN_CLI_HAVE_PIPEWIRE
constexpr bool HAVE_PIPEWIRE = true;
#else
constexpr bool HAVE_PIPEWIRE = false;
#endif
#ifdef SENDSPIN_CLI_HAVE_LOOPBACK
constexpr bool HAVE_LOOPBACK = true;
#else
constexpr bool HAVE_LOOPBACK = false;
#endif

#ifdef SENDSPIN_CLI_HAVE_LOOPBACK
/// The loopback source on the first backend that can capture: PipeWire, PulseAudio, CoreAudio.
std::unique_ptr<AudioSource> make_loopback_source(const std::string& device, std::string& error) {
    std::string tried;
#ifdef SENDSPIN_CLI_HAVE_PIPEWIRE
    std::string pipewire_error;
    if (PipeWireAudioSource::daemon_answers(pipewire_error)) {
        return std::make_unique<PipeWireAudioSource>(device, true);
    }
    tried += "PipeWire: " + pipewire_error;
#endif
#ifdef SENDSPIN_CLI_HAVE_PULSE
    std::string pulse_error;
    if (PulseAudioSource::server_answers(pulse_error)) {
        return std::make_unique<PulseAudioSource>(device, true);
    }
    tried += (tried.empty() ? "" : "; ") + ("PulseAudio: " + pulse_error);
#endif
#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
    std::string coreaudio_error;
    if (CoreAudioTap::supported(coreaudio_error)) {
        return std::make_unique<CoreAudioSource>(device, true);
    }
    tried += (tried.empty() ? "" : "; ") + ("CoreAudio: " + coreaudio_error);
#endif
    error = "--input loopback found nothing to capture through (" + tried + ")";
    return nullptr;
}
#endif

}  // namespace

SourceCapture::SourceCapture(AudioSource& source, StreamFormat format, Writer writer)
    : source_(source), format_(format), writer_(std::move(writer)) {}

SourceCapture::~SourceCapture() {
    this->streaming_ = false;
    this->forwarding_ = false;
    this->stop_thread_();
}

namespace {

constexpr int SIGNAL_PRESENT = 1;
constexpr int SIGNAL_ABSENT = 2;

std::optional<sendspin::SourceSignal> to_signal(int value) {
    switch (value) {
        case SIGNAL_PRESENT:
            return sendspin::SourceSignal::PRESENT;
        case SIGNAL_ABSENT:
            return sendspin::SourceSignal::ABSENT;
        default:
            return std::nullopt;
    }
}

}  // namespace

void SourceCapture::enable_signal_detection(double threshold_dbfs) {
    if (this->sensing_) {
        return;
    }
    // Before the thread starts: from then on the detector is the capture thread's.
    const uint64_t rate = this->format_.sample_rate;
    this->detector_.emplace(threshold_dbfs, (rate * SIGNAL_ATTACK_MS + 999) / 1000,
                            (rate * SIGNAL_RELEASE_MS + 999) / 1000);
    this->sensing_ = true;
    log_line(LogLevel::INFO, LOG_TAG, "Sensing a signal on '%s' above %.0f dBFS",
             this->source_.name().c_str(), threshold_dbfs);
    this->start_thread_();
}

std::optional<sendspin::SourceSignal> SourceCapture::signal() const {
    return to_signal(this->signal_.load());
}

std::optional<sendspin::SourceSignal> SourceCapture::take_signal_change() {
    return to_signal(this->signal_change_.exchange(0));
}

void SourceCapture::publish_(std::optional<bool> change) {
    if (!change.has_value()) {
        return;
    }
    const int value = *change ? SIGNAL_PRESENT : SIGNAL_ABSENT;
    this->signal_ = value;
    this->signal_change_ = value;
    log_line(LogLevel::INFO, LOG_TAG, "Signal %s on '%s'", *change ? "present" : "absent",
             this->source_.name().c_str());
}

void SourceCapture::on_streaming_started() {
    if (this->streaming_) {
        return;
    }
    log_line(LogLevel::INFO, LOG_TAG, "Input stream opened: capturing from '%s'",
             this->source_.name().c_str());
    this->streaming_ = true;
    this->forwarding_ = true;
    this->start_thread_();
}

void SourceCapture::on_streaming_stopped() {
    if (!this->streaming_) {
        return;
    }
    this->streaming_ = false;
    this->forwarding_ = false;
    if (this->sensing_) {
        log_line(LogLevel::INFO, LOG_TAG, "Input stream closed: still sensing '%s'",
                 this->source_.name().c_str());
        return;
    }
    this->stop_thread_();
    log_line(LogLevel::INFO, LOG_TAG, "Input stream closed: released '%s'",
             this->source_.name().c_str());
}

void SourceCapture::start_thread_() {
    if (this->thread_.joinable()) {
        return;
    }
    this->stopping_ = false;
    this->thread_ = std::thread([this] { this->run_(); });
}

void SourceCapture::stop_thread_() {
    if (!this->thread_.joinable()) {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(this->stop_mutex_);
        this->stopping_ = true;
    }
    this->stop_cv_.notify_all();
    this->thread_.join();
}

bool SourceCapture::wait_(int64_t delay_ms) {
    std::unique_lock<std::mutex> lock(this->stop_mutex_);
    return !this->stop_cv_.wait_for(lock, std::chrono::milliseconds(delay_ms),
                                    [this] { return this->stopping_; });
}

void SourceCapture::run_() {
    const size_t bytes_per_frame = static_cast<size_t>(this->format_.channels) *
                                   (static_cast<size_t>(this->format_.bit_depth) / 8U);
    const size_t frames = static_cast<size_t>(this->format_.sample_rate) * READ_MS / 1000U;
    std::vector<uint8_t> buffer(std::max<size_t>(frames, 1) * bytes_per_frame);

    // More than a real card delivers even while draining a full ring after an overrun.
    const uint64_t window_limit = static_cast<uint64_t>(this->format_.sample_rate) * 3U / 2U;
    uint64_t window_frames = 0;
    auto window_start = std::chrono::steady_clock::now();
    auto last_audio = window_start;

    bool open = false;
    int64_t retry_ms = SINK_RESCAN_DELAY_MS;
    while (this->wait_(0)) {
        if (!open) {
            open = this->source_.open(this->format_);
            if (!open) {
                if (this->detector_) {
                    this->publish_(this->detector_->reset());
                }
                log_line(LogLevel::WARN, LOG_TAG,
                         "Input device '%s' is unavailable -- retrying in %lld ms",
                         this->source_.name().c_str(), static_cast<long long>(retry_ms));
                if (!this->wait_(retry_ms)) {
                    break;
                }
                retry_ms = std::min(retry_ms * 2, SINK_RESCAN_MAX_DELAY_MS);
                continue;
            }
            retry_ms = SINK_RESCAN_DELAY_MS;
        }

        int64_t capture_time_us = 0;
        const int bytes =
            this->source_.read(buffer.data(), buffer.size(), READ_TIMEOUT_MS, capture_time_us);
        if (bytes < 0) {
            log_line(LogLevel::WARN, LOG_TAG, "Input device '%s' was lost mid-stream -- reopening",
                     this->source_.name().c_str());
            this->source_.close();
            open = false;
            if (this->detector_) {
                this->publish_(this->detector_->reset());
            }
            // Paced even when the reopen works, so a device that opens but cannot read never spins.
            if (!this->wait_(SINK_RESCAN_DELAY_MS)) {
                break;
            }
            continue;
        }
        if (this->detector_) {
            const auto now = std::chrono::steady_clock::now();
            // A paused input can time out indefinitely without reporting device loss.
            if (now - last_audio >= std::chrono::milliseconds(SIGNAL_RELEASE_MS)) {
                this->publish_(this->detector_->reset());
            }
            if (bytes > 0) {
                last_audio = now;
                const auto length = static_cast<size_t>(bytes);
                this->publish_(this->detector_->feed(
                    pcm_level_dbfs(buffer.data(), length, this->format_.bit_depth),
                    length / bytes_per_frame));
            }
        }
        if (bytes == 0) {
            continue;
        }
        if (this->forwarding_) {
            // A refused write is the role's drop policy at work, not ours to retry.
            this->writer_(buffer.data(), static_cast<size_t>(bytes), capture_time_us);
        }

        // An unclocked PCM such as ALSA's `null` never blocks; hold it near real time.
        window_frames += static_cast<size_t>(bytes) / bytes_per_frame;
        const int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - window_start)
                                       .count();
        const bool over = window_frames > window_limit;
        if (over && !this->wait_(RATE_WINDOW_MS - elapsed_ms)) {
            break;
        }
        if (over || elapsed_ms >= RATE_WINDOW_MS) {
            window_frames = 0;
            window_start = std::chrono::steady_clock::now();
        }
    }

    if (open) {
        this->source_.close();
    }
}

std::string input_backend_list() {
    std::string list = "null, tone";
#ifdef SENDSPIN_CLI_HAVE_ALSA
    list += ", alsa";
#endif
    if (HAVE_PULSE) {
        list += ", pulse";
    }
    if (HAVE_PIPEWIRE) {
        list += ", pipewire";
    }
#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
    list += ", coreaudio";
#endif
#ifdef SENDSPIN_CLI_HAVE_PORTAUDIO
    list += ", portaudio";
#endif
    if (HAVE_LOOPBACK) {
        list += ", loopback";
    }
    return list;
}

void settle_server_capture_format(StreamFormat& format) {
    if (std::find(CAPTURE_BIT_DEPTHS.begin(), CAPTURE_BIT_DEPTHS.end(), format.bit_depth) ==
        CAPTURE_BIT_DEPTHS.end()) {
        format.bit_depth = CAPTURE_BIT_DEPTHS.front();
    }
    if (format.channels == 0) {
        format.channels = 2;
    }
    if (format.sample_rate == 0) {
        format.sample_rate = 48000;
    }
}

bool resolve_input_spec(const std::string& spec, InputSpec& out, std::string& error) {
    if (spec.empty()) {
        error = "empty input device -- run with -l to list what this build has";
        return false;
    }

    // Split on the first colon: ALSA names carry their own.
    const size_t colon = spec.find(':');
    const bool has_device = colon != std::string::npos;
    const std::string prefix = spec.substr(0, colon);
    const std::string rest = has_device ? spec.substr(colon + 1) : std::string();

    if (prefix == "null" || prefix == "tone") {
        if (has_device) {
            error = "the " + prefix + " input takes no device, so --input '" + spec +
                    "' means nothing -- use --input " + prefix + " on its own";
            return false;
        }
        out = {prefix == "tone" ? SourceBackend::Tone : SourceBackend::Null, ""};
        return true;
    }

    if (prefix == "alsa") {
#ifdef SENDSPIN_CLI_HAVE_ALSA
        if (rest.empty()) {
            error = "--input '" + spec +
                    "' names no device -- write --input alsa:<device>, or -l to list them";
            return false;
        }
        out = {SourceBackend::Alsa, rest};
        return true;
#else
        error =
            "the ALSA backend is not in this build, so --input takes only: " + input_backend_list();
        return false;
#endif
    }

    if (prefix == "pulse" || prefix == "pipewire") {
        const bool pulse = prefix == "pulse";
        if (!(pulse ? HAVE_PULSE : HAVE_PIPEWIRE)) {
            error = std::string("the ") + (pulse ? "PulseAudio" : "PipeWire") +
                    " backend is not in this build, so --input takes only: " + input_backend_list();
#ifdef SENDSPIN_CLI_HAVE_ALSA
            error += ". ALSA's plugin PCM of that name still works: --input alsa:" + prefix;
#endif
            return false;
        }
        out = {pulse ? SourceBackend::Pulse : SourceBackend::PipeWire,
               rest == "default" ? std::string() : rest};
        return true;
    }

    if (prefix == "coreaudio") {
#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
        if (has_device && rest.empty()) {
            error = "--input '" + spec +
                    "' names no device -- write --input coreaudio:<index|name>, or --input "
                    "coreaudio on its own for this host's default input";
            return false;
        }
        out = {SourceBackend::CoreAudio, rest};
        return true;
#else
        error = "the CoreAudio backend is not in this build -- it is macOS-only -- so --input "
                "takes only: " +
                input_backend_list();
        return false;
#endif
    }

    if (prefix == "loopback") {
        if (!HAVE_LOOPBACK) {
            error = "--input loopback needs the PipeWire, PulseAudio or CoreAudio backend, and "
                    "this build has none of them, so --input takes only: " +
                    input_backend_list();
            return false;
        }
        if (has_device && rest.empty()) {
            error = "--input '" + spec +
                    "' names no sink -- write --input loopback:<sink>, or --input loopback on "
                    "its own for the default sink";
            return false;
        }
        out = {SourceBackend::Loopback, rest == "default" ? std::string() : rest};
        return true;
    }

    if (prefix == "portaudio") {
#ifdef SENDSPIN_CLI_HAVE_PORTAUDIO
        if (has_device && rest.empty()) {
            error = "--input '" + spec +
                    "' names no device -- write --input portaudio:<index|name>, or --input "
                    "portaudio on its own for its default input";
            return false;
        }
        out = {SourceBackend::PortAudio, rest};
        return true;
#else
        error = "the PortAudio backend is not in this build, so --input takes only: " +
                input_backend_list();
        return false;
#endif
    }

#ifdef SENDSPIN_CLI_HAVE_ALSA
    out = {SourceBackend::Alsa, spec};
    return true;
#else
    error = "unknown input device '" + spec + "' -- this build has: " + input_backend_list() +
            " (run with -l)";
#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
    error += ". A CoreAudio device needs its prefix: --input coreaudio:" + spec;
#endif
    return false;
#endif
}

bool input_pcm_is_reachable(const std::string& pcm) {
    InputSpec spec;
    std::string error;
    return resolve_input_spec(pcm, spec, error) && spec.backend == SourceBackend::Alsa &&
           spec.device == pcm;
}

bool may_capture_own_playback(const DeviceSpec& output, const std::string& looped_sink) {
    switch (output.backend) {
        case SinkBackend::Null:
        case SinkBackend::Stdout:
            return false;
        case SinkBackend::Pulse:
        case SinkBackend::PipeWire:
            return looped_sink.empty() || output.device.empty() || output.device == "default" ||
                   output.device == looped_sink;
        case SinkBackend::Alsa:
        case SinkBackend::CoreAudio:
        case SinkBackend::PortAudio:
            return true;
    }
    return true;
}

#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
bool coreaudio_input_hears_output(const std::string& input, const std::string& output) {
    InputSpec captured_spec;
    DeviceSpec played_spec;
    std::string error;
    if (!resolve_input_spec(input, captured_spec, error) ||
        captured_spec.backend != SourceBackend::CoreAudio ||
        !resolve_device_spec(output, played_spec, error) ||
        played_spec.backend != SinkBackend::CoreAudio) {
        return false;
    }
    AudioDeviceID captured = kAudioObjectUnknown;
    AudioDeviceID played = kAudioObjectUnknown;
    if (!resolve_ca_device(captured_spec.device, CaDirection::Input, captured, error) ||
        !resolve_ca_device(played_spec.device, CaDirection::Output, played, error)) {
        return false;
    }
    // A hardware device's input is a microphone or line-in, not what the device plays.
    if (ca_u32_property(captured, kAudioDevicePropertyTransportType,
                        kAudioObjectPropertyScopeGlobal) != kAudioDeviceTransportTypeVirtual) {
        return false;
    }
    if (captured == played) {
        return true;
    }
    // A Multi-Output Device plays into each of its sub-devices.
    const AudioObjectPropertyAddress address =
        ca_address_of(kAudioAggregateDevicePropertyActiveSubDeviceList);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(played, &address, 0, nullptr, &size) != noErr) {
        return false;
    }
    std::vector<AudioObjectID> subdevices(size / sizeof(AudioObjectID));
    if (subdevices.empty() || AudioObjectGetPropertyData(played, &address, 0, nullptr, &size,
                                                         subdevices.data()) != noErr) {
        return false;
    }
    subdevices.resize(size / sizeof(AudioObjectID));
    return std::find(subdevices.begin(), subdevices.end(), captured) != subdevices.end();
}
#endif

std::unique_ptr<AudioSource> make_audio_source(const std::string& spec, StreamFormat& format,
                                               std::string& error) {
    InputSpec resolved;
    if (!resolve_input_spec(spec, resolved, error)) {
        return nullptr;
    }

    std::unique_ptr<AudioSource> source;
    switch (resolved.backend) {
        case SourceBackend::Null:
            source = std::make_unique<NullAudioSource>(NullSourceSignal::Silence);
            break;
        case SourceBackend::Tone:
            source = std::make_unique<NullAudioSource>(NullSourceSignal::Tone);
            break;
        case SourceBackend::Alsa:
#ifdef SENDSPIN_CLI_HAVE_ALSA
            source = std::make_unique<AlsaAudioSource>(resolved.device);
#endif
            break;
        case SourceBackend::Pulse:
#ifdef SENDSPIN_CLI_HAVE_PULSE
            source = std::make_unique<PulseAudioSource>(resolved.device);
#endif
            break;
        case SourceBackend::PipeWire:
#ifdef SENDSPIN_CLI_HAVE_PIPEWIRE
            source = std::make_unique<PipeWireAudioSource>(resolved.device);
#endif
            break;
        case SourceBackend::CoreAudio:
#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
            source = std::make_unique<CoreAudioSource>(resolved.device);
#endif
            break;
        case SourceBackend::Loopback:
#ifdef SENDSPIN_CLI_HAVE_LOOPBACK
            source = make_loopback_source(resolved.device, error);
            if (!source) {
                return nullptr;
            }
#endif
            break;
        case SourceBackend::PortAudio:
#ifdef SENDSPIN_CLI_HAVE_PORTAUDIO
            source = std::make_unique<PortAudioSource>(resolved.device);
#endif
            break;
    }
    if (!source) {
        error = "internal error: input device '" + spec +
                "' resolved to a backend this build cannot construct";
        return nullptr;
    }
    // Negotiated now so a typo or a busy card fails at startup, not at the first stream.
    if (!source->negotiate(format, error)) {
        return nullptr;
    }
    return source;
}

void print_capture_devices(std::FILE* out) {
    std::fprintf(out, "\nInput devices (--input):\n");
    std::fprintf(out, "  null      silence; needs no sound card at all\n");
    std::fprintf(out, "  tone      a 440 Hz test tone, for checking the path to a server\n");
#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
    std::fprintf(out, "  coreaudio this host's default input device, whatever it currently is\n");
#endif
#ifdef SENDSPIN_CLI_HAVE_PORTAUDIO
    std::fprintf(out, "  portaudio PortAudio's default input device as of startup\n");
#endif
    std::fprintf(out,
                 "\n--input reads its argument the way -o does: one of the names above, or\n"
                 "<backend>:<device> split on the first colon, where <backend> is one of:\n"
                 "%s.\n",
                 input_backend_list().c_str());
#ifdef SENDSPIN_CLI_HAVE_ALSA
    std::fprintf(out, "Anything else is an ALSA PCM name, so --input hw:1,0 and --input default\n"
                      "work with no prefix at all.\n");
    std::fprintf(out,
                 "\nALSA capture PCMs on this host (any of these names can follow --input):\n");
    AlsaAudioSource::list_devices(out);
    std::fprintf(out, "\nA capture stream runs at one format for the whole run: 48000 Hz, 2\n"
                      "channels, S16_LE where the PCM takes it, else the nearest it does take. A\n"
                      "plug-style PCM -- default, plughw: -- converts, so it takes the preferred\n"
                      "format whatever the hardware behind it captures.\n");
#endif

#ifdef SENDSPIN_CLI_HAVE_PULSE
    std::fprintf(out, "\nPulseAudio sources on this host (--input pulse:<source>):\n");
    PulseAudioSource::list_devices(out);
    std::fprintf(out,
                 "\nThe name on each source's own line is what follows --input pulse:. --input\n"
                 "pulse with no source at all follows whichever one the server calls default.\n");
#endif

#ifdef SENDSPIN_CLI_HAVE_PIPEWIRE
    std::fprintf(out, "\nPipeWire audio source nodes on this host (--input pipewire:<node>):\n");
    PipeWireAudioSource::list_devices(out);
    std::fprintf(out,
                 "\nThe name on each node's own line is what follows --input pipewire:. --input\n"
                 "pipewire with no node at all captures wherever the graph routes a capture\n"
                 "stream.\n");
#endif

#if defined(SENDSPIN_CLI_HAVE_PULSE) || defined(SENDSPIN_CLI_HAVE_PIPEWIRE)
    std::fprintf(out,
                 "\nLoopback (--input loopback[:<sink>]):\n"
                 "--input loopback captures what this host plays through its default sink, and\n"
                 "--input loopback:<sink> what one sink plays, through PipeWire if it is running,\n"
                 "else PulseAudio. This player's own playback is captured too if it goes there.\n");
#ifdef SENDSPIN_CLI_HAVE_PIPEWIRE
    std::fprintf(out, "\nPipeWire sinks:\n");
    PipeWireAudioSource::list_sinks(out);
#endif
#ifdef SENDSPIN_CLI_HAVE_PULSE
    std::fprintf(out, "\nPulseAudio sinks:\n");
    PulseAudioSource::list_sinks(out);
#endif

    std::fprintf(out, "\nA sound server converts, so a capture through one runs at 48000 Hz, 2\n"
                      "channels, 16-bit whatever the hardware behind it captures.\n");
#endif

#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
    std::fprintf(out, "\nCoreAudio input devices on this host (--input coreaudio:<index|name>):\n");
    CoreAudioSource::list_devices(out);
    std::fprintf(out,
                 "\nA capture stream runs at one format for the whole run: the device's\n"
                 "current rate, since CoreAudio does not resample capture, up to 2 channels,\n"
                 "16-bit. Audio MIDI Setup changes the rate. macOS asks for microphone access\n"
                 "the first time --input opens a device.\n");
#endif
#ifdef SENDSPIN_CLI_HAVE_PORTAUDIO
    std::fprintf(out, "\nPortAudio input devices on this host "
                      "(--input portaudio:<index|name|host API:name>):\n");
    PortAudioSource::list_devices(out);
    std::fprintf(out,
                 "\nA capture stream runs at one format for the whole run: 48000 Hz where the\n"
                 "device takes it, else its default rate, up to 2 channels, 16-bit where it\n"
                 "takes it. A device plugged in or made default after startup is not seen\n"
                 "until sendspin-cli restarts; while --input portaudio runs, that goes for\n"
                 "-o portaudio's device too.\n");
#endif
#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
    std::fprintf(out,
                 "\nLoopback (--input loopback[:<index|name>]):\n"
                 "--input loopback captures everything this Mac plays, and --input\n"
                 "loopback:<index|name> one output device, through a process tap (macOS 14.2 or\n"
                 "later). sendspin-cli's own playback is left out. macOS asks once for System\n"
                 "Audio Recording; refused, the capture is silent.\n"
                 "\nCoreAudio output devices on this host:\n");
    CoreAudioSource::list_loopback_devices(out);
#endif
#if !defined(SENDSPIN_CLI_HAVE_ALSA) && !defined(SENDSPIN_CLI_HAVE_PULSE) &&         \
    !defined(SENDSPIN_CLI_HAVE_PIPEWIRE) && !defined(SENDSPIN_CLI_HAVE_COREAUDIO) && \
    !defined(SENDSPIN_CLI_HAVE_PORTAUDIO)
    std::fprintf(out, "\nThis build has no ALSA, PulseAudio, PipeWire, CoreAudio or PortAudio\n"
                      "backend, so there is no sound card to capture from here.\n");
#endif
}

}  // namespace sendspin_cli
