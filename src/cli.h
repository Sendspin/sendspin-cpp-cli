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

/// Command line surface for sendspin-cli.

#pragma once

#include "channel_layout.h"

#include <sendspin/client.h>
#include <sendspin/config.h>

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace sendspin_cli {

/// The WebSocket path this player serves and advertises, and that -s fills into a bare host.
inline constexpr const char* SENDSPIN_PATH = "/sendspin";

/// The `-s` prefix that asks for mDNS discovery; the name follows the first colon.
/// Reserved only before the first colon, so a bare `-s mdns` is still a host named mdns.
inline constexpr const char* DISCOVERY_PREFIX = "mdns:";

/// The -o default: the most direct real backend this build has, else `null`.
#ifdef SENDSPIN_CLI_HAVE_ALSA
inline constexpr const char* DEFAULT_OUTPUT_DEVICE = "default";
#elif defined(SENDSPIN_CLI_HAVE_COREAUDIO)
inline constexpr const char* DEFAULT_OUTPUT_DEVICE = "coreaudio";
#elif defined(SENDSPIN_CLI_HAVE_PORTAUDIO)
inline constexpr const char* DEFAULT_OUTPUT_DEVICE = "portaudio";
#elif defined(SENDSPIN_CLI_HAVE_PULSE)
inline constexpr const char* DEFAULT_OUTPUT_DEVICE = "pulse";
#elif defined(SENDSPIN_CLI_HAVE_PIPEWIRE)
inline constexpr const char* DEFAULT_OUTPUT_DEVICE = "pipewire";
#else
inline constexpr const char* DEFAULT_OUTPUT_DEVICE = "null";
#endif

/// Default output buffer for every backend, in milliseconds.
inline constexpr uint32_t DEFAULT_BUFFER_MS = 100;

/// What --buffer-ms will accept, either side inclusive.
inline constexpr uint32_t MIN_BUFFER_MS = 10;
inline constexpr uint32_t MAX_BUFFER_MS = 2000;
/// --keep-output-alive upper bound, in seconds.
inline constexpr uint32_t MAX_KEEP_OUTPUT_ALIVE_S = 3600;

/// Every option whose provenance the parser tracks, so a config file can layer under argv.
enum class Opt : unsigned {
    Device,           ///< -o, --output
    ListDevices,      ///< -l
    Name,             ///< -n, --name
    Server,           ///< -s, --server
    Daemonize,        ///< -z
    Pidfile,          ///< -P, --pidfile
    Logfile,          ///< -f, --logfile
    LogLevel,         ///< -d, --log-level
    Port,             ///< --port
    BufferMs,         ///< --buffer-ms
    OutputDelay,      ///< --output-delay
    NoMdns,           ///< --no-mdns
    MdnsName,         ///< --mdns-name
    ControlSocket,    ///< --control-socket
    NoControl,        ///< --no-control
    StateDir,         ///< --state-dir
    Config,           ///< --config
    HookStart,        ///< --hook-start
    HookStop,         ///< --hook-stop
    ClientId,         ///< --id, refused: the id is the device's public key
    Manufacturer,     ///< --manufacturer
    ProductName,      ///< --product-name
    AudioFormat,      ///< --audio-format
    ChannelMap,       ///< --channel-map
    AllowUnpaired,    ///< --allow-unpaired
    Input,            ///< --input
    PairingCode,      ///< --pairing-code
    FixedVolume,      ///< --fixed-volume
    AlsaMixer,        ///< --alsa-mixer
    AlsaMixerCurve,   ///< --alsa-mixer-curve
    ReleaseDevice,    ///< --release-device
    TokenEndpoint,    ///< --pairing-token-endpoint
    KeepAlive,        ///< --keep-output-alive
    SignalThreshold,  ///< --signal-threshold
};

// Options records one bit per option; SignalThreshold is the last.
static_assert(static_cast<unsigned>(Opt::SignalThreshold) < 64);

/// Everything the flag surface configures.
struct Options {
    std::string device{DEFAULT_OUTPUT_DEVICE};  ///< -o <device>: audio output backend
    bool list_devices{false};                   ///< -l: list audio devices and exit
    std::string input;  ///< --input <device>: capture device to stream; empty adds no source role
    /// --signal-threshold <dBFS>: report a signal on --input above this level; unset senses
    /// nothing.
    std::optional<int> signal_threshold_dbfs;
    std::string name;  ///< -n <name>: friendly name; defaults to the hostname

    /// --manufacturer / --product-name <text>: device info sent in `client/hello`.
    std::string manufacturer{"sendspin-cpp-cli"};
    std::string product_name{"sendspin-cli"};
    std::string server;     ///< -s <server>: dial this address, or mdns:[<name>] to discover one
    bool daemonize{false};  ///< -z: detach and run in the background
    std::string pidfile;    ///< -P <path>: write our pid here
    std::string logfile;    ///< -f <path>: send log output to this file
    sendspin::LogLevel log_level{sendspin::LogLevel::INFO};  ///< -d [<category>=]<level>

    /// --port <port>: the port our own WebSocket server listens on.
    uint16_t port{sendspin::SendspinClientConfig::DEFAULT_SERVER_PORT};

    /// --buffer-ms <ms>: buffer request, MIN_BUFFER_MS to MAX_BUFFER_MS; a sink may ignore it.
    uint32_t buffer_ms{DEFAULT_BUFFER_MS};

    /// --output-delay <ms>: hardware latency after the audio port, 0 to MAX_OUTPUT_DELAY_MS.
    /// A first-run default: a persisted delay wins.
    uint16_t output_delay_ms{0};

    /// --allow-unpaired: let a server play without pairing first.
    bool allow_unpaired{false};

    /// --pairing-code <8 digits>: the static pairing code; empty offers the dynamic code instead.
    std::string pairing_code;

    /// --fixed-volume: play at full gain, unmuted, and withhold volume and mute from the server.
    bool fixed_volume{false};

    /// --alsa-mixer <card:control>: drive this ALSA mixer; empty scales the stream in software.
    std::string alsa_mixer;

    /// --alsa-mixer-curve <spec|cubic>: how volume maps onto the mixer's dB range.
    std::string alsa_mixer_curve{"spec"};

    /// --release-device: close the output device at stream end instead of holding it.
    bool release_device{false};

    /// --pairing-token-endpoint <address>:<port>: serve the pairing token there; port 0 is off.
    std::string pairing_endpoint_host;
    uint16_t pairing_endpoint_port{0};
    /// --keep-output-alive <s>: seconds of silence to keep the output running after the last audio.
    uint32_t keep_output_alive_s{0};

    /// --no-mdns: do not advertise `_sendspin._tcp`.
    bool no_mdns{false};

    /// --mdns-name <name>: instance label to advertise; empty uses -n.
    std::string mdns_name;

    /// --no-control: do not bind a control socket.
    bool no_control{false};

    /// --hook-start / --hook-stop <command>: run on stream start/stop; see hooks.h.
    std::string hook_start;
    std::string hook_stop;

    /// --audio-format <codec:rate:depth:channels>[,...]: preferred formats, in priority order.
    std::vector<sendspin::AudioSupportedFormatObject> audio_formats;

    /// --channel-map <speaker,...>: the speaker on each output of a 5.1 or 7.1 device, in output
    /// order; empty leaves the placement to the backend.
    std::vector<Speaker> channel_map;

    /// --state-dir <dir>: where remembered state lives; empty uses state_store_path()'s search.
    std::string state_dir;

    /// --config's value, then the config file actually read; empty when none.
    std::string config_path;

    bool show_help{false};     ///< -h, --help
    bool show_version{false};  ///< --version

    /// The resolved control socket path, empty when there is none.
    std::string control_socket;

    /// Why `control_socket` is empty; also empty for --no-control.
    std::string control_absent_reason;

    /// The subcommand argv[1] named, empty for a daemon run.
    std::string subcommand;

    /// The words after the subcommand, exactly its arity.
    std::vector<std::string> subcommand_args;

    /// The WebSocket URL `server` resolved to; empty for discovery and when -s was not given.
    std::string server_url;

    /// True when -s asked for discovery.
    bool discover{false};

    /// TXT `name` a discovered server must carry; empty takes any server.
    std::string discover_name;

    /// True when this run should advertise `_sendspin._tcp`: never with any -s.
    bool advertises() const {
        return !this->no_mdns && !this->was_given(Opt::Server);
    }

    /// True if `opt` was supplied on the command line or in a config file.
    bool was_given(Opt opt) const {
        return (this->given_ & Options::bit(opt)) != 0;
    }

    void mark_given(Opt opt) {
        this->given_ |= Options::bit(opt);
    }

private:
    static constexpr uint64_t bit(Opt opt) {
        return uint64_t{1} << static_cast<unsigned>(opt);
    }

    uint64_t given_{0};
};

/// Parses and validates argv into `out`; with -z, relative paths are made absolute.
/// --help, --version, -l and subcommands are reported through `out`, not handled.
/// @param err Where diagnostics go.
/// @return true if the arguments were valid.
bool parse_options(int argc, char* argv[], Options& out, std::FILE* err = stderr);

/// Prints the flag reference.
void print_usage(std::FILE* out, const char* prog);

/// Prints our version and the sendspin-cpp tag this binary was built against.
void print_version(std::FILE* out);

/// Turns a -s address into a WebSocket URL, or explains why it cannot.
/// Accepts a full ws:// or wss:// URL as written, else `<host>[:<port>]`, filling the /sendspin
/// path and the server's default port (8927, not this player's 8928). IPv6 literals must be
/// bracketed. Rejects rather than guesses, so a bad address fails before the daemon dials.
/// @param error Set to a human-readable reason when the return value is false.
bool parse_server_url(const std::string& server, std::string& url, std::string& error);

/// A server URL that is safe to log: its userinfo masked to a fixed `***`.
/// A username is kept (`ws://user:***@host`); a lone field, indistinguishable from a token,
/// goes whole (`ws://***@host`). The authority ends at the first `/`, `?` or `#`, so an `@`
/// in a path is left alone. A value with no userinfo comes back unchanged.
std::string redact_url_userinfo(const std::string& url);

/// Reads `mdns:<name>` or a bare `mdns:` from a -s value.
/// @param name Set to the TXT `name` filter, empty when none was given.
bool parse_discovery_spec(const std::string& server, std::string& name);

/// This host's name, or "sendspin-cli" if unavailable.
std::string default_client_name();

}  // namespace sendspin_cli
