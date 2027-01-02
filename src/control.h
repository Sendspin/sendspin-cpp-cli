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

/// Local control channel: a Unix socket in the daemon, subcommands on the same binary.

#pragma once

#include "audio_sink.h"
#include "pairing_tracker.h"

#include <sendspin/config.h>
#include <sendspin/controller_role.h>
#include <sendspin/source_role.h>
#include <sendspin/types.h>

#ifndef SENDSPIN_ENABLE_CONTROLLER
#error \
    "sendspin-cli's control channel needs the sendspin controller role: do not configure with -DSENDSPIN_ENABLE_CONTROLLER=OFF"
#endif

#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sendspin_cli {

/// Default socket name is PREFIX<port>SUFFIX.
inline constexpr const char* CONTROL_SOCKET_PREFIX = "sendspin-cli-";

inline constexpr const char* CONTROL_SOCKET_SUFFIX = ".sock";

/// Longest request line the daemon will assemble, in bytes: an `input-metadata` report at the
/// spec's text caps, percent-encoded.
inline constexpr size_t MAX_CONTROL_LINE_BYTES = 16384;

inline constexpr size_t MAX_CONTROL_CONNECTIONS = 8;

/// Time from accept() to a complete request line; never refreshed by reads.
inline constexpr int64_t CONTROL_IDLE_TIMEOUT_MS = 5000;

/// How often the daemon looks for a change to send to `watch` connections.
inline constexpr int64_t WATCH_INTERVAL_MS = 100;

/// Output a `watch` connection may leave unread before the daemon drops it, in bytes.
inline constexpr size_t MAX_WATCH_BACKLOG_BYTES = 64 * 1024;

/// Spec bound for output delay; sendspin-cpp silently clamps past it, so refuse at parse time.
inline constexpr uint16_t MAX_OUTPUT_DELAY_MS = 5000;

/// Every request a subcommand can make: controller@v1 commands plus the locally answered ones.
enum class ControlCommand : uint8_t {
    Status,  ///< answered locally from the daemon's own state
    Play,
    Pause,
    Stop,
    Next,
    Previous,
    Volume,
    Mute,
    Seek,
    SeekRelative,
    Repeat,
    Shuffle,
    Switch,
    PairToken,  ///< answered locally: this player's pairing token
    Pair,       ///< answered locally: confirm or cancel the pairing window

    PlayerVolume,  ///< answered locally: this player's own volume, not the group's
    PlayerMute,    ///< answered locally: this player's own mute, not the group's

    StatusKv,  ///< answered locally: `status` as key=value lines for programs

    Tui,  ///< runs in the terminal; the daemon refuses it

    /// Answered locally: `status-kv`, then again on every change, on a connection kept open.
    Watch,

    /// Answered locally: this endpoint's own output delay.
    Delay,

    /// Answered locally: what the --input audio is, reported to the server.
    /// Keep last: EveryCommandInTheEnumHasARow walks the enum up to here.
    InputMetadata,
};

/// How a subcommand run ended; the value is its exit status.
/// 1 is deliberately unused: it is the exit status for a command line that does not parse.
enum class ControlStatus : uint8_t {
    Ok = 0,

    /// The daemon refused the request, e.g. `seek` past `seek_max_ms`.
    Usage = 2,

    NoDaemon = 3,      ///< nothing is listening on the control socket
    NotConnected = 4,  ///< the daemon is up, but has no server connection
    Unsupported = 5,   ///< the server did not offer this command in `supported_commands`
    Failed = 6,        ///< the exchange broke down
};

struct ControlSubcommand {
    const char* name;  ///< as typed, e.g. "seek-rel"
    ControlCommand command;
    unsigned arity;           ///< words after the name: 0 or 1
    const char* argument;     ///< argument shape for diagnostics; nullptr when arity is 0
    const char* description;  ///< the --help line
};

/// Every subcommand, in `--help` order.
const std::vector<ControlSubcommand>& control_subcommands();

/// Looks up a subcommand by name; nullptr when unknown.
const ControlSubcommand* find_control_subcommand(const std::string& name);

/// Every subcommand name, comma-separated.
std::string control_subcommand_list();

/// What one subcommand invocation asks for; only the field the command uses is set.
struct ControlRequest {
    ControlCommand command{ControlCommand::Status};
    std::optional<uint8_t> volume{};                       ///< `vol`, 0-100
    std::optional<bool> flag{};                            ///< `mute` and `shuffle`, on|off
    std::optional<uint32_t> position_ms{};                 ///< `seek`
    std::optional<int32_t> offset_ms{};                    ///< `seek-rel`
    std::optional<sendspin::SendspinRepeatMode> repeat{};  ///< `repeat`
    std::optional<uint16_t> delay_ms{};                    ///< `delay`, 0 to MAX_OUTPUT_DELAY_MS
    std::optional<bool> confirm{};                         ///< `pair`: confirm, or cancel
    /// `input-metadata`: the report as compact JSON, or empty to clear it.
    std::optional<std::string> input_metadata{};
};

/// An `input-metadata` report: the fields of the spec's source metadata object.
struct InputMetadata {
    std::optional<std::string> title;
    std::optional<std::string> artist;
    std::optional<std::string> album_artist;
    std::optional<std::string> album;
    std::optional<std::string> artwork_url;
    std::optional<uint16_t> year;
    std::optional<uint16_t> track;
    std::optional<sendspin::SourceMetadataProgress> progress;
    /// How long before the command the audio this describes was captured, in milliseconds; the
    /// report takes effect there and `progress` is measured there. Not a spec key: the CLI turns
    /// it into the spec's timestamp, for a report that comes late, such as a recognition result.
    std::optional<uint32_t> captured_ms_ago;
};

/// Longest `captured_ms_ago` accepted: an hour.
constexpr uint32_t MAX_CAPTURED_MS_AGO = 3'600'000;

/// Reads an `input-metadata` JSON object: only the spec's keys and `captured_ms_ago`, each of
/// its type.
/// @return false with `error` set for anything else.
bool parse_input_metadata(const std::string& json, InputMetadata& out, std::string& error);

/// `text` with whitespace, control bytes and '%' as %XX, so it travels as one word.
std::string percent_encode(const std::string& text);

/// Undoes percent_encode(). @return false on a '%' not followed by two hex digits.
bool percent_decode(const std::string& text, std::string& out);

/// A subcommand and its arguments, split off the front of argv.
struct ControlInvocation {
    std::string name;               ///< empty when this is a daemon run
    std::vector<std::string> args;  ///< exactly the subcommand's arity, when it parsed
    int consumed{0};                ///< argv words taken; flags start at argv[consumed]
};

/// Splits argv[1] off as a subcommand, before getopt sees it; a daemon run leaves `out.name` empty.
/// @return false when argv[1] is not a subcommand or its argument is missing.
bool split_subcommand(int argc, char* const argv[], ControlInvocation& out, std::string& error);

/// Parses and range-checks a subcommand's arguments; also the daemon's parser for request lines.
bool parse_control_request(const std::string& name, const std::vector<std::string>& args,
                           ControlRequest& out, std::string& error);

/// The request as one line, as parse_control_request() reads it back.
std::string encode_control_request(const ControlRequest& request);

/// Splits a request line on whitespace and percent-decodes each argument.
/// @return false when the line holds no name or an argument is not valid percent-encoding.
bool split_control_line(const std::string& line, std::string& name, std::vector<std::string>& args);

/// The controller command a request dispatches; nullopt for locally answered requests.
std::optional<sendspin::SendspinControllerCommand> protocol_command(const ControlRequest& request);

/// Only for requests protocol_command() gives a command for.
sendspin::ClientCommandControllerObject to_client_command(const ControlRequest& request);

/// Copy of the server's controller state, safe to keep across main-loop ticks.
struct ControllerSnapshot {
    /// A completed handshake.
    bool connected{false};

    /// Empty until the server sends `server/state`, and again after a disconnect.
    std::vector<sendspin::SendspinControllerCommand> supported_commands{};

    /// Absent for a live or unknown-duration stream.
    std::optional<uint32_t> seek_max_ms{};
};

/// Decides whether the daemon must refuse `request`: not connected, unsupported, or out of range.
/// Locally answered requests are never refused.
/// @return true if the request must not be dispatched.
bool control_refusal(const ControlRequest& request, const ControllerSnapshot& snapshot,
                     ControlStatus& status, std::string& reason);

/// Everything `status` prints.
struct StatusSnapshot {
    std::string name;       ///< -n, or the hostname default
    std::string client_id;  ///< the public key servers know this player by

    bool connected{false};
    std::string server_name;  ///< `ServerInformation::name`, empty when not known
    std::string server_id;    ///< `ServerInformation::server_id`

    bool paired{false};        ///< the connection is a paired session
    size_t paired_servers{0};  ///< servers with a stored pairing, connected or not

    std::string pairing_server_id;        ///< the server a pairing is in progress with, else empty
    std::string pairing_code;             ///< the dynamic code on show, else empty
    bool pairing_window_open{false};      ///< an attempt is waiting for `pair confirm`
    PairingAttemptResult last_pairing{};  ///< how the last attempt ended

    /// 0 is paused, 1000 is normal speed; absent when no progress has arrived.
    std::optional<uint32_t> playback_speed{};

    /// Audio is arriving at this endpoint, independent of the group's transport state.
    bool streaming{false};
    std::optional<StreamFormat> format{};  ///< what the sink was configured for

    /// The codec the server is sending; set only while streaming.
    std::optional<sendspin::SendspinCodecFormat> codec{};

    std::string artist;  ///< empty when unknown
    std::string title;
    std::string album;  ///< empty when unknown

    /// Absent without metadata progress; a duration of 0 is a live stream.
    std::optional<uint32_t> progress_ms{};
    std::optional<uint32_t> duration_ms{};

    /// False until controller state arrives; the group fields then print `unknown`.
    bool group_state_known{false};
    uint8_t group_volume{0};
    bool group_muted{false};
    std::string group_name;  ///< empty when unknown

    /// Last values the server published; a server that omits them reads as OFF/false.
    sendspin::SendspinRepeatMode group_repeat{sendspin::SendspinRepeatMode::OFF};
    bool group_shuffle{false};

    /// What the sink is really applying, from PlayerListener.
    uint8_t player_volume{DEFAULT_SINK_VOLUME};
    bool player_muted{false};

    VolumeSource player_volume_source{VolumeSource::SinkDefault};

    /// The role's effective output delay.
    uint16_t output_delay_ms{0};

    std::string output;  ///< the sink's name()

    std::string input;  ///< --input's device; empty when there is no source role
    StreamFormat input_format{};
    bool input_streaming{false};  ///< the server has the input stream open
    /// With --signal-threshold: `present`, `absent`, or `unknown` until settled; empty without it.
    std::string input_signal;
};

/// How `status` names a codec: `flac`, `opus`, `pcm` or `unsupported`.
const char* codec_name(sendspin::SendspinCodecFormat codec);

/// The word the `state:` line prints: `playing`, `paused`, `unknown`, or `playing (speed N/1000)`.
std::string status_state(const StatusSnapshot& snapshot);

/// Formats a snapshot as `key: value` lines, newline-terminated.
std::string format_status(const StatusSnapshot& snapshot);

/// The reply block: `ok` or `error <kind>: <reason>`, then any payload.
std::string encode_control_reply(ControlStatus status, const std::string& reason,
                                 const std::string& payload);

/// Reads a reply's first line back into a status and a reason.
/// @return false when the line is not a reply at all.
bool decode_control_reply(const std::string& line, ControlStatus& status, std::string& reason);

/// State of a line assembler after being fed.
enum class LineState {
    Incomplete,  ///< no '\n' yet, and still inside the length bound
    Ready,       ///< one whole line is available from line()
    TooLong,     ///< MAX_CONTROL_LINE_BYTES passed with no '\n'
    Invalid,     ///< an embedded NUL
};

/// Assembles one '\n'-terminated line across non-blocking reads, bounded in length.
class LineAssembler {
public:
    /// Feeds one read's bytes; bytes after the first '\n' are discarded.
    LineState feed(const char* data, size_t length);

    /// Takes what is buffered as the line, for a peer that closed without '\n'.
    /// @return Ready when anything was buffered, Incomplete otherwise.
    LineState finish();

    /// The assembled line, without its newline. Valid once feed() returned Ready.
    const std::string& line() const {
        return this->line_;
    }

private:
    std::string buffer_;
    std::string line_;
};

/// Why a line assembler gave up, for an `error` reply.
const char* line_state_reason(LineState state);

/// `<runtime_dir>/sendspin-cli-<port>.sock`, or empty when `runtime_dir` is empty.
std::string control_socket_path(const std::string& runtime_dir, uint16_t port);

/// Where the default control socket goes.
struct ControlRuntimeDir {
    /// Empty when no source produced a usable directory.
    std::string path;

    /// Set when `$XDG_RUNTIME_DIR` is used but is group- or world-writable.
    std::string warning;

    /// Why a platform candidate was refused, if one was.
    std::string rejection;
};

/// `$XDG_RUNTIME_DIR` if set and non-empty, else the platform's own; never a shared `/tmp`.
ControlRuntimeDir control_runtime_dir();

/// The platform's verified user-private runtime directory (macOS only), or empty.
/// @param rejection Set when a candidate was found and failed the check.
std::string control_platform_runtime_dir(std::string& rejection);

/// True if `path` is a directory owned by this user that no one else can write to.
bool is_private_runtime_dir(const std::string& path, std::string& reason);

/// Why there is no default control socket path, or empty when there is one.
std::string control_socket_absent_reason(const ControlRuntimeDir& runtime, const std::string& path);

/// True if `path` fits `sockaddr_un::sun_path`.
bool control_socket_path_fits(const std::string& path);

/// The longest control socket path this platform can bind.
size_t control_socket_path_limit();

/// How binding the control socket ended; AlreadyRunning stops the run, Failed does not.
enum class ControlSocketStatus {
    Ok,
    AlreadyRunning,
    Failed,
};

/// Probes the control socket's lock without keeping it, so -z can fail in the parent.
ControlSocketStatus probe_control_socket(const std::string& path, std::string& error);

/// Runs one control request and returns the reply block. Called on the main loop.
class ControlHandler {
public:
    virtual ~ControlHandler() = default;

    /// @param line One request line, without its newline, not yet parsed.
    virtual std::string handle_control_request(const std::string& line) = 0;

    /// The `status-kv` payload; `watch` connections get it again whenever it changes.
    virtual std::string watch_status() = 0;
};

/// The daemon's control socket, pumped by the main loop; unlinked on destruction.
/// Every method must be called on the main loop thread.
class ControlSocket {
public:
    ControlSocket();
    ~ControlSocket();

    ControlSocket(const ControlSocket&) = delete;
    ControlSocket& operator=(const ControlSocket&) = delete;

    /// Binds `path` under `<path>.lock`, taking over a stale socket and refusing a live one.
    /// Must be called after daemonize().
    ControlSocketStatus open(const std::string& path, std::string& error);

    /// Accepts and answers what is waiting, and sends `watch` connections what changed, without
    /// blocking.
    /// @param now_ms Monotonic milliseconds, for the idle deadline and the watch interval.
    void poll(int64_t now_ms, ControlHandler& handler);

    /// Unlinks the socket and drops every connection. Idempotent.
    /// Call before client.disconnect() so no request hits a half-torn-down player.
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// The outcome of one request to the daemon's control socket.
struct ControlExchange {
    ControlStatus status{ControlStatus::Failed};
    std::string reason;   ///< the error text, empty on Ok
    std::string payload;  ///< what followed `ok`
    /// NoDaemon because the socket refused this user, not because none is running.
    bool denied{false};
    /// The player replied, so `status` is its verdict; otherwise a Failed request may have landed.
    bool answered{false};
};

/// One request, one reply, no printing. Safe to call from any one thread at a time.
/// @param absent_reason Why `path` is empty, when it is.
ControlExchange exchange_control_request(const ControlRequest& request, const std::string& path,
                                         const std::string& absent_reason);

/// Runs one subcommand against the daemon's socket and prints the reply; `watch` prints until
/// the daemon closes the connection.
/// @param absent_reason Why `path` is empty, when it is.
/// @return The status to exit with.
ControlStatus run_control_subcommand(const ControlRequest& request, const std::string& path,
                                     const std::string& absent_reason, std::FILE* out);

}  // namespace sendspin_cli
