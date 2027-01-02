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

/// sendspin-cli: a headless Sendspin player, and its own control-socket client.

#ifdef SENDSPIN_CLI_HAVE_ALSA
#include "alsa_sink.h"
#endif
#include "audio_sink.h"
#include "audio_source.h"
#include "cli.h"
#include "control.h"
#include "daemon.h"
#include "hooks.h"
#include "log.h"
#include "mdns.h"
#include "outbound.h"
#include "pairing_endpoint.h"
#include "pairing_listener.h"
#include "persistence_provider.h"
#include "player_listener.h"
#include "state_store.h"
#include "status_kv.h"
#include "supported_formats.h"
#ifdef SENDSPIN_CLI_HAVE_TUI
#include "tui.h"
#endif

#include <sendspin/client.h>
#include <sendspin/config.h>
#include <sendspin/controller_role.h>
#include <sendspin/metadata_role.h>
#include <sendspin/player_role.h>
#include <sendspin/source_role.h>
#include <sendspin/types.h>

// For sigaction(), which <csignal> is not required to declare.
#include <signal.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

static constexpr const char* LOG_TAG = sendspin_cli::LOG_TAG_CLI;

namespace {

using namespace sendspin_cli;  // NOLINT(google-build-using-namespace) -- this is the app itself
using sendspin::LogLevel;

/// Sleep between client.loop() calls; bounds main-loop reaction time only.
constexpr int LOOP_INTERVAL_MS = 10;
/// Smallest --buffer-ms whose keep-alive silence outlasts a few LOOP_INTERVAL_MS ticks.
constexpr uint32_t KEEP_ALIVE_MIN_BUFFER_MS = 40;

/// How often the main loop asks whether a server has paired, while the token endpoint runs.
constexpr int64_t PAIRING_RECORD_CHECK_MS = 1000;

std::atomic<bool> g_running{true};

void handle_signal(int /*sig*/) {
    g_running.store(false);
}

#ifdef _WIN32
/// Set by TeardownDone once main() has destroyed everything else.
std::atomic<bool> g_teardown_done{false};

/// Declared first in main(), so it is destroyed last, on every return path.
struct TeardownDone {
    TeardownDone() = default;
    TeardownDone(const TeardownDone&) = delete;
    TeardownDone& operator=(const TeardownDone&) = delete;
    ~TeardownDone() {
        g_teardown_done.store(true);
    }
};

/// Window close, logoff and shutdown end the process as soon as this returns, so it holds them
/// until main() has said goodbye, closed the control socket and released the pidfile.
BOOL WINAPI handle_console_event(DWORD event) {
    g_running.store(false);
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) {
        return TRUE;
    }
    // Windows terminates the process about 5 s after these events regardless.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4500);
    while (!g_teardown_done.load() && std::chrono::steady_clock::now() < deadline) {
        Sleep(10);
    }
    return TRUE;
}
#endif

/// Monotonic milliseconds, immune to wall-clock steps at boot.
int64_t monotonic_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// On a host the network is always usable; bind() fails if it is not.
struct HostNetworkProvider : sendspin::SendspinNetworkProvider {
    bool is_network_ready() override {
        return true;
    }
};

/// What `status` reports of the server's metadata, copied out of the library's views.
struct TrackState {
    std::optional<std::string> artist;
    std::optional<std::string> title;
    std::optional<std::string> album;
    std::optional<sendspin::MetadataProgressObject> progress;
};

/// A view the library hands a callback, copied so it outlives the callback.
std::optional<std::string> owned(const std::optional<std::string_view>& view) {
    return view.has_value() ? std::optional<std::string>(std::string(*view)) : std::nullopt;
}

/// Logs server metadata and caches the latest for `status`. Main loop only.
struct MetadataLogger : sendspin::MetadataRoleListener {
    void on_track_metadata(const sendspin::TrackMetadata& metadata) override {
        this->state_ = TrackState{owned(metadata.artist), owned(metadata.title),
                                  owned(metadata.album), metadata.progress};
        if (!this->state_->title.has_value()) {
            return;
        }
        log_line(LogLevel::INFO, LOG_TAG_METADATA, "Now playing: %s - %s",
                 this->state_->artist.value_or("Unknown artist").c_str(),
                 this->state_->title->c_str());
    }

    void on_metadata_clear() override {
        // Also fires on role removal, so only a real clear is logged.
        if (!this->state_.has_value()) {
            return;
        }
        // Cleared so `status` does not report a track that has gone.
        this->state_.reset();
        log_line(LogLevel::INFO, LOG_TAG_METADATA, "Metadata cleared");
    }

    /// The last metadata the server sent, or nothing since the last clear.
    const std::optional<TrackState>& state() const {
        return this->state_;
    }

private:
    std::optional<TrackState> state_;
};

/// The formats to advertise for `sink`, derived from its device and logged.
std::vector<sendspin::AudioSupportedFormatObject> advertised_formats(const AudioSink& sink) {
    std::vector<sendspin::AudioSupportedFormatObject> formats =
        supported_formats(sink.capabilities());
    if (formats.empty()) {
        // Advertise the permissive set rather than nothing; refusals are reported per stream.
        log_line(LogLevel::WARN, LOG_TAG_AUDIO,
                 "Output device '%s' reports no format sendspin-cli can emit -- advertising "
                 "everything and letting the device refuse per stream",
                 sink.name().c_str());
        formats = supported_formats(SinkCapabilities::permissive());
    }

    log_line(LogLevel::INFO, LOG_TAG_AUDIO, "Advertising %zu formats for '%s': %s", formats.size(),
             sink.name().c_str(), describe_formats(formats).c_str());
    // Every entry at debug, exactly as the server sees it.
    for (const sendspin::AudioSupportedFormatObject& format : formats) {
        log_line(LogLevel::DEBUG, LOG_TAG_AUDIO, "  %s", describe_formats({format}).c_str());
    }
    return formats;
}

/// The outbound (-s) mode: dial the configured address or a discovered server, and keep redialling.
class OutboundMode {
public:
    /// `store` must outlive this mode, and is where the chosen server is remembered.
    OutboundMode(const Options& opts, MdnsService& mdns, StateStore& store)
        : opts_(opts), mdns_(mdns), store_(store), remembered_(store.last_server()) {
        // Only meaningful when discovering: an address leaves nothing to choose between.
        if (!this->remembered_.empty() && opts.discover) {
            log_line(LogLevel::INFO, LOG_TAG_OUTBOUND,
                     "Last server used was \"%s\" -- it wins if it turns up among the candidates",
                     this->remembered_.c_str());
        }
    }

    /// One main-loop tick: redial if due, and remember what answered. Main loop only.
    void tick(sendspin::SendspinClient& client, int64_t now_ms) {
        const bool connected = client.is_connected();
        if (this->pacer_.note_connection_state(connected, now_ms)) {
            log_line(LogLevel::WARN, LOG_TAG_OUTBOUND, "Connection lost -- reconnecting in %u ms",
                     this->pacer_.delay_ms());
            this->remembered_this_connection_ = false;
            // The lost connection takes its dial's URL with it.
            this->last_dial_.note_lost();
        }
        // Includes inbound connections: never dial over one.
        if (connected) {
            this->remember(client);
            return;
        }
        if (!this->pacer_.should_dial(now_ms)) {
            return;
        }

        std::string url;
        std::string server_id;
        if (this->opts_.discover) {
            if (!this->choose(url, server_id)) {
                return;
            }
        } else {
            url = this->opts_.server_url;
            log_line(LogLevel::INFO, LOG_TAG_OUTBOUND, "Connecting to %s",
                     redact_url_userinfo(url).c_str());
        }

        // Stamped before dialling, so the backoff measures from the attempt's start.
        this->pacer_.note_dial(now_ms);
        this->last_dial_.note_dial(url, server_id);
        client.connect_to(url);
    }

    /// SENDSPIN_SERVER_URL for a stream from `server_id`; empty unless our dial reached it.
    std::string url_for(const std::string& server_id) const {
        return this->last_dial_.url_for(server_id);
    }

private:
    /// Picks a discovered server; `server_id` is its instance label.
    bool choose(std::string& url, std::string& server_id) {
        const std::vector<DiscoveredServer> servers = this->mdns_.servers();
        std::string reason;
        const DiscoveredServer* chosen =
            select_server(servers, this->opts_.discover_name, this->remembered_, reason);
        if (chosen == nullptr) {
            return false;
        }
        std::string error;
        if (!discovered_server_url(*chosen, url, error)) {
            return false;
        }
        server_id = chosen->instance;
        // Redacted for one spelling with the address log line, though a discovered URL has none.
        log_line(LogLevel::INFO, LOG_TAG_OUTBOUND,
                 "Connecting to %s (server \"%s\") -- chosen because %s",
                 redact_url_userinfo(url).c_str(), chosen->instance.c_str(), reason.c_str());
        return true;
    }

    /// Remembers the server a handshake completed with, for a later run to prefer.
    void remember(sendspin::SendspinClient& client) {
        // Once per connection: this runs every tick.
        if (this->remembered_this_connection_) {
            return;
        }
        const std::optional<sendspin::ServerInformation> info = client.server_information();
        if (!info.has_value() || info->server_id.empty() || info->server_id == this->remembered_) {
            return;
        }
        this->remembered_this_connection_ = true;
        this->remembered_ = info->server_id;
        if (this->store_.path().empty()) {
            return;
        }
        if (this->store_.set_last_server(this->remembered_)) {
            log_line(LogLevel::DEBUG, LOG_TAG_OUTBOUND, "Remembered server \"%s\" in %s",
                     this->remembered_.c_str(), this->store_.path().c_str());
        } else {
            log_line(LogLevel::WARN, LOG_TAG_OUTBOUND,
                     "Could not write %s -- this server will not be preferred after a restart",
                     this->store_.path().c_str());
        }
    }

    const Options& opts_;
    MdnsService& mdns_;
    StateStore& store_;
    std::string remembered_;
    LastDial last_dial_;
    bool remembered_this_connection_{false};
    RetryPacer pacer_;
};

/// Answers control requests from the daemon's state. Main loop only.
class ControlDispatcher final : public ControlHandler {
public:
    /// Every reference must outlive this dispatcher, which in main() they all do.
    ControlDispatcher(const Options& opts, sendspin::SendspinClient& client,
                      sendspin::ControllerRole& controller, sendspin::MetadataRole& metadata,
                      const MetadataLogger& metadata_logger,
                      const PairingListener& pairing_listener, PlayerListener& player_listener,
                      sendspin::PlayerRole& player, const AudioSink& sink,
                      const SourceCapture* capture, sendspin::SourceRole* source,
                      const StateStore& state_store)
        : opts_(opts),
          client_(client),
          controller_(controller),
          metadata_(metadata),
          metadata_logger_(metadata_logger),
          pairing_listener_(pairing_listener),
          player_listener_(player_listener),
          player_(player),
          sink_(sink),
          capture_(capture),
          source_(source),
          state_store_(state_store) {}

    std::string watch_status() override {
        return format_status_kv(this->status());
    }

    std::string handle_control_request(const std::string& line) override {
        std::string name;
        std::vector<std::string> args;
        if (!split_control_line(line, name, args)) {
            return encode_control_reply(ControlStatus::Usage, "empty request", "");
        }

        ControlRequest request;
        std::string error;
        // Re-parsed: the peer is whatever can reach the socket.
        if (!parse_control_request(name, args, request, error)) {
            return encode_control_reply(ControlStatus::Usage, error, "");
        }

        ControlStatus refusal = ControlStatus::Failed;
        std::string reason;
        if (control_refusal(request, this->controller_snapshot(), refusal, reason)) {
            return encode_control_reply(refusal, reason, "");
        }

        if (request.command == ControlCommand::Status) {
            return encode_control_reply(ControlStatus::Ok, "", format_status(this->status()));
        }

        // The first block of a watch; ControlSocket keeps the connection and sends the rest.
        if (request.command == ControlCommand::StatusKv ||
            request.command == ControlCommand::Watch) {
            return encode_control_reply(ControlStatus::Ok, "", this->watch_status());
        }

        if (request.command == ControlCommand::Tui) {
            return encode_control_reply(ControlStatus::Usage,
                                        "tui runs in your terminal, not over the socket", "");
        }

        if (request.command == ControlCommand::PairToken) {
            const auto token = this->client_.client_pairing_token();
            if (!token.has_value()) {
                return encode_control_reply(ControlStatus::Failed,
                                            "this player has no pairing token", "");
            }
            return encode_control_reply(ControlStatus::Ok, "",
                                        std::string(token->data(), token->size()) + "\n");
        }

        if (request.command == ControlCommand::Pair) {
            const bool confirm = request.confirm.value_or(false);
            if (confirm) {
                this->client_.confirm_pairing_window();
            } else {
                this->client_.cancel_pairing_window();
            }
            log_line(LogLevel::INFO, LOG_TAG, "Pairing window %s locally",
                     confirm ? "confirmed" : "cancelled");
            return encode_control_reply(ControlStatus::Ok, "", "");
        }

        // Handled locally: the listener applies, publishes and persists the level.
        if (request.command == ControlCommand::PlayerVolume ||
            request.command == ControlCommand::PlayerMute) {
            const bool applied =
                request.command == ControlCommand::PlayerVolume
                    ? this->player_listener_.set_local_volume(
                          request.volume.value_or(DEFAULT_SINK_VOLUME))
                    : this->player_listener_.set_local_muted(request.flag.value_or(false));
            if (!applied) {
                return encode_control_reply(ControlStatus::Usage,
                                            "--fixed-volume pins this player's volume at 100", "");
            }
            // As for `delay`: nothing else logs a level set here.
            if (request.command == ControlCommand::PlayerVolume) {
                log_line(LogLevel::INFO, LOG_TAG_PLAYER, "Player volume set to %u locally",
                         static_cast<unsigned>(request.volume.value_or(DEFAULT_SINK_VOLUME)));
            } else {
                log_line(LogLevel::INFO, LOG_TAG_PLAYER, "Player %s locally",
                         request.flag.value_or(false) ? "muted" : "unmuted");
            }
            return encode_control_reply(ControlStatus::Ok, "", "");
        }

        // Handled locally: the source role copies the report and republishes client/state.
        if (request.command == ControlCommand::InputMetadata) {
            if (this->source_ == nullptr) {
                return encode_control_reply(ControlStatus::Usage,
                                            "this player has no --input to describe", "");
            }
            const std::string& json = request.input_metadata.value_or(std::string());
            if (json.empty()) {
                this->source_->clear_metadata();
                log_line(LogLevel::INFO, LOG_TAG_AUDIO, "Input metadata cleared locally");
                return encode_control_reply(ControlStatus::Ok, "", "");
            }
            InputMetadata parsed;
            std::string error;
            if (!parse_input_metadata(json, parsed, error)) {
                return encode_control_reply(ControlStatus::Usage, error, "");
            }
            sendspin::SourceMetadata report;
            report.title = parsed.title;
            report.artist = parsed.artist;
            report.album_artist = parsed.album_artist;
            report.album = parsed.album;
            report.artwork_url = parsed.artwork_url;
            report.year = parsed.year;
            report.track = parsed.track;
            report.progress = parsed.progress;
            if (parsed.captured_ms_ago.has_value()) {
                // timestamp_us 0 would mean the time of the call
                report.timestamp_us =
                    std::max<int64_t>(1, sendspin::SendspinClient::now_us() -
                                             static_cast<int64_t>(*parsed.captured_ms_ago) * 1000);
            }
            if (!this->source_->set_metadata(report)) {
                return encode_control_reply(ControlStatus::Usage,
                                            "the metadata was refused: text that is not UTF-8", "");
            }
            log_line(LogLevel::INFO, LOG_TAG_AUDIO, "Input metadata set locally: %s - %s",
                     parsed.artist.value_or("").c_str(), parsed.title.value_or("").c_str());
            return encode_control_reply(ControlStatus::Ok, "", "");
        }

        // Handled locally: update_output_delay() persists and republishes; safe on the main loop.
        if (request.command == ControlCommand::Delay) {
            const uint16_t delay_ms = request.delay_ms.value_or(0);
            this->player_.update_output_delay(delay_ms);
            // The listener only logs server-set delays, so log this one here.
            log_line(LogLevel::INFO, LOG_TAG_PLAYER, "Output delay set to %u ms locally",
                     static_cast<unsigned>(delay_ms));
            return encode_control_reply(ControlStatus::Ok, "", "");
        }

        log_line(LogLevel::DEBUG, LOG_TAG_CONTROL, "Sending '%s'",
                 encode_control_request(request).c_str());
        this->controller_.send_command(to_client_command(request));
        return encode_control_reply(ControlStatus::Ok, "", "");
    }

private:
    /// The server's controller state, copied out of the role for the reason control.h gives.
    ControllerSnapshot controller_snapshot() const {
        ControllerSnapshot snapshot;
        snapshot.connected = this->client_.is_connected();
        const sendspin::ServerStateControllerObject& state =
            this->controller_.get_controller_state();
        snapshot.supported_commands = state.supported_commands;
        snapshot.seek_max_ms = state.seek_max_ms;
        return snapshot;
    }

    StatusSnapshot status() const {
        StatusSnapshot snapshot;
        snapshot.name = this->opts_.name;
        snapshot.client_id = this->client_.client_id();
        // Before is_connected(), so a connected snapshot's paired describes an activated session.
        snapshot.paired = this->client_.is_paired();
        snapshot.connected = this->client_.is_connected();
        snapshot.paired_servers = this->state_store_.pairing_record_count();
        // A dropped connection ends its attempt without a callback.
        if (snapshot.connected) {
            snapshot.pairing_server_id = this->pairing_listener_.server_id();
        }
        snapshot.pairing_code = this->pairing_listener_.code();
        snapshot.pairing_window_open = this->pairing_listener_.window_open();
        snapshot.last_pairing = this->pairing_listener_.last_pairing();
        const std::optional<sendspin::ServerInformation> info = this->client_.server_information();
        if (info.has_value()) {
            snapshot.server_id = std::string(info->server_id);
            snapshot.server_name = std::string(info->name);
        }

        const std::optional<TrackState>& metadata = this->metadata_logger_.state();
        if (metadata.has_value()) {
            snapshot.artist = metadata->artist.value_or("");
            snapshot.title = metadata->title.value_or("");
            snapshot.album = metadata->album.value_or("");
            if (metadata->progress.has_value()) {
                // Only a progress object makes transport state and position knowable.
                snapshot.playback_speed = metadata->progress->playback_speed;
                snapshot.progress_ms = this->metadata_.get_track_progress_ms();
                snapshot.duration_ms = this->metadata_.get_track_duration_ms();
            }
        }

        // Read separately: a refused format is still streaming.
        snapshot.streaming = this->player_listener_.streaming();
        snapshot.format = this->player_listener_.stream_format();
        if (snapshot.streaming) {
            const std::optional<sendspin::PlayerStreamInfo> stream = this->player_.stream_info();
            if (stream.has_value()) {
                snapshot.codec = stream->codec;
            }
        }

        const sendspin::ServerStateControllerObject& controller =
            this->controller_.get_controller_state();
        // Empty supported_commands means no state yet, or a dropped connection.
        snapshot.group_state_known = snapshot.connected && !controller.supported_commands.empty();
        snapshot.group_volume = controller.volume;
        snapshot.group_muted = controller.muted;
        snapshot.group_repeat = controller.repeat;
        snapshot.group_shuffle = controller.shuffle;
        if (snapshot.connected) {
            snapshot.group_name = std::string(this->client_.group_state().group_name.value_or(""));
        }

        // From the listener, the only thing that knows what the sink was told.
        snapshot.player_volume = this->player_listener_.applied_volume();
        snapshot.player_muted = this->player_listener_.applied_muted();
        snapshot.player_volume_source = this->player_listener_.volume_source();
        // From the role: `delay` changes it without invoking the listener.
        snapshot.output_delay_ms = this->player_.get_output_delay_ms();
        snapshot.output = this->sink_.name();
        if (this->capture_ != nullptr) {
            snapshot.input = this->capture_->name();
            snapshot.input_format = this->capture_->format();
            snapshot.input_streaming = this->capture_->streaming();
            if (this->capture_->sensing()) {
                const std::optional<sendspin::SourceSignal> signal = this->capture_->signal();
                snapshot.input_signal =
                    !signal ? "unknown"
                            : (*signal == sendspin::SourceSignal::PRESENT ? "present" : "absent");
            }
        }
        return snapshot;
    }

    const Options& opts_;
    sendspin::SendspinClient& client_;
    sendspin::ControllerRole& controller_;
    sendspin::MetadataRole& metadata_;
    const MetadataLogger& metadata_logger_;
    const PairingListener& pairing_listener_;
    /// Non-const only for `player-vol` and `player-mute`.
    PlayerListener& player_listener_;
    /// Non-const only for `delay`.
    sendspin::PlayerRole& player_;
    const AudioSink& sink_;
    const SourceCapture* capture_;  ///< null without --input
    /// Non-const only for `input-metadata`; null without --input.
    sendspin::SourceRole* source_;
    const StateStore& state_store_;
};

/// Binds the control socket, or logs why this run has none.
/// @return false only when another instance holds the lock and this run must stop.
bool start_control_socket(ControlSocket& socket, const Options& opts) {
    if (opts.no_control) {
        log_line(LogLevel::INFO, LOG_TAG_CONTROL,
                 "Not listening on a control socket: --no-control was given");
        return true;
    }
    if (opts.control_socket.empty()) {
        // Never a /tmp fallback: any local account could control the player.
        log_line(LogLevel::WARN, LOG_TAG_CONTROL, "No control socket: %s",
                 opts.control_absent_reason.c_str());
        return true;
    }

    std::string error;
    switch (socket.open(opts.control_socket, error)) {
        case ControlSocketStatus::Ok:
            log_line(LogLevel::INFO, LOG_TAG_CONTROL, "Listening on %s",
                     opts.control_socket.c_str());
            return true;
        case ControlSocketStatus::AlreadyRunning:
            log_fatal(LOG_TAG_CONTROL, "%s", error.c_str());
            return false;
        case ControlSocketStatus::Failed:
            break;
    }
    log_line(LogLevel::WARN, LOG_TAG_CONTROL,
             "%s -- carrying on without a control socket; this player can still be driven by its "
             "server",
             error.c_str());
    return true;
}

/// Starts the mDNS advertisement, or logs why this run has none.
void start_advertising(MdnsService& mdns, const Options& opts) {
    if (!opts.advertises()) {
        if (opts.was_given(Opt::Server)) {
            log_line(LogLevel::INFO, LOG_TAG_MDNS,
                     "Not advertising %s: -s makes this player the one initiating the "
                     "connection, and the Sendspin spec forbids advertising while it is",
                     MDNS_CLIENT_SERVICE);
        } else {
            log_line(LogLevel::INFO, LOG_TAG_MDNS, "Not advertising %s: --no-mdns was given",
                     MDNS_CLIENT_SERVICE);
        }
        return;
    }

    if (!mdns_available()) {
        log_line(LogLevel::INFO, LOG_TAG_MDNS,
                 "This build has no mDNS support, so it cannot be discovered: point a server at "
                 "ws://<this-host>:%u%s, or dial one with -s. See docs/ROADMAP.md.",
                 opts.port, SENDSPIN_PATH);
        return;
    }

    std::string error;
    if (!mdns.advertise(opts.mdns_name, opts.port, SENDSPIN_PATH, opts.name, error)) {
        // Not fatal: MdnsService keeps retrying.
        log_line(LogLevel::WARN, LOG_TAG_MDNS,
                 "%s -- retrying; until it succeeds, point a server at ws://<this-host>:%u%s",
                 error.c_str(), opts.port, SENDSPIN_PATH);
    }
}

}  // namespace

int main(int argc, char* argv[]) {
#ifdef _WIN32
    const TeardownDone teardown_done;
#endif
    Options opts;
    if (!parse_options(argc, argv, opts)) {
        std::fprintf(stderr, "Try '%s --help' for the full flag list.\n", argv[0]);
        return 1;
    }
    if (opts.show_help) {
        print_usage(stdout, argv[0]);
        return 0;
    }
    if (opts.show_version) {
        print_version(stdout);
        return 0;
    }
    if (opts.list_devices) {
        print_audio_devices(stdout);
        print_capture_devices(stdout);
        return 0;
    }

    // First: a subcommand run must not open a device, pidfile, server or mDNS.
    if (!opts.subcommand.empty()) {
        ControlRequest request;
        std::string error;
        if (!parse_control_request(opts.subcommand, opts.subcommand_args, request, error)) {
            std::fprintf(stderr, "error: %s\n", error.c_str());
            return static_cast<int>(ControlStatus::Usage);
        }
        if (request.command == ControlCommand::Tui) {
#ifdef SENDSPIN_CLI_HAVE_TUI
            return run_tui(opts.control_socket, opts.control_absent_reason);
#else
            std::fprintf(stderr, "error: this build has no TUI\n");
            return 1;
#endif
        }
        return static_cast<int>(run_control_subcommand(request, opts.control_socket,
                                                       opts.control_absent_reason, stdout));
    }

    // Probed above -f so "already running" reaches the terminal; the child takes the real lock.
    if (opts.daemonize && !opts.pidfile.empty()) {
        std::string error;
        if (probe_pidfile(opts.pidfile, error) != PidFileStatus::Ok) {
            std::fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
    }

    // Likewise only the socket's lock: the socket itself is bound after the fork.
    if (opts.daemonize && !opts.control_socket.empty()) {
        std::string error;
        if (probe_control_socket(opts.control_socket, error) ==
            ControlSocketStatus::AlreadyRunning) {
            std::fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
    }

    // Before -z forks, so an unopenable path fails at the terminal.
    if (!opts.logfile.empty() && !log_to_file(opts.logfile)) {
        return 1;
    }

    // Set once: the library reads this non-atomic level from its threads.
    sendspin::SendspinClient::set_log_level(opts.log_level);

    // Logged before anything a configured value can fail on.
    if (opts.config_path.empty()) {
        cli_log(LogLevel::INFO, "No config file found; every option came from the command line "
                                "or a built-in default");
    } else {
        cli_log(LogLevel::INFO, "Config file: %s", opts.config_path.c_str());
    }

    // Returns only in the child; from here failures go to the log via log_fatal().
    if (opts.daemonize) {
        const bool discard_stderr = opts.logfile.empty();
        std::string error;
        if (!daemonize(discard_stderr, error)) {
            log_fatal(LOG_TAG, "%s", error.c_str());
            return 1;
        }
    }

#ifndef _WIN32
    // A closed pipe on -o stdout must not kill the daemon.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
#ifdef _WIN32
    SetConsoleCtrlHandler(handle_console_event, TRUE);
#else
    if (!opts.logfile.empty()) {
        // Only with -f. sigaction() so the handler survives repeated rotations.
        struct sigaction hup = {};
        hup.sa_handler = log_handle_sighup;
        sigemptyset(&hup.sa_mask);
        hup.sa_flags = SA_RESTART;
        sigaction(SIGHUP, &hup, nullptr);
    }
#endif

    // Above make_audio_sink(), so racing instances collide on the pidfile, not the sound card.
    PidFile pidfile;
    if (!opts.pidfile.empty()) {
        std::string error;
        if (pidfile.acquire(opts.pidfile, error) != PidFileStatus::Ok) {
            log_fatal(LOG_TAG, "%s", error.c_str());
            return 1;
        }
    }

    // After daemonize() (fork invariant, umask) and before make_audio_sink(), like the pidfile.
    ControlSocket control_socket;
    if (!start_control_socket(control_socket, opts)) {
        return 1;
    }

    std::string sink_error;
    std::unique_ptr<AudioSink> sink =
        make_audio_sink(opts.device, opts.buffer_ms, opts.alsa_mixer, opts.alsa_mixer_curve,
                        opts.channel_map, sink_error);
    if (!sink) {
        log_fatal(LOG_TAG_AUDIO, "%s", sink_error.c_str());
        return 1;
    }
    if (opts.keep_output_alive_s != 0 && opts.release_device) {
        // --release-device closes the output at every stream end: nothing is left to keep alive.
        log_line(LogLevel::INFO, LOG_TAG_AUDIO,
                 "--keep-output-alive is ignored with --release-device");
    } else {
        if (opts.keep_output_alive_s != 0 && opts.buffer_ms < KEEP_ALIVE_MIN_BUFFER_MS) {
            log_line(LogLevel::WARN, LOG_TAG_AUDIO,
                     "--keep-output-alive with --buffer-ms under %u may underrun between main-loop "
                     "ticks",
                     KEEP_ALIVE_MIN_BUFFER_MS);
        }
        sink->set_keep_alive(opts.keep_output_alive_s);
    }

    if (opts.signal_threshold_dbfs.has_value() && !opts.was_given(Opt::Input)) {
        log_line(LogLevel::WARN, LOG_TAG_AUDIO, "--signal-threshold is ignored without --input");
    }

    // Opened once here so a bad or busy --input stops the run before anything is advertised.
    std::unique_ptr<AudioSource> source;
    sendspin::SourceRoleConfig source_config;
    StreamFormat capture_format{source_config.sample_rate, source_config.channels,
                                source_config.bit_depth};
    if (opts.was_given(Opt::Input)) {
        std::string source_error;
        source = make_audio_source(opts.input, capture_format, source_error);
        if (!source) {
            log_fatal(LOG_TAG_AUDIO, "%s", source_error.c_str());
            return 1;
        }
        // Reserves the text block input-metadata writes into.
        source_config.metadata = true;
        log_line(LogLevel::INFO, LOG_TAG_AUDIO, "Input device '%s' captures %u Hz / %u ch / %u-bit",
                 source->name().c_str(), capture_format.sample_rate,
                 static_cast<unsigned>(capture_format.channels),
                 static_cast<unsigned>(capture_format.bit_depth));

        DeviceSpec output;
        std::string output_error;
        const std::optional<std::string> looped = source->looped_sink();
        if (looped && (!resolve_device_spec(opts.device, output, output_error) ||
                       may_capture_own_playback(output, *looped))) {
            log_line(LogLevel::WARN, LOG_TAG_AUDIO,
                     "--input %s may capture what this player plays through -o %s, sending the "
                     "server its own audio back -- loop back a sink that -o does not play to",
                     opts.input.c_str(), opts.device.c_str());
        }
#ifdef SENDSPIN_CLI_HAVE_COREAUDIO
        if (coreaudio_input_hears_output(opts.input, opts.device)) {
            log_line(LogLevel::WARN, LOG_TAG_AUDIO,
                     "--input %s captures the virtual device -o %s plays to, sending the server "
                     "its own audio back -- play to real speakers with -o coreaudio:<device>",
                     opts.input.c_str(), opts.device.c_str());
        }
#endif
    }

    // Loaded before the client, since its values must be in place before anything is published.
    // The XDG default may not exist yet on a fresh system; an explicit --state-dir must.
    StateStore state_store(state_store_path(opts.state_dir), opts.state_dir.empty());
    if (state_store.path().empty()) {
        log_line(
            LogLevel::WARN, LOG_TAG,
            "Nothing set --state-dir, $XDG_STATE_HOME or $HOME, so this run remembers "
            "nothing across restarts -- servers will see a new client id, unpaired, every run");
    } else {
        size_t malformed_line = 0;
        switch (state_store.load(malformed_line)) {
            case StateLoadResult::Loaded:
            case StateLoadResult::Absent:
                log_line(LogLevel::DEBUG, LOG_TAG, "State file: %s", state_store.path().c_str());
                break;
            case StateLoadResult::Corrupt:
                // Not fatal, but warned: the next write discards the evidence.
                log_line(LogLevel::WARN, LOG_TAG,
                         "%s:%zu is not readable state -- starting with nothing remembered, and "
                         "overwriting the file on the next change",
                         state_store.path().c_str(), malformed_line);
                break;
        }
    }
    CliPersistenceProvider persistence(state_store);

    sendspin::SendspinClientConfig config;
    config.name = opts.name;
    config.product_name = opts.product_name;
    config.manufacturer = opts.manufacturer;
    config.software_version = SENDSPIN_CLI_VERSION;
    config.server_port = opts.port;
    if (opts.pairing_code.empty()) {
        config.pairing_code_out_channels = {sendspin::SendspinPairingCodeChannel::DISPLAY};
        config.pairing_code_formats = {sendspin::SendspinPairingCodeFormat::DIGITS};
    } else {
        // The library offers one code method, and the dynamic one wins if both are set.
        config.static_pairing_code = opts.pairing_code;
    }
    // A paired player serves no token, so it does not advertise the endpoint either.
    const bool serve_pairing_token =
        opts.pairing_endpoint_port != 0 && !state_store.has_pairing_record();
    if (serve_pairing_token) {
        config.application_roles.push_back(
            {LOCAL_PAIRING_ROLE, local_pairing_support_json(opts.pairing_endpoint_port)});
    }

    sendspin::SendspinClient client(std::move(config));

    // Before add_player() and start(), or the library never asks it.
    client.set_persistence_provider(&persistence);

    // Never persisted by the library, so set on every run, before the first client/hello.
    client.set_unpaired_access_enabled(opts.allow_unpaired);
    if (opts.allow_unpaired) {
        log_line(LogLevel::INFO, LOG_TAG, "Unpaired access is on: any server may play here");
    } else {
        log_line(LogLevel::INFO, LOG_TAG,
                 "A server must pair with this player before it can play -- pass "
                 "--allow-unpaired to let any server play");
    }

    std::vector<sendspin::AudioSupportedFormatObject> formats = advertised_formats(*sink);
    // A map only places its own channel count; one the device does not offer stops the run.
    const size_t mapped = opts.channel_map.size();
    if (mapped != 0 && std::none_of(formats.begin(), formats.end(), [mapped](const auto& format) {
            return format.channels == mapped;
        })) {
        log_fatal(LOG_TAG_AUDIO,
                  "--channel-map names %zu speakers, but output device '%s' offers no %zu-channel "
                  "format -- refusing to start.",
                  mapped, sink->name().c_str(), mapped);
        return 1;
    }
    // Pins reorder the advertised list; a pin it does not carry stops the run.
    if (!opts.audio_formats.empty()) {
        const std::vector<sendspin::AudioSupportedFormatObject> missing =
            pin_preferred_formats(formats, opts.audio_formats);
        if (!missing.empty()) {
            log_fatal(LOG_TAG_AUDIO,
                      "--audio-format asked for %s, which %s not among the formats advertised "
                      "for output device '%s' -- refusing to start. Run with -l to see what the "
                      "device itself reports -- not the same set as what gets advertised.",
                      format_list_spec(missing).c_str(), missing.size() == 1 ? "is" : "are",
                      sink->name().c_str());
            return 1;
        }
        log_line(LogLevel::INFO, LOG_TAG_AUDIO, "Preferred formats offered first, in order: %s",
                 format_list_spec(opts.audio_formats).c_str());
    }

    sendspin::PlayerRoleConfig player_config;
    player_config.audio_formats = std::move(formats);
    // Must stay 0: both sinks' timestamps already include their buffering.
    player_config.fixed_delay_us = 0;
    // extra_startup_silence_ms stays at the library default until measured on hardware.

    // A first-run default: a persisted delay wins. Set before add_player() loads it.
    player_config.initial_output_delay_ms = opts.output_delay_ms;
    sendspin::PlayerRole& player = client.add_player(std::move(player_config));
    // Also what makes the stored delay apply: non-adjustable delays are ignored.
    player.set_output_delay_adjustable(true);
    // Withheld together: a mute the server could still set would silence a fixed level.
    player.set_volume_adjustable(!opts.fixed_volume);
    player.set_mute_adjustable(!opts.fixed_volume);
    sendspin::MetadataRole& metadata = client.add_metadata();
    // Always added: advertised roles are a property of the build, not of --no-control.
    sendspin::ControllerRole& controller = client.add_controller();

    // After the client, so the capture thread is joined before the role it writes to is gone.
    std::unique_ptr<SourceCapture> capture;
    sendspin::SourceRole* source_role_ptr = nullptr;
    if (source) {
        source_config.sample_rate = capture_format.sample_rate;
        source_config.channels = capture_format.channels;
        source_config.bit_depth = capture_format.bit_depth;
        sendspin::SourceRole& source_role = client.add_source(source_config);
        capture = std::make_unique<SourceCapture>(
            *source, capture_format,
            [&source_role](const uint8_t* data, size_t len, int64_t capture_time_us) {
                return source_role.write_audio(data, len, capture_time_us);
            });
        source_role.set_listener(capture.get());
        source_role_ptr = &source_role;
        // Without it the library reports the signal absent, so a server never starts the input
        // on its own.
        if (opts.signal_threshold_dbfs.has_value()) {
            capture->enable_signal_detection(static_cast<double>(*opts.signal_threshold_dbfs));
        }
    }

    PlayerListener player_listener(player, *sink, &state_store);
    if (opts.release_device) {
        DeviceSpec output;
        std::string output_error;
        resolve_device_spec(opts.device, output, output_error);
        if (output.backend == SinkBackend::Alsa || output.backend == SinkBackend::PortAudio) {
            player_listener.release_device_between_streams();
        } else {
            log_line(LogLevel::INFO, LOG_TAG_AUDIO,
                     "--release-device does nothing for -o %s -- only ALSA and PortAudio hold a "
                     "device between streams",
                     opts.device.c_str());
        }
    }
    MetadataLogger metadata_logger;
    PairingListener pairing_listener;
    HostNetworkProvider network_provider;

    // A hardware mixer turned by hand reaches the server through the listener's own pair.
    sink->on_local_volume_changed = [&player_listener](uint8_t volume, bool muted) {
        player_listener.on_sink_volume_changed(volume, muted);
    };

    client.set_listener(&pairing_listener);

    player.set_listener(&player_listener);
    metadata.set_listener(&metadata_logger);
    client.set_network_provider(&network_provider);

    // Seed the sink before connecting, so the role reports what the sink applies.
    const std::optional<uint8_t> remembered_volume = state_store.volume();
    const std::optional<bool> remembered_muted = state_store.muted();
    const bool remembered = remembered_volume.has_value() || remembered_muted.has_value();
    uint8_t volume = remembered_volume.value_or(DEFAULT_SINK_VOLUME);
    bool muted = remembered_muted.value_or(false);
    if (opts.fixed_volume) {
        if (remembered) {
            const std::string what =
                remembered_volume.has_value()
                    ? "volume " + std::to_string(volume) + (muted ? " (muted)" : "")
                    : std::string("mute state");
            // Left in the state file untouched, for a later run without the flag.
            log_line(LogLevel::INFO, LOG_TAG_PLAYER,
                     "Volume is fixed at full output: the %s remembered in %s is ignored while "
                     "--fixed-volume is set, and returns once the flag is dropped",
                     what.c_str(), state_store.path().c_str());
        } else {
            log_line(LogLevel::INFO, LOG_TAG_PLAYER,
                     "Volume is fixed at full output; the server cannot set it");
        }
        player_listener.fix_volume();
        volume = DEFAULT_SINK_VOLUME;
        muted = false;
    } else {
        bool seeded_from_mixer = false;
#ifdef SENDSPIN_CLI_HAVE_ALSA
        // The mixer's level wins over a remembered one.
        bool mixer_muted = false;
        if (!opts.alsa_mixer.empty()) {
            MixerCurve mixer_curve = MixerCurve::kSpec;
            parse_mixer_curve(opts.alsa_mixer_curve, mixer_curve);
            const int mixer_volume =
                AlsaAudioSink::read_mixer_volume(opts.alsa_mixer, mixer_muted, mixer_curve);
            if (mixer_volume >= 0) {
                volume = static_cast<uint8_t>(mixer_volume);
                muted = mixer_muted;
                player_listener.seed_volume(volume, muted);
                seeded_from_mixer = true;
                log_line(LogLevel::INFO, LOG_TAG_PLAYER, "Volume %u%s from ALSA mixer '%s'",
                         static_cast<unsigned>(volume), muted ? " (muted)" : "",
                         opts.alsa_mixer.c_str());
            } else {
                log_line(LogLevel::WARN, LOG_TAG_PLAYER,
                         "Could not read volume from ALSA mixer '%s'", opts.alsa_mixer.c_str());
            }
        }
#endif
        // Only when remembered and not seeded, since restore_volume() marks the pair as restored.
        if (remembered && !seeded_from_mixer) {
            player_listener.restore_volume(volume, muted);
            log_line(LogLevel::INFO, LOG_TAG_PLAYER, "Restored volume %u%s from %s",
                     static_cast<unsigned>(volume), muted ? " (muted)" : "",
                     state_store.path().c_str());
        }
    }
    player.update_volume(volume);
    player.update_muted(muted);

    // Bound before start(), so the port is open by the time client/hello advertises it.
    std::unique_ptr<PairingEndpoint> pairing_endpoint;
    const std::string pairing_endpoint_url = "http://" + bracketed(opts.pairing_endpoint_host) +
                                             ":" + std::to_string(opts.pairing_endpoint_port) +
                                             PAIRING_TOKEN_PATH;
    if (opts.pairing_endpoint_port != 0 && !serve_pairing_token) {
        log_line(LogLevel::INFO, LOG_TAG,
                 "A server is already paired, so --pairing-token-endpoint serves nothing");
    } else if (serve_pairing_token) {
        pairing_endpoint = std::make_unique<PairingEndpoint>(opts.pairing_endpoint_host,
                                                             opts.pairing_endpoint_port);
        std::string error;
        if (!pairing_endpoint->listen(error)) {
            log_fatal(LOG_TAG, "--pairing-token-endpoint could not listen on %s: %s",
                      pairing_endpoint_url.c_str(), error.c_str());
            return 1;
        }
    }

    if (!client.start()) {
        log_fatal(LOG_TAG, "could not start the Sendspin client on port %u", opts.port);
        return 1;
    }

    if (pairing_endpoint) {
        const auto token = client.client_pairing_token();
        if (!token.has_value()) {
            log_fatal(LOG_TAG, "--pairing-token-endpoint: this player has no pairing token");
            return 1;
        }
        pairing_endpoint->start(std::string(token->data(), token->size()));
        log_line(LogLevel::INFO, LOG_TAG,
                 "Serving the pairing token on %s until a server pairs -- anything on that "
                 "address's subnet can fetch it and pair",
                 pairing_endpoint_url.c_str());
    }

    cli_log(LogLevel::INFO, "sendspin-cli %s listening on port %u as \"%s\" (output: %s, mDNS: %s)",
            SENDSPIN_CLI_VERSION, opts.port, opts.name.c_str(), sink->name().c_str(),
            mdns_backend_name().c_str());

    if (!state_store.has_pairing_record()) {
        const auto token = client.client_pairing_token();
        // The logfile is world-readable, so the token only goes to the terminal or journal.
        // Add-on logs are readable from the UI; the endpoint makes copying the token unnecessary.
        if (!opts.logfile.empty() || pairing_endpoint) {
            log_line(LogLevel::INFO, LOG_TAG,
                     "No server is paired yet -- run 'sendspin-cli pair-token' for the token to "
                     "paste into a server");
        } else if (token.has_value()) {
            log_line(LogLevel::INFO, LOG_TAG,
                     "No server is paired yet. Pairing token, to paste into a server (keep it "
                     "private -- 'sendspin-cli pair-token' prints it again): %.*s",
                     static_cast<int>(token->size()), token->data());
        }
    }

    // The first client.loop() tick starts the listener after mDNS registration.
    MdnsService mdns;
    start_advertising(mdns, opts);

    ControlDispatcher control_dispatcher(opts, client, controller, metadata, metadata_logger,
                                         pairing_listener, player_listener, player, *sink,
                                         capture.get(), source_role_ptr, state_store);

    std::unique_ptr<OutboundMode> outbound;
    if (opts.was_given(Opt::Server)) {
        // Discovery browses mDNS; an address dials without it.
        if (opts.discover) {
            std::string error;
            if (!mdns.browse(error)) {
                log_line(LogLevel::WARN, LOG_TAG_DISCOVERY, "%s -- retrying", error.c_str());
            }
            log_line(LogLevel::INFO, LOG_TAG_DISCOVERY, "Looking for a Sendspin server on %s%s%s%s",
                     MDNS_SERVER_SERVICE, opts.discover_name.empty() ? "" : " named \"",
                     opts.discover_name.c_str(), opts.discover_name.empty() ? "" : "\"");
        }
        outbound = std::make_unique<OutboundMode>(opts, mdns, state_store);
    }

    // Wired only when a hook was given; declared after `outbound`, which the callback captures.
    HookRunner hooks;
    // The running stream's facts, kept for its stop event, when the server info is already gone.
    HookContext stream_context;
    if (!opts.hook_start.empty() || !opts.hook_stop.empty()) {
        player_listener.on_stream_event = [&opts, &client, &hooks, &outbound,
                                           &stream_context](bool started) {
            // Captured even without --hook-start, for the stop hook.
            if (started) {
                stream_context = HookContext{};
                stream_context.client_id = client.client_id();
                stream_context.client_name = opts.name;
                const std::optional<sendspin::ServerInformation> info = client.server_information();
                if (info.has_value()) {
                    stream_context.server_id = std::string(info->server_id);
                    stream_context.server_name = std::string(info->name);
                }
                if (outbound) {
                    stream_context.server_url = outbound->url_for(stream_context.server_id);
                }
            }
            const std::string& command = started ? opts.hook_start : opts.hook_stop;
            if (command.empty()) {
                return;
            }
            hooks.run(command, started ? "start" : "stop", stream_context);
        };
    }

    int64_t next_pairing_record_check_ms = 0;
    while (g_running.load()) {
        const int64_t now_ms = monotonic_ms();
        client.loop();
        // is_paired() first: a true is_connected() after it means that session is activated.
        const bool paired = client.is_paired();
        pairing_listener.tick(client.is_connected(), paired, now_ms);
        // Once a server has paired, the token has done its job.
        // The latch covers a pairing whose record failed to save; the library still holds it.
        if (pairing_endpoint &&
            (pairing_listener.has_paired() || now_ms >= next_pairing_record_check_ms)) {
            next_pairing_record_check_ms = now_ms + PAIRING_RECORD_CHECK_MS;
            if (pairing_listener.has_paired() || state_store.has_pairing_record()) {
                pairing_endpoint->stop();
                pairing_endpoint.reset();
                log_line(LogLevel::INFO, LOG_TAG,
                         "A server paired -- stopped serving the token on %s",
                         pairing_endpoint_url.c_str());
            }
        }
        // All three need their callbacks on the main loop.
        mdns.poll(now_ms);
        control_socket.poll(now_ms, control_dispatcher);
        if (outbound) {
            outbound->tick(client, now_ms);
        }
        // Main-loop work a sink cannot do on the sync task's thread.
        player_listener.poll(sendspin::SendspinClient::now_us());
        // set_signal() is main loop only; the capture thread only records the change.
        if (capture && source_role_ptr != nullptr) {
            if (const auto signal = capture->take_signal_change()) {
                source_role_ptr->set_signal(*signal);
            }
        }
        sink->poll(now_ms);
        hooks.poll();
        // Not in the SIGHUP handler: the reopen is not async-signal-safe.
        log_reopen_if_requested();
        std::this_thread::sleep_for(std::chrono::milliseconds(LOOP_INTERVAL_MS));
    }

    cli_log(LogLevel::INFO, "Shutting down");
    // Before the client stops, so a restart does not race a stale record or socket.
    mdns.stop();
    control_socket.close();
    if (pairing_endpoint) {
        pairing_endpoint->stop();
    }
    // Returns stopped, having delivered on_stream_end() -- so the stop hook is already queued.
    client.stop();
    // The stop hook may be pending behind a hung start hook; run it anyway.
    hooks.flush();
    // The lambda references locals destroyed before the listener; drop it first.
    player_listener.on_stream_event = nullptr;
    sink->stop();
    return 0;
}
