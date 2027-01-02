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

#include "pipewire_sink.h"

#include "channel_layout.h"
#include "log.h"
#include "pcm_volume.h"

#include <sendspin/client.h>
#include <sendspin/config.h>

#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/support/log.h>
#include <spa/utils/dict.h>
#include <spa/utils/json.h>
#include <spa/utils/result.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace sendspin_cli {

using sendspin::LogLevel;
using sendspin::SendspinClient;

static constexpr const char* LOG_TAG = LOG_TAG_AUDIO;

namespace {

/// The name this stream carries in the graph.
constexpr const char* PIPEWIRE_APP_NAME = "sendspin-cli";

/// SPA format per PROBE_BIT_DEPTHS entry, exactly as the player emits; PipeWire converts.
constexpr std::array<spa_audio_format, PROBE_BIT_DEPTHS.size()> PROBE_FORMATS{
    SPA_AUDIO_FORMAT_S8, SPA_AUDIO_FORMAT_S16_LE, SPA_AUDIO_FORMAT_S24_LE, SPA_AUDIO_FORMAT_S32_LE};

/// How this backend spells PROBE_BIT_DEPTHS, in the same order: SPA's own names.
constexpr std::array<const char*, PROBE_BIT_DEPTHS.size()> PROBE_FORMAT_NAMES{"S8", "S16_LE",
                                                                              "S24_LE", "S32_LE"};

/// SPA's channel id per Speaker, in the enum's order.
constexpr std::array<uint32_t, 8> SPEAKER_POSITIONS{
    SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_LFE,
    SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR, SPA_AUDIO_CHANNEL_SL, SPA_AUDIO_CHANNEL_SR};

/// Maps the stream's bit depth onto the SPA format it is carried in.
bool spa_format_for(uint8_t bits_per_sample, spa_audio_format& format) {
    for (size_t i = 0; i < PROBE_BIT_DEPTHS.size(); ++i) {
        if (PROBE_BIT_DEPTHS[i] == bits_per_sample) {
            format = PROBE_FORMATS[i];
            return true;
        }
    }
    return false;
}

/// The registry walk's state, shared between its callbacks and the thread waiting on them.
struct RegistryWalk {
    pw_thread_loop* loop{nullptr};
    pw_core* core{nullptr};
    pw_registry* registry{nullptr};
    std::vector<const char*> media_classes;
    std::vector<PipeWireNode> nodes;
    /// The registry id of each entry of `nodes`.
    std::vector<uint32_t> node_ids;
    /// The node id of every input port seen, one entry per port.
    std::vector<uint32_t> input_port_nodes;
    /// The session manager's "default" metadata, bound to read the default sink from.
    pw_metadata* metadata{nullptr};
    spa_hook metadata_hook{};
    std::string default_sink;
    int sync_seq{0};
    bool done{false};
    bool failed{false};
    /// The daemon's refusal reason, so it is not reported as a timeout.
    std::string error_message;
};

/// The node a `default.audio.sink` metadata value names: the "name" member of its JSON object.
std::string default_node_name(const char* value) {
    spa_json object{};
    spa_json members{};
    spa_json_init(&object, value, std::strlen(value));
    if (spa_json_enter_object(&object, &members) <= 0) {
        return "";
    }
    char key[64];
    while (spa_json_get_string(&members, key, sizeof(key)) > 0) {
        if (std::strcmp(key, "name") == 0) {
            char name[512];
            return (spa_json_get_string(&members, name, sizeof(name)) > 0) ? name : "";
        }
        const char* skipped = nullptr;
        if (spa_json_next(&members, &skipped) <= 0) {
            break;
        }
    }
    return "";
}

int metadata_property_cb(void* data, uint32_t /*subject*/, const char* key, const char* /*type*/,
                         const char* value) {
    auto* walk = static_cast<RegistryWalk*>(data);
    if (key != nullptr && value != nullptr && std::strcmp(key, "default.audio.sink") == 0) {
        walk->default_sink = default_node_name(value);
    }
    return 0;
}

// Zeroed then assigned: these structs gain members across PipeWire releases, so never list them.
constexpr pw_metadata_events METADATA_EVENTS = [] {
    pw_metadata_events events{};
    events.version = PW_VERSION_METADATA_EVENTS;
    events.property = metadata_property_cb;
    return events;
}();

void registry_global_cb(void* data, uint32_t id, uint32_t /*permissions*/, const char* type,
                        uint32_t /*version*/, const struct spa_dict* props) {
    auto* walk = static_cast<RegistryWalk*>(data);
    if (props == nullptr || type == nullptr) {
        return;
    }
    if (std::strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
        const char* node = spa_dict_lookup(props, PW_KEY_NODE_ID);
        const char* direction = spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
        if (node != nullptr && direction != nullptr && std::strcmp(direction, "in") == 0) {
            walk->input_port_nodes.push_back(
                static_cast<uint32_t>(std::strtoul(node, nullptr, 10)));
        }
        return;
    }
    if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
        const char* name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (walk->metadata != nullptr || name == nullptr || std::strcmp(name, "default") != 0) {
            return;
        }
        walk->metadata = static_cast<pw_metadata*>(
            pw_registry_bind(walk->registry, id, type, PW_VERSION_METADATA, 0));
        if (walk->metadata != nullptr) {
            pw_metadata_add_listener(walk->metadata, &walk->metadata_hook, &METADATA_EVENTS, walk);
            // A second round trip, so the walk also waits for the metadata's properties.
            walk->sync_seq = pw_core_sync(walk->core, PW_ID_CORE, 0);
        }
        return;
    }
    if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) {
        return;
    }
    const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    const bool wanted = media_class != nullptr &&
                        std::any_of(walk->media_classes.begin(), walk->media_classes.end(),
                                    [media_class](const char* candidate) {
                                        return std::strcmp(media_class, candidate) == 0;
                                    });
    if (!wanted) {
        return;
    }
    const char* node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    if (node_name == nullptr) {
        return;  // nothing a device spec could name
    }
    const char* description = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
    if (description == nullptr) {
        description = spa_dict_lookup(props, PW_KEY_NODE_NICK);
    }
    walk->nodes.push_back({node_name, (description != nullptr) ? description : "", media_class});
    walk->node_ids.push_back(id);
}

void core_done_cb(void* data, uint32_t id, int seq) {
    auto* walk = static_cast<RegistryWalk*>(data);
    // Our sync round trip is back, so the registry walk is complete.
    if (id == PW_ID_CORE && seq == walk->sync_seq) {
        walk->done = true;
        pw_thread_loop_signal(walk->loop, false);
    }
}

void core_error_cb(void* data, uint32_t id, int /*seq*/, int res, const char* message) {
    auto* walk = static_cast<RegistryWalk*>(data);
    if (id == PW_ID_CORE) {
        walk->error_message =
            (message != nullptr && *message != '\0') ? message : spa_strerror(res);
        walk->failed = true;
        walk->done = true;
        pw_thread_loop_signal(walk->loop, false);
    }
}

// Zeroed then assigned: these structs gain members across PipeWire releases, so never list them.
constexpr pw_registry_events REGISTRY_EVENTS = [] {
    pw_registry_events events{};
    events.version = PW_VERSION_REGISTRY_EVENTS;
    events.global = registry_global_cb;
    return events;
}();

constexpr pw_core_events CORE_EVENTS = [] {
    pw_core_events events{};
    events.version = PW_VERSION_CORE_EVENTS;
    events.done = core_done_cb;
    events.error = core_error_cb;
    return events;
}();

}  // namespace

bool pipewire_list_nodes(std::initializer_list<const char*> media_classes,
                         std::vector<PipeWireNode>& out, std::string& error, int timeout_ms) {
    pw_thread_loop* loop = pw_thread_loop_new("sendspin-pw-scan", nullptr);
    if (loop == nullptr) {
        error = "cannot create a PipeWire loop";
        return false;
    }
    if (pw_thread_loop_start(loop) < 0) {
        error = "cannot start the PipeWire loop thread";
        pw_thread_loop_destroy(loop);
        return false;
    }

    RegistryWalk walk;
    walk.loop = loop;
    walk.media_classes = media_classes;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_registry* registry = nullptr;
    spa_hook core_hook{};
    spa_hook registry_hook{};
    bool answered = false;
    bool refused = false;
    std::string refusal;

    {
        const LoopLock lock(loop);
        context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
        if (context != nullptr) {
            core = pw_context_connect(context, nullptr, 0);
        }
        if (core != nullptr) {
            pw_core_add_listener(core, &core_hook, &CORE_EVENTS, &walk);
            registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
        }
        walk.core = core;
        walk.registry = registry;
        if (registry != nullptr) {
            pw_registry_add_listener(registry, &registry_hook, &REGISTRY_EVENTS, &walk);
            // A round trip, so the wait ends when the daemon has finished reporting.
            walk.sync_seq = pw_core_sync(core, PW_ID_CORE, 0);
            timespec deadline{};
            pw_thread_loop_get_time(loop, &deadline,
                                    static_cast<int64_t>(timeout_ms) * 1000 * 1000);
            while (!walk.done) {
                if (pw_thread_loop_timed_wait_full(loop, &deadline) != 0) {
                    break;
                }
            }
            answered = walk.done && !walk.failed;
            // Copied under the loop lock; callbacks may still run after it drops.
            refused = walk.failed;
            refusal = walk.error_message;
        }
    }

    if (context == nullptr) {
        error = "cannot create a PipeWire context";
    } else if (core == nullptr) {
        error = "cannot reach a PipeWire daemon";
    } else if (registry == nullptr) {
        // A refusal, not an absence: do not report it as a timeout.
        error = "the PipeWire daemon would not open its registry";
    } else if (refused) {
        error = "the PipeWire daemon refused the registry walk: " + refusal;
    } else if (!answered) {
        error = "the PipeWire daemon did not finish listing its nodes within " +
                std::to_string(timeout_ms) + " ms";
    }

    {
        const LoopLock lock(loop);
        if (walk.metadata != nullptr) {
            spa_hook_remove(&walk.metadata_hook);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(walk.metadata));
        }
        if (registry != nullptr) {
            spa_hook_remove(&registry_hook);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
        }
        if (core != nullptr) {
            spa_hook_remove(&core_hook);
            pw_core_disconnect(core);
        }
        if (context != nullptr) {
            pw_context_destroy(context);
        }
    }
    pw_thread_loop_destroy(loop);

    if (!answered) {
        return false;
    }
    for (size_t i = 0; i < walk.nodes.size(); ++i) {
        walk.nodes[i].input_ports = static_cast<uint32_t>(std::count(
            walk.input_port_nodes.begin(), walk.input_port_nodes.end(), walk.node_ids[i]));
        walk.nodes[i].default_sink = walk.nodes[i].name == walk.default_sink;
    }
    out = std::move(walk.nodes);
    return true;
}

void PipeWireDriver::properties(const spa_dict* props) {
    const char* bus = props ? spa_dict_lookup(props, PW_KEY_DEVICE_BUS) : nullptr;
    usb = bus && std::strcmp(bus, "usb") == 0;
}

void PipeWireDriver::param(uint32_t key, const spa_pod* pod) {
    if (key == SPA_PARAM_Format) {
        spa_audio_info_raw format{};
        rate = pod && spa_format_audio_raw_parse(pod, &format) >= 0 ? format.rate : 0;
    } else if (key == SPA_PARAM_Latency) {
        spa_latency_info value{};
        if (!pod || spa_latency_parse(pod, &value) < 0) {
            latency = {};
        } else if (value.direction == SPA_DIRECTION_INPUT) {
            latency = value;
        }
    } else if (key == SPA_PARAM_ProcessLatency) {
        spa_process_latency_info process{};
        // Some ALSA drivers include ProcessLatency in both the live clock and the graph delay.
        zero_process_latency = pod && spa_process_latency_parse(pod, &process) >= 0 &&
                               process.quantum == 0 && process.rate == 0 && process.ns == 0;
    }
}

int64_t PipeWireDriver::nominal_frames(const pw_time& time, uint32_t stream_rate,
                                       int64_t monotonic_ns) const {
    // Other buses can include fixed hardware latency in min_rate (a full buffer on FireWire).
    if (!usb || id == PW_ID_ANY || clock.id != id || clock.flags != 0 ||
        !std::string_view(clock.name, sizeof(clock.name)).starts_with("api.alsa.p-")) {
        return 0;
    }
    if (rate == 0 || rate != stream_rate || time.rate.num != 1 || time.rate.denom != rate ||
        clock.rate.num != 1 || clock.rate.denom != rate) {
        return 0;
    }
    if (time.now <= 0 || clock.nsec != static_cast<uint64_t>(time.now) || monotonic_ns < time.now ||
        clock.duration == 0 || clock.duration > rate || clock.delay <= 0 || clock.delay > rate) {
        return 0;
    }
    const double age_s = static_cast<double>(monotonic_ns - time.now) / 1e9;
    if (age_s * rate >= clock.duration) {
        return 0;
    }

    // ALSA targets one quantum plus headroom.
    const int64_t headroom = latency.min_rate;
    if (!zero_process_latency || latency.min_quantum != 1 || latency.max_quantum != 1 ||
        latency.min_rate != latency.max_rate || latency.min_ns != 0 || latency.max_ns != 0 ||
        headroom < 0 || headroom > rate) {
        return 0;
    }
    return static_cast<int64_t>(clock.duration) + headroom;
}

class PipeWireRoute {
public:
    void watch(pw_stream* stream) {
        if (registry_ || closing_) {
            return;
        }
        stream_id_ = pw_stream_get_node_id(stream);
        if (stream_id_ == PW_ID_ANY) {
            return;
        }
        registry_ = pw_core_get_registry(pw_stream_get_core(stream), PW_VERSION_REGISTRY, 0);
        if (registry_) {
            static constexpr pw_registry_events events = [] {
                pw_registry_events e{};
                e.version = PW_VERSION_REGISTRY_EVENTS;
                e.global = global;
                e.global_remove = removed;
                return e;
            }();
            pw_registry_add_listener(registry_, &registry_hook_, &events, this);
        }
    }

    void disconnect() {
        closing_ = true;
        unbind();
        if (registry_) {
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
            registry_ = nullptr;
        }
    }

    void position(void* area, uint32_t size) {
        // PipeWire may unmap the previous area as soon as io_changed returns.
        lock();
        position_ = size >= sizeof(spa_io_position) ? static_cast<spa_io_position*>(area) : nullptr;
        timing_ = {};
        busy_.clear();
    }

    void clear() {
        lock();
        timing_ = {};
        startup_.clear();
        busy_.clear();
    }

    uint32_t report(const pw_time& time, uint32_t rate, uint32_t frames, int64_t entered_us,
                    int64_t monotonic_ns, bool more_queued, int64_t& finish_us) {
        if (busy_.test_and_set()) {
            finish_us =
                PipeWireTiming{}.finish_us(time, rate, frames, entered_us, monotonic_ns, {});
            return startup_.report_frames(frames, false, rate, {});
        }
        driver_.clock = position_ ? position_->clock : spa_io_clock{};
        const auto result = startup_.report_frames(frames, more_queued, rate, driver_);
        finish_us =
            timing_.finish_us(time, rate, frames, entered_us, monotonic_ns, driver_, result == 0);
        busy_.clear();
        return result;
    }

private:
    void lock() {
        // Only the main loop waits; process() falls back to the stream time.
        while (busy_.test_and_set()) {
            std::this_thread::yield();
        }
    }

    static void global(void* data, uint32_t id, uint32_t, const char* type, uint32_t,
                       const spa_dict* props) {
        auto& self = *static_cast<PipeWireRoute*>(data);
        if (!props || std::strcmp(type, PW_TYPE_INTERFACE_Link) != 0) {
            return;
        }
        const char* from = spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE);
        const char* to = spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE);
        if (from && to && std::strtoul(from, nullptr, 10) == self.stream_id_) {
            self.links_.emplace_back(id, std::strtoul(to, nullptr, 10));
            self.update();
        }
    }

    static void removed(void* data, uint32_t id) {
        auto& self = *static_cast<PipeWireRoute*>(data);
        if (std::erase_if(self.links_, [id](const auto& link) {
                return link.first == id || link.second == id;
            })) {
            self.update();
        }
    }

    void unbind() {
        lock();
        driver_ = {};
        timing_ = {};
        busy_.clear();
        if (node_) {
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(node_));
            node_ = nullptr;
        }
        peer_ = {};
    }

    void update() {
        // A requested target need not be the actual peer, and links can fan out.
        uint32_t peer = links_.empty() ? PW_ID_ANY : links_.front().second;
        for (const auto& link : links_) {
            if (link.second != peer) {
                peer = PW_ID_ANY;
                break;
            }
        }
        if (peer == peer_.id) {
            return;
        }
        unbind();
        if (peer == PW_ID_ANY) {
            return;
        }
        node_ = static_cast<pw_node*>(
            pw_registry_bind(registry_, peer, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
        if (node_) {
            peer_.id = peer;
            static constexpr pw_node_events events = [] {
                pw_node_events e{};
                e.version = PW_VERSION_NODE_EVENTS;
                e.info = info;
                e.param = param;
                return e;
            }();
            pw_node_add_listener(node_, &node_hook_, &events, this);
            uint32_t ids[]{SPA_PARAM_Format, SPA_PARAM_Latency, SPA_PARAM_ProcessLatency};
            pw_node_subscribe_params(node_, ids, 3);
        }
    }

    static void info(void* data, const pw_node_info* node) {
        if (node->change_mask & PW_NODE_CHANGE_MASK_PROPS) {
            auto& self = *static_cast<PipeWireRoute*>(data);
            self.peer_.properties(node->props);
            self.publish();
        }
    }

    static void param(void* data, int, uint32_t id, uint32_t, uint32_t, const spa_pod* pod) {
        auto& self = *static_cast<PipeWireRoute*>(data);
        self.peer_.param(id, pod);
        self.publish();
    }

    void publish() {
        lock();
        driver_ = peer_;
        busy_.clear();
    }

    std::atomic_flag busy_{};
    const spa_io_position* position_{nullptr};
    PipeWireDriver driver_{};
    PipeWireTiming timing_{};
    PipeWireStartup startup_{};
    pw_registry* registry_{nullptr};
    pw_node* node_{nullptr};
    spa_hook registry_hook_{};
    spa_hook node_hook_{};
    std::vector<std::pair<uint32_t, uint32_t>> links_;
    uint32_t stream_id_{PW_ID_ANY};
    PipeWireDriver peer_{};
    bool closing_{false};
};

int64_t PipeWireTiming::finish_us(const pw_time& time, uint32_t rate, size_t real_frames,
                                  int64_t entered_us, int64_t monotonic_ns,
                                  const PipeWireDriver& driver, bool priming) {
    const double rate_s = static_cast<double>(time.rate.num) / static_cast<double>(time.rate.denom);
    double ahead_s = static_cast<double>(time.delay) * rate_s;
    const auto nominal = driver.nominal_frames(time, rate, monotonic_ns);
    // Retain the priming cycle to reject batch spikes, unless it was itself short.
    if (nominal > 0 && (!priming || driver.clock.delay >= nominal)) {
        const auto& clock = driver.clock;
        const bool continuous = driver_id_ == driver.id && rate_ == rate && nominal_ == nominal &&
                                quantum_ == clock.duration && next_tick_ == time.ticks;
        // Batch devices advance the hardware pointer in steps, briefly overstating the queue.
        const auto live = continuous ? std::min({clock.delay, previous_, older_}) : clock.delay;
        older_ = continuous ? previous_ : clock.delay;
        previous_ = clock.delay;
        driver_id_ = driver.id;
        rate_ = rate;
        quantum_ = clock.duration;
        nominal_ = nominal;
        next_tick_ = time.ticks + quantum_;
        ahead_s += (live - nominal) * rate_s - static_cast<double>(monotonic_ns - time.now) / 1e9;
    } else {
        driver_id_ = PW_ID_ANY;
    }
    if (rate != 0) {
        ahead_s += static_cast<double>(time.queued + time.buffered + real_frames) /
                   static_cast<double>(rate);
    }
    return entered_us + static_cast<int64_t>(ahead_s * 1e6);
}

uint32_t PipeWireStartup::report_frames(uint32_t frames, bool more_queued, uint32_t rate,
                                        const PipeWireDriver& driver) {
    if (first_.load() && first_.exchange(false)) {
        pending_ = 0;
        const auto& clock = driver.clock;
        const auto priming =
            uint64_t{rate} * sendspin::PlayerRoleConfig::INITIAL_SYNC_PRIMING_MS / 1000;
        // The first ALSA cycle can predate both the settled queue and peer discovery.
        if (more_queued && (driver.usb || driver.id == PW_ID_ANY) && clock.rate.num == 1 &&
            clock.rate.denom == rate && clock.duration > 0 && clock.duration <= priming &&
            std::string_view(clock.name, sizeof(clock.name)).starts_with("api.alsa.p-")) {
            pending_ = frames;
            return 0;
        }
    }
    const auto total = frames_with_gap(pending_, frames);
    pending_ = 0;
    return total;
}

size_t pipewire_ring_frames(uint32_t rate, uint32_t buffer_ms) {
    const auto by_time = static_cast<size_t>((static_cast<uint64_t>(rate) * buffer_ms) / 1000);
    return std::max(by_time, MIN_RING_FRAMES);
}

PipeWireQuantumFit pipewire_quantum_fit(size_t ring_frames, uint32_t quantum, uint32_t rate) {
    PipeWireQuantumFit fit;
    if (quantum == 0 || rate == 0) {
        // Nothing has run a cycle yet, so there is no quantum to measure against.
        return fit;
    }
    const size_t floor_frames = static_cast<size_t>(quantum) * RING_QUANTUM_MULTIPLE;
    fit.starves = ring_frames < quantum;
    fit.tight = !fit.starves && ring_frames < floor_frames;
    // Rounded up, so the figure passes the check when passed back as --buffer-ms.
    fit.recommended_buffer_ms =
        static_cast<uint32_t>(((static_cast<uint64_t>(floor_frames) * 1000) + rate - 1) / rate);
    return fit;
}

PipeWireGuard::PipeWireGuard() {
    pw_init(nullptr, nullptr);
    // Silence libpipewire's own stderr logger except at debug.
    pw_log_set_level(sendspin::SendspinClient::get_log_level() >= sendspin::LogLevel::DEBUG
                         ? SPA_LOG_LEVEL_DEBUG
                         : SPA_LOG_LEVEL_NONE);
}

PipeWireGuard::~PipeWireGuard() {
    pw_deinit();
}

PipeWireSink::PipeWireSink(std::string device, uint32_t buffer_ms, std::vector<Speaker> channel_map)
    : device_(std::move(device)), buffer_ms_(buffer_ms), channel_map_(std::move(channel_map)) {
    std::vector<PipeWireNode> nodes;
    std::string error;
    if (!pipewire_list_nodes({"Audio/Sink"}, nodes, error)) {
        return;
    }
    // The node a stream lands on: the one -o named, else the session manager's default sink.
    const auto target = std::find_if(nodes.begin(), nodes.end(), [this](const PipeWireNode& n) {
        return this->device_.empty() ? n.default_sink : n.name == this->device_;
    });
    if (target != nodes.end()) {
        this->multichannel_ = multichannel_counts(target->input_ports, this->channel_map_);
    }
}

PipeWireSink::~PipeWireSink() {
    // A sink destroyed without stop() must still release its stream before pw_ goes.
    this->stopping_.store(true);
    this->space_available_.notify_all();

    const std::lock_guard<std::mutex> lock(this->mutex_);
    this->close_stream_();
    this->stop_loop_();
}

std::string PipeWireSink::name() const {
    return this->device_.empty() ? "pipewire" : "pipewire:" + this->device_;
}

SinkCapabilities PipeWireSink::capabilities() const {
    SinkCapabilities caps = SinkCapabilities::permissive();
    // The server converts rate and depth at any channel count.
    for (const uint8_t count : this->multichannel_) {
        caps.multichannel.push_back({count, caps.rates, caps.bit_depths});
    }
    return caps;
}

bool PipeWireSink::probe(const std::string& device, std::string& error) {
    const PipeWireGuard guard;

    std::vector<PipeWireNode> nodes;
    if (!pipewire_list_nodes({"Audio/Sink"}, nodes, error)) {
        error += " -- run with -l to see what this host has, or -o alsa:pipewire to reach the same "
                 "graph through ALSA's plugin PCM";
        return false;
    }
    if (device.empty()) {
        return true;
    }

    const bool found = std::any_of(nodes.begin(), nodes.end(),
                                   [&device](const PipeWireNode& n) { return n.name == device; });
    if (!found) {
        error = "-o pipewire:" + device +
                ": this graph has no audio sink node by that name -- run with -l to list them";
        return false;
    }
    return true;
}

void PipeWireSink::list_devices(std::FILE* out) {
    const PipeWireGuard guard;

    std::vector<PipeWireNode> nodes;
    std::string error;
    if (!pipewire_list_nodes({"Audio/Sink"}, nodes, error)) {
        std::fprintf(out, "  (%s)\n", error.c_str());
        return;
    }
    if (nodes.empty()) {
        std::fprintf(out, "  (this graph has no audio sink nodes)\n");
        return;
    }

    for (const PipeWireNode& node : nodes) {
        std::fprintf(out, "  %s\n", node.name.c_str());
        if (!node.description.empty()) {
            std::fprintf(out, "      %s\n", node.description.c_str());
        }
    }

    std::fprintf(out, "\n  Every node above accepts all of:\n");
    print_sink_capabilities(out, SinkCapabilities::permissive(), PROBE_FORMAT_NAMES);
}

bool PipeWireSink::configure(uint32_t sample_rate, uint8_t channels, uint8_t bits_per_sample) {
    const std::lock_guard<std::mutex> lock(this->mutex_);

    if (this->stopping_.load()) {
        cli_log(LogLevel::DEBUG, "pipewire: ignoring a stream start during shutdown");
        return false;
    }

    // Before anything can fail: recovery reopens at this format.
    this->last_format_ = {sample_rate, channels, bits_per_sample};
    // A new stream starts the producer from zero buffered frames, so an outage gap left over from
    // the last one is owed to nobody, on either side of the handoff. Here rather than beside
    // reset(), which a failed open skips.
    this->recovery_.forget_discarded_frames();
    this->gap_handoff_.forget();

    this->close_stream_();
    if (!this->open_stream_(sample_rate, channels, bits_per_sample, PIPEWIRE_STREAM_TIMEOUT_MS)) {
        this->failed_.store(true);
        return false;
    }
    // Refill the recovery budget only once a stream is really running.
    this->recovery_.reset();
    return true;
}

size_t PipeWireSink::write(const uint8_t* data, size_t length, uint32_t timeout_ms) {
    if (data == nullptr || length == 0) {
        return 0;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::unique_lock<std::mutex> lock(this->mutex_);

    if (!this->stream_alive_() && !this->reopen_in_place_()) {
        // Discard rather than return 0 forever, which would spin the sync task.
        if (!this->failed_.exchange(true)) {
            cli_log(LogLevel::ERROR,
                    "pipewire: '%s' is not playing -- discarding audio until a stream "
                    "reconfigures it",
                    this->name().c_str());
        }
        // Frame-aligned via last_format_, since close_stream_() zeroed bytes_per_frame_.
        const size_t frame = (this->bytes_per_frame_ != 0)
                                 ? this->bytes_per_frame_
                                 : static_cast<size_t>(this->last_format_.channels) *
                                       (static_cast<size_t>(this->last_format_.bit_depth) / 8U);
        const size_t consumed = (frame == 0) ? length : length - (length % frame);
        if (frame != 0) {
            this->recovery_.discard_frames(static_cast<uint32_t>(consumed / frame));
        }
        return consumed;
    }

    const size_t bytes_per_frame = this->bytes_per_frame_;
    const uint64_t generation = this->stream_generation_;
    const size_t usable = length - (length % bytes_per_frame);
    if (usable == 0) {
        return 0;
    }
    const size_t frames_total = usable / bytes_per_frame;

    // Scale the whole buffer up front; commit the ramp only by frames pushed.
    const uint64_t start = this->current_multiplier_;
    const uint64_t target = this->target_multiplier_.load(std::memory_order_relaxed);
    const uint8_t* src = this->stage_(data, frames_total, start, target);

    if (this->paused_) {
        // A clear() still pending in the ring drops what lands before the first process().
        const LoopLock loop_lock(this->loop_);
        pw_stream_set_active(this->stream_, true);
        this->paused_ = false;
    }

    // The stream is alive, so an outage's gap can go to the process callback: it has the
    // timestamp to retire the gap against, and this thread does not.
    this->gap_handoff_.add(this->recovery_.take_discarded_frames());

    size_t done = 0;
    while (done < usable) {
        if (this->stopping_.load()) {
            break;
        }

        const size_t remaining = usable - done;
        size_t room = this->ring_.free_space();
        if (room < remaining) {
            // Whole frames only: process() counts frames by integer division.
            room -= room % bytes_per_frame;
        }
        if (room > 0) {
            const size_t written = this->ring_.write(src + done, std::min(remaining, room));
            if (written == 0) {
                break;  // the ring reported room and then took none; nothing to gain by spinning
            }
            done += written;
            continue;
        }

        if (!this->space_available_.wait_until(lock, deadline, [this, bytes_per_frame, generation] {
                return this->ring_.free_space() >= bytes_per_frame || this->stopping_.load() ||
                       this->stream_ == nullptr || this->stream_generation_ != generation;
            })) {
            break;  // out of time; the caller gets a short write and comes back
        }
        if (this->stream_ == nullptr || this->stream_generation_ != generation) {
            // The stream changed while unlocked; report only what landed.
            break;
        }
    }

    this->current_multiplier_ =
        ramped_gain(start, target, this->ramp_step_, done / bytes_per_frame);
    return done;
}

void PipeWireSink::clear() {
    const std::lock_guard<std::mutex> lock(this->mutex_);

    // A flush ends a parked write()'s stream.
    ++this->stream_generation_;
    this->space_available_.notify_all();

    // The player zeroes its buffered-frame count with a flush, so the gap is owed to nobody. Not
    // reset(): the recovery budget is configure()'s to refill. A callback that has already taken
    // the gap may still report it after this -- the same window request_clear() leaves for frames
    // already read, and not worth a lock on the realtime path.
    this->recovery_.forget_discarded_frames();
    this->gap_handoff_.forget();

    // Do not snap current_multiplier_: process() keeps running through a flush.

    if (this->stream_alive_()) {
        // The consumer owns the read position, so it drains on its next read.
        this->ring_.request_clear();
        const LoopLock loop_lock(this->loop_);
        if (pw_stream_set_active(this->stream_, false) == 0) {
            this->route_->clear();
            this->paused_ = true;
        }
        return;
    }
    // No consumer running, so drop now rather than leave a clear pending for the next stream.
    this->ring_.drop();
}

void PipeWireSink::stop() {
    // Before the mutex, so a blocked write() bails out.
    this->stopping_.store(true);
    this->space_available_.notify_all();

    const std::lock_guard<std::mutex> lock(this->mutex_);
    // First, so a write() after shutdown attempts nothing.
    this->last_format_ = {};
    const bool was_open = this->stream_ != nullptr;
    // Always both: a failed configure() can leave the loop thread running.
    this->close_stream_();
    this->stop_loop_();
    if (was_open) {
        cli_log(LogLevel::INFO, "pipewire: '%s' closed", this->name().c_str());
    }
}

void PipeWireSink::poll(int64_t now_ms) {
    // Logged here, not in process(), which must not format on the realtime thread.
    const uint32_t quantum = this->quantum_frames_.load(std::memory_order_relaxed);
    if (quantum != 0 && !this->quantum_logged_.exchange(true, std::memory_order_relaxed)) {
        const std::lock_guard<std::mutex> lock(this->mutex_);
        if (this->rate_ != 0) {
            // The built size: free_space() + available() can understate a ring being consumed.
            const size_t ring_frames = pipewire_ring_frames(this->rate_, this->buffer_ms_);
            const PipeWireQuantumFit fit = pipewire_quantum_fit(ring_frames, quantum, this->rate_);
            if (fit.starves) {
                // The requested node latency was overridden; every cycle will zero-fill.
                cli_log(LogLevel::WARN,
                        "pipewire: '%s' will underrun on every cycle -- the graph is running "
                        "%u-frame quanta and --buffer-ms %u is only a %zu-frame ring; pass "
                        "--buffer-ms %u or more",
                        this->name().c_str(), quantum, this->buffer_ms_, ring_frames,
                        fit.recommended_buffer_ms);
            } else {
                cli_log(
                    LogLevel::DEBUG,
                    "pipewire: the graph is running %u-frame quanta; --buffer-ms %u is a "
                    "%zu-frame ring%s",
                    quantum, this->buffer_ms_, ring_frames,
                    fit.tight ? " -- under three quanta, so it may starve on a busy graph" : "");
            }
        }
    }

    // Unlocked fast path: nothing to do on almost every tick.
    if (!this->recovery_.pending() || this->stopping_.load()) {
        return;
    }

    const std::lock_guard<std::mutex> lock(this->mutex_);
    if (this->last_format_.sample_rate == 0) {
        return;  // nothing was ever configured, so there is nothing to reopen at
    }
    if (!this->recovery_.rescan_due(now_ms)) {
        return;
    }

    const StreamFormat format = this->last_format_;
    this->discard_ring_tail_();
    this->close_stream_();
    // Rebuild the loop too: a restarted daemon took the old connection with it.
    this->stop_loop_();

    if (!this->open_stream_(format.sample_rate, format.channels, format.bit_depth,
                            PIPEWIRE_RECOVERY_TIMEOUT_MS)) {
        // Failure buys another attempt after a longer delay.
        this->recovery_.rescan_done(false);
        // Quiet while attempts remain, loud once the budget is gone.
        const bool retrying = this->recovery_.pending();
        cli_log(retrying ? LogLevel::DEBUG : LogLevel::WARN, "pipewire: '%s' is not back%s",
                this->name().c_str(),
                retrying ? " -- trying again shortly" : " -- discarding until the next stream");
        return;
    }
    if (this->stopping_.load()) {
        // stop() can land during the reconnect above; release the stream now.
        this->recovery_.rescan_abandoned();  // shutting down; there is nothing left to retry for
        this->close_stream_();
        this->stop_loop_();
        return;
    }
    this->recovery_.rescan_done(true);
    cli_log(LogLevel::INFO, "pipewire: '%s' is back after reconnecting to the graph",
            this->name().c_str());
}

void PipeWireSink::set_volume(uint8_t volume) {
    this->volume_.store(volume > 100 ? 100 : volume);
    this->update_target_multiplier_();
    cli_log(LogLevel::DEBUG, "pipewire: volume now %u", this->volume_.load());
}

void PipeWireSink::set_muted(bool muted) {
    this->muted_.store(muted);
    this->update_target_multiplier_();
    cli_log(LogLevel::DEBUG, "pipewire: %s", muted ? "muted" : "unmuted");
}

void PipeWireSink::stream_state_cb(void* userdata, enum pw_stream_state /*old*/,
                                   enum pw_stream_state state, const char* error) {
    auto* self = static_cast<PipeWireSink*>(userdata);
    self->stream_state_.store(static_cast<int>(state));
    if (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING) {
        self->route_->watch(self->stream_);
    }
    if (state == PW_STREAM_STATE_ERROR) {
        cli_log(LogLevel::WARN, "pipewire: '%s' failed: %s", self->name().c_str(),
                (error != nullptr) ? error : "(no reason given)");
    }
    if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
        // Recorded only; write() notices and spends the attempt.
        self->stream_failed_.store(true);
        self->space_available_.notify_all();
    }
    if (self->loop_ != nullptr) {
        pw_thread_loop_signal(self->loop_, false);
    }
}

void PipeWireSink::stream_process_cb(void* userdata) {
    auto* self = static_cast<PipeWireSink*>(userdata);
    const int64_t entered_us = SendspinClient::now_us();
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t monotonic_ns = static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;

    // Safe unlocked: pw_stream_disconnect() waits for this callback to return.
    pw_buffer* buffer = pw_stream_dequeue_buffer(self->stream_);
    if (buffer == nullptr) {
        return;  // the graph has nothing for us this cycle
    }
    spa_data& data = buffer->buffer->datas[0];
    auto* dest = static_cast<uint8_t*>(data.data);
    const size_t stride = self->bytes_per_frame_;
    if (dest == nullptr || stride == 0) {
        pw_stream_queue_buffer(self->stream_, buffer);
        return;
    }

    size_t frames = data.maxsize / stride;
    if (buffer->requested != 0) {
        frames = std::min<size_t>(frames, buffer->requested);
    }
    const size_t bytes = frames * stride;
    const size_t real_bytes = self->ring_.read(dest, bytes);

    // Read before queueing: `delay` is when this buffer's first frame will play.
    pw_time time{};
    int64_t finish_us = 0;
    uint32_t report_frames = 0;
    if (real_bytes > 0 && self->on_frames_played &&
        pw_stream_get_time_n(self->stream_, &time, sizeof(time)) == 0 && time.rate.denom != 0) {
        const auto real_frames = static_cast<uint32_t>(real_bytes / stride);
        report_frames =
            self->route_->report(time, self->rate_, real_frames, entered_us, monotonic_ns,
                                 self->ring_.available() >= stride, finish_us);
        if (report_frames != 0) {
            report_frames = frames_with_gap(self->gap_handoff_.take(), report_frames);
        }
    }

    data.chunk->offset = 0;
    data.chunk->stride = static_cast<int32_t>(stride);
    data.chunk->size = static_cast<uint32_t>(bytes);
    // In frames: pw_time::queued sums this field and the maths above reads frames.
    buffer->size = frames;
    pw_stream_queue_buffer(self->stream_, buffer);

    self->quantum_frames_.store(static_cast<uint32_t>(frames), std::memory_order_relaxed);

    // Notified without the mutex; a missed wakeup costs at most one quantum.
    self->space_available_.notify_one();

    // The gap rides on this report rather than its own: the player sums the frames of reports it
    // has not read yet but keeps only the last timestamp.
    if (report_frames != 0) {
        self->on_frames_played(report_frames, finish_us);
    }
}

bool PipeWireSink::start_loop_() {
    if (this->loop_ != nullptr) {
        return true;
    }
    this->loop_ = pw_thread_loop_new("sendspin-pw", nullptr);
    if (this->loop_ == nullptr) {
        cli_log(LogLevel::ERROR, "pipewire: cannot create a loop");
        return false;
    }
    if (pw_thread_loop_start(this->loop_) < 0) {
        cli_log(LogLevel::ERROR, "pipewire: cannot start the loop thread");
        pw_thread_loop_destroy(this->loop_);
        this->loop_ = nullptr;
        return false;
    }
    return true;
}

void PipeWireSink::stop_loop_() {
    if (this->loop_ == nullptr) {
        return;
    }
    pw_thread_loop_destroy(this->loop_);
    this->loop_ = nullptr;
}

bool PipeWireSink::open_stream_(uint32_t sample_rate, uint8_t channels, uint8_t bits_per_sample,
                                int timeout_ms) {
    spa_audio_format format = SPA_AUDIO_FORMAT_UNKNOWN;
    if (!spa_format_for(bits_per_sample, format)) {
        cli_log(LogLevel::ERROR, "pipewire: unsupported bit depth %u", bits_per_sample);
        return false;
    }
    if (channels == 0 || sample_rate == 0) {
        cli_log(LogLevel::ERROR, "pipewire: refusing stream with %u ch at %u Hz", channels,
                sample_rate);
        return false;
    }
    if (!this->start_loop_()) {
        return false;
    }

    // Format fields and generation change before connecting, while process() cannot run.
    ++this->stream_generation_;
    this->rate_ = sample_rate;
    this->channels_ = channels;
    this->bits_ = bits_per_sample;
    this->bytes_per_frame_ =
        static_cast<size_t>(channels) * (static_cast<size_t>(bits_per_sample) / 8U);
    this->ramp_step_ = volume_ramp_step(sample_rate);
    // Open at the target gain, never ramping up to a restored volume.
    this->current_multiplier_ = this->target_multiplier_.load(std::memory_order_relaxed);
    this->ring_.reset(this->ring_capacity_());
    this->stream_failed_.store(false);
    this->stream_state_.store(PW_STREAM_STATE_UNCONNECTED);
    this->quantum_frames_.store(0, std::memory_order_relaxed);
    this->quantum_logged_.store(false, std::memory_order_relaxed);

    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_APP_NAME, PIPEWIRE_APP_NAME, PW_KEY_NODE_NAME, PIPEWIRE_APP_NAME, nullptr);
    if (props == nullptr) {
        cli_log(LogLevel::ERROR, "pipewire: cannot describe the stream to the graph");
        return false;
    }
    if (!this->device_.empty()) {
        // The daemon resolves the node, so one appearing later needs no rescan.
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, this->device_.c_str());
    }
    // Ask for a quantum of a third of the ring, so RING_QUANTUM_MULTIPLE quanta fit.
    const std::string latency = std::to_string(pipewire_ring_frames(sample_rate, this->buffer_ms_) /
                                               RING_QUANTUM_MULTIPLE) +
                                "/" + std::to_string(sample_rate);
    pw_properties_set(props, PW_KEY_NODE_LATENCY, latency.c_str());

    uint8_t pod_storage[1024];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage, sizeof(pod_storage));
    spa_audio_info_raw info{};
    info.format = format;
    info.rate = sample_rate;
    info.channels = channels;
    this->channel_order_.clear();
    if (this->channel_map_.size() == channels) {
        // Without positions the graph pairs channels by index, and stage_() does the placing.
        channel_order(this->channel_map_, this->channel_order_);
        info.flags = SPA_AUDIO_FLAG_UNPOSITIONED;
    } else if (channels == 1) {
        info.position[0] = SPA_AUDIO_CHANNEL_MONO;
    } else if (channels == 2) {
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
    } else {
        // 5.1 and 7.1 carry named positions, which the graph pairs with the node's own.
        const std::span<const Speaker> layout = stream_layout(channels);
        for (size_t i = 0; i < layout.size(); ++i) {
            info.position[i] = SPEAKER_POSITIONS[static_cast<size_t>(layout[i])];
        }
    }
    const spa_pod* params[1];
    params[0] = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info);

    // Static: pw_stream_new_simple() keeps the pointer. Zeroed then assigned, as above.
    static constexpr pw_stream_events events = [] {
        pw_stream_events table{};
        table.version = PW_VERSION_STREAM_EVENTS;
        table.state_changed = &PipeWireSink::stream_state_cb;
        table.io_changed = [](void* data, uint32_t id, void* area, uint32_t size) {
            if (id == SPA_IO_Position) {
                static_cast<PipeWireSink*>(data)->route_->position(area, size);
            }
        };
        table.process = &PipeWireSink::stream_process_cb;
        return table;
    }();

    {
        const LoopLock lock(this->loop_);
        this->route_ = std::make_unique<PipeWireRoute>();
        this->stream_ = pw_stream_new_simple(pw_thread_loop_get_loop(this->loop_),
                                             PIPEWIRE_APP_NAME, props, &events, this);
        if (this->stream_ == nullptr) {
            // pw_stream_new_simple() consumes props even on failure.
            cli_log(LogLevel::ERROR, "pipewire: cannot create a stream");
            return false;
        }
        const auto flags = static_cast<pw_stream_flags>(
            PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS);
        const int err =
            pw_stream_connect(this->stream_, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1);
        if (err < 0) {
            cli_log(LogLevel::ERROR, "pipewire: cannot play on '%s': %s", this->name().c_str(),
                    spa_strerror(err));
            this->route_->disconnect();
            pw_stream_destroy(this->stream_);
            this->stream_ = nullptr;
            return false;
        }

        // Wait on a deadline for the graph to accept the stream; PAUSED counts.
        timespec deadline{};
        pw_thread_loop_get_time(this->loop_, &deadline,
                                static_cast<int64_t>(timeout_ms) * 1000 * 1000);
        while (true) {
            const auto state = static_cast<pw_stream_state>(this->stream_state_.load());
            if (state == PW_STREAM_STATE_STREAMING || state == PW_STREAM_STATE_PAUSED ||
                state == PW_STREAM_STATE_ERROR) {
                break;
            }
            if (pw_thread_loop_timed_wait_full(this->loop_, &deadline) != 0) {
                break;
            }
        }
    }

    const auto state = static_cast<pw_stream_state>(this->stream_state_.load());
    if (state != PW_STREAM_STATE_STREAMING && state != PW_STREAM_STATE_PAUSED) {
        cli_log(LogLevel::ERROR, "pipewire: '%s' would not start at %u Hz, %u ch, %u-bit",
                this->name().c_str(), sample_rate, channels, bits_per_sample);
        this->close_stream_();
        return false;
    }

    this->failed_.store(false);
    cli_log(LogLevel::INFO,
            "pipewire: '%s' open at %u Hz, %u ch, %u-bit (%zu bytes/frame, %zu-byte ring)",
            this->name().c_str(), sample_rate, channels, bits_per_sample, this->bytes_per_frame_,
            this->ring_.free_space() + 1);
    return true;
}

void PipeWireSink::close_stream_() {
    if (this->stream_ != nullptr) {
        {
            const LoopLock lock(this->loop_);
            // Disconnect before destroy, under the loop lock: disconnect waits out process().
            this->route_->disconnect();
            pw_stream_disconnect(this->stream_);
            pw_stream_destroy(this->stream_);
        }
        this->stream_ = nullptr;
        this->route_.reset();
    }

    ++this->stream_generation_;
    this->paused_ = false;
    this->rate_ = 0;
    this->channels_ = 0;
    this->bits_ = 0;
    this->bytes_per_frame_ = 0;
    this->ramp_step_ = 0;
    this->ring_.reset(0);
    this->stream_failed_.store(false);
    this->stream_state_.store(PW_STREAM_STATE_UNCONNECTED);
    // Wake a write() parked on the old stream.
    this->space_available_.notify_all();
    // Never clear stopping_ here: a mid-stream configure() would un-latch a shutdown.
}

bool PipeWireSink::reopen_in_place_() {
    if (this->stopping_.load() || this->last_format_.sample_rate == 0) {
        return false;
    }
    if (!this->recovery_.reopen_due()) {
        return false;
    }

    const StreamFormat format = this->last_format_;
    this->discard_ring_tail_();
    this->close_stream_();
    // Keep the loop: this cheap attempt recovers a node lost while the daemon stayed up.
    if (!this->open_stream_(format.sample_rate, format.channels, format.bit_depth,
                            PIPEWIRE_RECOVERY_TIMEOUT_MS)) {
        this->recovery_.reopen_done(false);  // open_stream_() has already said why, once
        return false;
    }
    this->recovery_.reopen_done(true);

    if (this->stopping_.load()) {
        // stop() can land during the open above.
        this->close_stream_();
        return false;
    }
    cli_log(LogLevel::INFO, "pipewire: '%s' recovered without waiting for the next stream",
            this->name().c_str());
    return true;
}

void PipeWireSink::discard_ring_tail_() {
    if (this->bytes_per_frame_ == 0) {
        return;  // no stream, so close_stream_() has already emptied the ring
    }
    this->recovery_.discard_frames(
        static_cast<uint32_t>(this->ring_.available() / this->bytes_per_frame_));
}

bool PipeWireSink::stream_alive_() const {
    return this->stream_ != nullptr && this->bytes_per_frame_ != 0 && !this->stream_failed_.load();
}

size_t PipeWireSink::ring_capacity_() const {
    const auto frames_by_time =
        static_cast<size_t>((static_cast<int64_t>(this->rate_) * this->buffer_ms_) / 1000);
    const size_t frames = pipewire_ring_frames(this->rate_, this->buffer_ms_);
    if (frames > frames_by_time) {
        // Name the floor that overrode --buffer-ms.
        cli_log(LogLevel::DEBUG,
                "pipewire: --buffer-ms %u is %zu frames at %u Hz, below the minimum-ring floor of "
                "%zu frames -- using the floor",
                this->buffer_ms_, frames_by_time, this->rate_, frames);
    }
    // The spare byte the ring keeps to tell full from empty, so `frames` really do fit.
    return (frames * this->bytes_per_frame_) + 1;
}

const uint8_t* PipeWireSink::stage_(const uint8_t* data, size_t frames, uint64_t start,
                                    uint64_t target) {
    const bool reordering = !this->channel_order_.empty();
    if (start == target && target == Q32_ONE && !reordering) {
        return data;  // unity, and staying there: the ring can take the caller's bytes as they are
    }
    const size_t bytes = frames * this->bytes_per_frame_;
    this->scratch_.assign(data, data + bytes);
    apply_volume_ramp(this->scratch_.data(), bytes, this->bits_ / 8U, this->channels_, start,
                      target, this->ramp_step_);
    if (reordering) {
        reorder_channels(this->scratch_.data(), frames, this->bits_ / 8U, this->channel_order_);
    }
    return this->scratch_.data();
}

void PipeWireSink::update_target_multiplier_() {
    this->target_multiplier_.store(q32_gain_for(this->volume_.load(), this->muted_.load()),
                                   std::memory_order_relaxed);
}

}  // namespace sendspin_cli
