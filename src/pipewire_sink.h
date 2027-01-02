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

/// AudioSink over libpipewire, with graph-reported playout delay as the sync feedback.

#pragma once

#include "audio_sink.h"
#include "pcm_ring.h"
#include "pcm_volume.h"
#include "sink_recovery.h"

#include <pipewire/pipewire.h>
#include <spa/node/io.h>
#include <spa/param/latency-utils.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sendspin_cli {

/// Bound on the registry walk, in seconds.
inline constexpr int PIPEWIRE_TIMEOUT_S = 3;

/// Bound on waiting for the graph to accept a stream.
inline constexpr int PIPEWIRE_STREAM_TIMEOUT_MS = PIPEWIRE_TIMEOUT_S * 1000;

/// Shorter bound for recovery waits, which run on the main loop or inside a write().
inline constexpr int PIPEWIRE_RECOVERY_TIMEOUT_MS = 500;

/// Floor on the ring, in quanta: process() takes a whole quantum per cycle.
inline constexpr size_t RING_QUANTUM_MULTIPLE = 3;

/// Absolute floor on the ring, for a stream whose quantum is not known yet.
inline constexpr size_t MIN_RING_FRAMES = 1024;

/// Frames the ring holds for `buffer_ms` at `rate`, at least MIN_RING_FRAMES.
size_t pipewire_ring_frames(uint32_t rate, uint32_t buffer_ms);

/// What a ring of `ring_frames` is worth to a graph running `quantum`-frame cycles.
struct PipeWireQuantumFit {
    /// The ring cannot hold one quantum, so every cycle zero-fills.
    bool starves{false};
    /// Fewer than RING_QUANTUM_MULTIPLE quanta, so a busy graph can outrun the writer.
    bool tight{false};
    /// --buffer-ms that would hold RING_QUANTUM_MULTIPLE quanta; 0 when unknown.
    uint32_t recommended_buffer_ms{0};
};

/// Measures the ring against the graph's quantum; a zero `quantum` or `rate` reports no fault.
PipeWireQuantumFit pipewire_quantum_fit(size_t ring_frames, uint32_t quantum, uint32_t rate);

/// One direct playback peer and the graph clock sampled by process().
struct PipeWireDriver {
    uint32_t id{PW_ID_ANY};
    uint32_t rate{0};
    spa_latency_info latency{};
    spa_process_latency_info process{};
    bool process_known{false};
    bool usb{false};
    spa_io_clock clock{};

    void properties(const spa_dict* props);
    void param(uint32_t key, const spa_pod* pod);
    int64_t nominal_frames(const pw_time& time, uint32_t stream_rate, int64_t monotonic_ns) const;
};

class PipeWireTiming {
public:
    /// Client time of the last real frame, excluding zero-fill and previously discarded frames.
    int64_t finish_us(const pw_time& time, uint32_t rate, size_t real_frames, int64_t entered_us,
                      int64_t monotonic_ns, const PipeWireDriver& driver, bool priming = false);

private:
    uint32_t driver_id_{PW_ID_ANY};
    uint32_t rate_{0};
    uint64_t quantum_{0};
    uint64_t next_tick_{0};
    int64_t nominal_{0};
    int64_t previous_{0};
    int64_t older_{0};
};

class PipeWireStartup {
public:
    /// Coalesce the first two reports only when the next buffer already has audio.
    uint32_t report_frames(uint32_t frames, bool more_queued, uint32_t rate,
                           const PipeWireDriver& driver);
    void clear() {
        first_.store(true);
    }

private:
    std::atomic<bool> first_{true};
    uint32_t pending_{0};  // Process thread only.
};

class PipeWireRoute;

/// Holds one reference-counted pw_init()/pw_deinit() pair.
/// Construct and destroy on the main loop thread only.
class PipeWireGuard {
public:
    PipeWireGuard();
    ~PipeWireGuard();

    PipeWireGuard(const PipeWireGuard&) = delete;
    PipeWireGuard& operator=(const PipeWireGuard&) = delete;
};

/// Holds the thread-loop lock for a scope; it does not hold off the realtime data thread.
class LoopLock {
public:
    explicit LoopLock(pw_thread_loop* loop) : loop_(loop) {
        pw_thread_loop_lock(this->loop_);
    }
    ~LoopLock() {
        pw_thread_loop_unlock(this->loop_);
    }

    LoopLock(const LoopLock&) = delete;
    LoopLock& operator=(const LoopLock&) = delete;

private:
    pw_thread_loop* loop_;
};

/// One audio node as the graph describes it.
struct PipeWireNode {
    std::string name;
    std::string description;
    std::string media_class;
    uint32_t input_ports{0};   ///< a sink has one per channel it plays
    bool default_sink{false};  ///< where the session manager sends a stream that names no node
};

/// Walks the daemon's registry once on a private loop for nodes of any of `media_classes`.
/// Needs a live PipeWireGuard.
/// @param timeout_ms PIPEWIRE_RECOVERY_TIMEOUT_MS on paths a stop must not wait behind.
bool pipewire_list_nodes(std::initializer_list<const char*> media_classes,
                         std::vector<PipeWireNode>& out, std::string& error,
                         int timeout_ms = PIPEWIRE_TIMEOUT_S * 1000);

/// An AudioSink that plays through a PipeWire graph; `-o pipewire:` a node name or empty.
/// process() reads the ring and format fields unlocked: change them only while disconnected.
/// Lock order is mutex_ then the thread-loop lock; no PipeWire callback takes mutex_.
class PipeWireSink final : public AudioSink {
public:
    /// @param device Node name, or empty for the graph's default.
    /// @param buffer_ms Requested ring size; the graph's quantum is the floor.
    /// @param channel_map --channel-map's speaker per node channel; empty lets the graph place.
    PipeWireSink(std::string device, uint32_t buffer_ms, std::vector<Speaker> channel_map = {});
    ~PipeWireSink() override;

    std::string name() const override;
    bool configure(uint32_t sample_rate, uint8_t channels, uint8_t bits_per_sample) override;
    size_t write(const uint8_t* data, size_t length, uint32_t timeout_ms) override;
    void clear() override;
    void stop() override;
    void set_volume(uint8_t volume) override;
    void set_muted(bool muted) override;

    /// Logs the graph's quantum once per stream and makes the delayed reconnect when one is due.
    void poll(int64_t now_ms) override;

    /// The whole ladder, which the graph converts; 5.1 and 7.1 as far as the node has channels.
    SinkCapabilities capabilities() const override;

    /// Checks that a daemon is reachable and has the named node.
    static bool probe(const std::string& device, std::string& error);

    /// Prints this graph's audio sink nodes.
    static void list_devices(std::FILE* out);

private:
    static void stream_state_cb(void* userdata, enum pw_stream_state old,
                                enum pw_stream_state state, const char* error);
    static void stream_process_cb(void* userdata);

    /// Connects a stream for a format. Caller holds mutex_ and has closed any previous stream.
    /// @param timeout_ms How long to wait for the graph to accept it.
    bool open_stream_(uint32_t sample_rate, uint8_t channels, uint8_t bits_per_sample,
                      int timeout_ms);
    /// Disconnects and destroys the stream and forgets the format. Caller holds mutex_.
    /// Must not touch stopping_; see stop().
    void close_stream_();
    /// Brings up the thread loop this sink's stream runs on. Caller holds mutex_.
    bool start_loop_();
    /// Stops and frees the thread loop, after any stream on it has gone. Caller holds mutex_.
    void stop_loop_();
    /// The one in-place reconnect a dead stream gets, from write(). Caller holds mutex_.
    /// @return true if a stream is running again.
    bool reopen_in_place_();
    /// Adds the frames still in the ring to the outage gap: the player has counted them, and the
    /// lost stream recovery is about to close will never report them. Only for those closes --
    /// stop(), configure() and clear() end the stream the gap belonged to. Caller holds mutex_.
    void discard_ring_tail_();
    /// True while the stream is connected and the graph is still driving it. Caller holds mutex_.
    bool stream_alive_() const;
    /// Ring size in bytes. Caller holds mutex_ and the format fields are set.
    size_t ring_capacity_() const;
    /// Scales `frames` of `data` along a ramp, without advancing it, and reorders a mapped stream.
    /// @return scratch_ when anything changed, else `data`. Caller holds mutex_.
    const uint8_t* stage_(const uint8_t* data, size_t frames, uint64_t start, uint64_t target);
    void update_target_multiplier_();

    /// Declared first so it is destroyed last, after the stream and its loop.
    PipeWireGuard pw_;

    /// The node as -o spelled it, empty for the graph's default.
    std::string device_;
    /// Ring size to aim for, in milliseconds, before the floors in ring_capacity_() apply.
    uint32_t buffer_ms_;
    /// --channel-map's speaker per node channel; empty lets the graph place the channels.
    std::vector<Speaker> channel_map_;
    /// The 5.1 and 7.1 counts the node had channels for at startup.
    std::vector<uint8_t> multichannel_;

    /// Serialises the stream, the format fields and the ring's producer side.
    std::mutex mutex_;
    /// Signalled by the process callback once it has drained a quantum's worth of the ring.
    std::condition_variable space_available_;
    PcmRingBuffer ring_;

    pw_thread_loop* loop_{nullptr};
    pw_stream* stream_{nullptr};
    std::unique_ptr<PipeWireRoute> route_;

    uint32_t rate_{0};
    uint8_t channels_{0};
    uint8_t bits_{0};
    /// Read by process() unlocked; see the class comment.
    size_t bytes_per_frame_{0};
    /// Per-frame gain increment for this stream's rate, from volume_ramp_step().
    uint64_t ramp_step_{0};
    /// Stream channel per node channel for a stream --channel-map covers, from channel_order().
    std::vector<uint8_t> channel_order_;
    /// Staged copy of the caller's PCM, reused across writes.
    std::vector<uint8_t> scratch_;
    /// The quantum the graph last asked for, in frames; written by process().
    std::atomic<uint32_t> quantum_frames_{0};
    /// Latches once the quantum is logged for this stream.
    std::atomic<bool> quantum_logged_{false};

    /// Bumped on open, close or flush; a write() that waited compares it on waking.
    uint64_t stream_generation_{0};
    /// Paused by clear(), so the session manager can suspend the sink between streams.
    bool paused_{false};

    /// Set before stop() takes the mutex so a blocked write() bails out; latches.
    std::atomic<bool> stopping_{false};
    /// Latches so write() complains once about a missing stream; cleared by a good configure().
    std::atomic<bool> failed_{false};
    /// Set when the graph errors or unlinks the stream; read by stream_alive_().
    std::atomic<bool> stream_failed_{false};
    /// The state the graph last reported, for the state wait in open_stream_().
    std::atomic<int> stream_state_{PW_STREAM_STATE_UNCONNECTED};

    /// Format last asked for; recovery reopens at it. Guarded by mutex_, zeroed by stop().
    StreamFormat last_format_{};
    /// Guarded by mutex_, except SinkRecovery::pending().
    SinkRecovery recovery_;
    /// The outage gap once write() has handed it on, for the process callback to retire lock-free
    /// with its next timed report. recovery_ cannot be read there; see OutageGapHandoff.
    OutageGapHandoff gap_handoff_;

    std::atomic<uint8_t> volume_{DEFAULT_SINK_VOLUME};
    std::atomic<bool> muted_{false};
    /// Q32 gain the ramp is heading for; written by the main loop, read by write().
    std::atomic<uint64_t> target_multiplier_{Q32_ONE};
    /// Q32 gain being applied; only touched under mutex_.
    uint64_t current_multiplier_{Q32_ONE};
};

}  // namespace sendspin_cli
