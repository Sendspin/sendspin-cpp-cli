# Advanced usage

Most players need only a name and an output device. This page covers the less common
ways to run `sendspin-cli`; use `sendspin-cli --help` for the complete flag reference.

## Connection modes

By default, the player advertises `_sendspin._tcp` over mDNS and waits for a Sendspin
server to connect:

```bash
sendspin-cli -n living-room
```

To make the player connect to a known server instead, use `-s`/`--server`. This disables
mDNS advertisement because the Sendspin protocol does not allow both modes at once:

```bash
sendspin-cli --server music.local              # the server port defaults to 8927
sendspin-cli --server music.local:9000
sendspin-cli --server ws://music.local:9000/sendspin
sendspin-cli --server "[2001:db8::1]:8927"     # an IPv6 literal must be bracketed
sendspin-cli --server mdns:                    # discover any server
sendspin-cli --server "mdns:Music Assistant"   # ...or one by its advertised name
```

An outbound connection retries until it answers, and `--mdns-name` is unused in this
mode. `--no-mdns` turns the advertisement off without switching modes.

## Choosing an output

List the outputs available in this build and on this host, with the rates, formats, and
channel counts each one accepts:

```bash
sendspin-cli -l
```

Set the selected value with `-o`/`--output` or persist it in the
[configuration file](Configuration):

```bash
sendspin-cli --output hw:1,0
```

An argument is either a reserved name (`null`, `stdout`, `-`), a `<backend>:<device>`
pair split on the first colon (`coreaudio:2`, `portaudio:2`, `pulse:<sink>`,
`pipewire:<node>`), or an ALSA PCM name such as `hw:1,0`, `plughw:1,0`, or `default`. `plughw:` lets ALSA convert
rate and format for a device that refuses the stream as it arrives.

A PortAudio name listed under several host APIs, as every device is on Windows, is refused
on its own; put `-l`'s host API column in front of it, e.g.
`portaudio:directsound:Speakers (USB DAC)`.

`default` follows the host's normal audio configuration. Under a system service, name
a hardware device such as `hw:1,0` instead; the service does not have a logged-in
desktop audio session.

## Stream a microphone or line-in

`--input` makes the player a Sendspin *source* as well: it captures from a sound card and
streams that audio to the server, for a turntable on a line-in or a microphone in a room.

```bash
sendspin-cli -n den --input default
sendspin-cli -n den --input hw:1,0
sendspin-cli -n den --input pipewire
sendspin-cli -n den --input pulse:alsa_input.usb-mic.analog-stereo
```

On macOS:

```bash
sendspin-cli -n den --input coreaudio
sendspin-cli -n den --input "coreaudio:MacBook Pro Microphone"
```

By default, capture starts and stops with the server's requests. Without `--input` the
player does not offer the source role at all.

### Start and stop on a signal

`--signal-threshold <dBFS>` tells the server whether the input carries a signal, so it can start
playing a turntable when the needle drops and stop again once the record ends:

```bash
sendspin-cli -n den --input hw:1,0 --signal-threshold -50
```

The signal counts as present after half a second above the threshold, and absent after
five seconds at or below it or five seconds without samples. The server decides whether
to start or stop playback. In Music Assistant, set the device's line-in autostart target.

Choose `-90` to `-1` dBFS. A less negative value needs a louder signal, which helps with
a noisy preamp. `sendspin-cli status` shows the state on the `input:` line. Without
`--signal-threshold`, the source reports `absent` to the server.

With `--signal-threshold`, the device stays open to measure the level. Audio is sent only
when the server requests a stream.

### Describe what the input plays

A line-in carries no track information, but whatever feeds it often knows: a Bluetooth
sender, a cast receiver, a media player another system tracks. `input-metadata` hands that
to the server, which can show it while the input plays:

```bash
sendspin-cli input-metadata '{"title":"So What","artist":"Miles Davis","album":"Kind of Blue",
  "artwork_url":"https://example.com/kob.jpg",
  "progress":{"track_progress":5000,"track_duration":562000,"playback_speed":1000}}'
sendspin-cli input-metadata clear
```

The keys are the spec's source metadata object: `title`, `artist`, `album_artist`, `album`,
`artwork_url`, `year`, `track` and `progress`, with positions in milliseconds and
`playback_speed` as speed × 1000 (`0` is paused). Anything else is refused. Send a new report
when the track or its playback state changes, not to move the position on: the server works
that out from `progress`. A server that does not know the field ignores it.

A report takes effect at the audio captured when the command arrives, and `progress` is the
position at that moment, so a server that buffers the input can switch titles when that audio
plays. A tool that learns what plays only later, such as one that recognizes the audio, adds
`captured_ms_ago`: the report then describes audio captured that many milliseconds before the
command (at most an hour), and `progress` is the position back then:

```bash
sendspin-cli input-metadata '{"title":"So What","captured_ms_ago":6000,
  "progress":{"track_progress":0,"track_duration":562000,"playback_speed":1000}}'
```

`sendspin-cli -l` lists capture devices in their own section, under the outputs: ALSA
PCMs with the rates, formats and channel counts each takes, then the PulseAudio sources
and PipeWire source nodes, or on macOS the CoreAudio input devices, then PortAudio's input
devices where that backend is built. `--input` reads its
argument the way `-o` does:

- `alsa:<device>`, or a bare ALSA name such as `default`, `hw:1,0` or `plughw:1,0`.
- `pulse:<source>` for a PulseAudio source, or `pulse` alone for the server's default.
- `pipewire:<node>` for a PipeWire source node, or `pipewire` alone for the graph's
  default. `pulse:default` and `pipewire:default` mean the same as the bare names.
- On macOS, `coreaudio` for the system default input, which is followed if it moves, or
  `coreaudio:<index|name>` for one device from `-l`'s list.
- `portaudio` for PortAudio's default input as of startup, or `portaudio:<index|name>`
  for one device from `-l`'s list, in a build with the PortAudio backend. A name listed
  under several host APIs takes the one from `-l`'s host API column in front of it:
  `portaudio:directsound:<name>`.
- `loopback` or `loopback:<sink>` for what this host plays; see
  [Stream what this host plays](#stream-what-this-host-plays).
- `tone` and `null`, which need no sound card: `tone` streams a 440 Hz test tone, which
  checks the path to the server without a microphone, and `null` streams silence.

On a Linux desktop, prefer `pulse` or `pipewire` to a `hw:` name: the sound server shares
the card with other programs, where a `hw:` device is held exclusively.

The capture format is chosen once at startup: 48000 Hz, stereo, 16-bit if the device
takes it, otherwise the nearest it does take — a mono microphone is sent as mono. A sound
server converts, so a capture through `pulse` or `pipewire` always runs at 48000 Hz,
stereo, 16-bit. On macOS the rate is the one the device is currently set to, because
CoreAudio does not resample capture; change it in Audio MIDI Setup before starting. The
startup log and `sendspin-cli status` both show what was chosen:

```text
input: hw:1,0 (48000 Hz / 2 ch / 16-bit), streaming
```

A device that cannot be opened — a wrong name, a card another program holds, or a sound
server that is not running — stops the player at startup with an error naming it. A
device unplugged mid-stream, or a sound server that restarts, is logged and reopened when
it comes back; playback is not affected. A named PulseAudio source or PipeWire node is
never swapped for the default while it is away.

`tone` and `null` work in any build. A build without the PulseAudio or PipeWire backend
can still reach that server through ALSA's own PCMs: `--input alsa:pulse`,
`--input alsa:pipewire`. A PortAudio device plugged in or made default after startup is
not seen until `sendspin-cli` restarts.

### Stream what this host plays

`--input loopback` streams whatever this host plays through its default sink, such as a
browser or a desktop music app, to the server. It follows the default sink if it
changes. `--input loopback:<sink>` captures one sink instead:

```bash
sendspin-cli -n den --input loopback
sendspin-cli -n den --input loopback:alsa_output.pci-0000_00_1f.3.analog-stereo
```

`sendspin-cli -l` lists the sinks under **Loopback**. `loopback` uses PipeWire if it is
running and PulseAudio otherwise. The backend forms do the same: `pipewire:<sink>` and
`pulse:<sink>` capture a sink as well as a source, and a source of the same name wins.
`pulse:<sink>.monitor` still works.

On Linux the capture includes this player's own playback when it plays to the same sink,
so the server gets its own audio back. The player logs a warning at startup unless `-o`
names a different PulseAudio or PipeWire sink, or is `null` or `stdout`. Loop back a sink the player
does not play to.

On macOS 14.2 or later, `loopback` captures everything the Mac plays through a CoreAudio
process tap, and `loopback:<index|name>` captures one output device, numbered and named as
`-o coreaudio:` names it. Both leave out sendspin-cli's own playback, so a player on the
same Mac is never sent back to the server.

```bash
sendspin-cli -n den --input loopback
sendspin-cli -n den --input "loopback:MacBook Pro Speakers"
```

A virtual loopback device installed by another app is an ordinary input:
`--input "coreaudio:<device>"`. If `-o` plays into that same device, or into a Multi-Output
Device that includes it, the player logs a warning at startup, since the server would get its own audio back.

macOS asks once for **System Audio Recording**. It names the app sendspin-cli is started
from: the terminal, or `sendspin-cli` itself under `launchd`. If the answer is no, macOS
gives the tap silence rather than an error, so the player keeps running, and logs a
warning after ten seconds of nothing but silence. Allow it under **System Settings →
Privacy & Security → Screen & System Audio Recording → System Audio Recording Only**.
macOS does not ask again by itself after a refusal; `tccutil reset AudioCapture` makes it
ask on the next start.

### Microphone permission on macOS

macOS asks for microphone access the first time `--input` opens a CoreAudio or PortAudio
device, and `sendspin-cli` waits up to a minute for the answer. Started from a terminal,
the prompt names the terminal app, and the permission belongs to it; started by `launchd`,
it names the `sendspin-cli` executable. If access is denied the player stops at startup
and says so, rather than streaming silence. Grant it under **System Settings → Privacy & Security
→ Microphone** and start again. `tone` and `null` need no permission.

Two things to know:

- **Start it from Terminal.app the first time.** macOS only lets some apps ask for the
  microphone. From a shell hosted by an app that cannot — some third-party terminals and
  editors — macOS ends `sendspin-cli` with `Abort trap: 6` instead of prompting, right
  after the log line `asking macOS for microphone access`. This is macOS's doing and
  cannot be turned into an error message.
- **The permission belongs to the executable's path** when `launchd` starts it. A copy
  installed somewhere else is asked again, and `tccutil reset` does not know the binary,
  so a mistaken Don't Allow is undone only in System Settings.

## Logging and background operation

Run in the foreground with verbose diagnostics while investigating a problem:

```bash
sendspin-cli -d debug
```

Levels are `none`, `error`, `warn`, `info` (the default), `debug`, and `verbose`. One
level covers this player and the sendspin library together, and every line is
`<L> <tag>: <message>`, so filter after the fact:

```bash
sendspin-cli -d debug 2>&1 | grep ' mdns:'
```

For service management on Linux, prefer the supplied
[systemd service](Running-as-a-Service). For a supervisor without a journal, `-z`
detaches the process, `-f` writes the log to a file, and `-P` holds a locked pidfile:

```bash
sendspin-cli -z -P /run/sendspin-cli.pid -f /var/log/sendspin-cli.log
```

`-z` refuses `-o stdout` and warns without `-f`, which is where the log would
otherwise be lost. `SIGHUP` reopens the `-f` path, so `logrotate` can rotate it. These
three, along with `-l`, `--config`, `--help`, and `--version`, cannot come from a
config file.

## Buffering and audio format

`--buffer-ms` controls how much audio the output backend keeps queued, from 10 to 2000
(default 100). Raise it if a busy host produces clicks or dropouts.

`--output-delay <0-5000>` declares how much latency this endpoint's hardware adds
*after* the audio port, so the player hands audio over that much earlier. It is a
first-run default only: once a server or [`delay`](Controlling-the-Player) has set one,
the remembered value wins. `--static-delay` is still accepted as the old name.

`--audio-format <codec:rate:depth:channels>[,...]` lists preferred formats, comma-separated
in priority order. They go to the front of the advertised list in that order:

```bash
sendspin-cli --audio-format flac:48000:24:2,pcm:48000:24:2
```

This is a preference, not a restriction. Every other format the player normally
advertises still follows the listed ones, and a server uses the first format it can
encode, so it may still choose a later one. A single format works the same way.

The player refuses to start if any listed format is not among those it advertises for
the device, and the error names every one that is missing. Run `sendspin-cli -l` to see
what the device accepts.

## 5.1 and 7.1 output

On Linux the player plays a six- or eight-channel stream with each channel on its own
speaker. It offers those formats, as FLAC and PCM, after all its stereo formats: a server
that takes the first format it can encode stays on stereo, and one that knows about 5.1
and 7.1 can send them. The startup log shows what is offered:

```text
Advertising 193 formats for 'pulse': FLAC 2/6/8ch 16/24/32/8-bit @ 48000/44100/... Hz; ...
```

Whether they are offered depends on the output:

- `pulse` and `pipewire`: when the sink the player plays on, the one `-o` names or else
  the default, has six or eight channels itself. On a stereo sink the player stays
  stereo, so put the sound card on its 5.1 or 7.1 profile first, e.g.
  `pactl set-card-profile <card> output:hdmi-surround`. The sound server puts each
  channel on the speaker of the same name.
- ALSA: when the PCM takes six or eight channels without converting them, such as
  `surround51`, `surround71`, `hdmi:`, or `hw:` and `plughw:` on a card with that many
  outputs. They are offered at the rates and bit depths the PCM takes with that many
  channels, which on HDMI can be fewer than in stereo. The player reads the PCM's channel
  map and writes the channels in that order; without one it uses ALSA's own order. On a
  stereo card `default` and `plughw:` stay stereo: ALSA would play the first two channels
  there and drop the rest.
- `coreaudio`, `portaudio`, `null` and `stdout` stay stereo.

A stream's channels arrive in FLAC's order: front left, front right, center, LFE, rear
left, rear right, then side left and side right for 7.1.

For a device that plays channels on the wrong speakers, `--channel-map <speaker,...>`
names the speaker on each of its outputs, in the device's own output order:

```bash
sendspin-cli -o hw:2,0 --channel-map fl,fr,rl,rr,fc,lfe
```

The list is the six speakers of 5.1 (`fl`, `fr`, `fc`, `lfe`, `rl`, `rr`) or the eight of
7.1 (those and `sl`, `sr`), each once. The player then offers only that layout next to
stereo, and writes each of its channels to the output with that speaker: on ALSA instead
of reading the PCM's channel map, on `pulse` and `pipewire` by pairing the stream's
channels with the sink's in the order listed, not by name. On `pulse` the player reads the
sink's channels when it starts, so the map belongs to the sink that is the target then:
name it with `-o pulse:<sink>` to be sure. Stereo streams play as before. An output that
cannot play that many channels refuses to start.

## Identity

The client id a server files this player's volume, group, and pairing under is the public
half of a keypair the player generates on its first run and keeps in the
[state file](Configuration#the-state-file); `-n` is only the displayed name.
`sendspin-cli status` prints it. It cannot be chosen: `--id` is refused. Run two players on
one host with their own `--port`, `--state-dir`, and control socket — the state directory is
what gives each its own identity.

`--manufacturer` and `--product-name` set what the player reports to servers, for a
product that embeds this player and should be listed as itself.

## Pairing and unpaired access

Every connection is encrypted, and a server has to **pair** with the player before it may
play on it. A server that has not paired can still connect, but stays idle; the `trust` line
of `sendspin-cli status` reads `paired` or `unpaired` for the server connected now.
[Pairing a Player](Pairing-a-Player) walks through the two ways to pair.

`--allow-unpaired` (or `allow-unpaired = true`) lets any server on the network play without
pairing. It is off by default, and the player says so once at startup:

```
I cli: A server must pair with this player before it can play -- pass --allow-unpaired to let any server play
```

The Linux and Windows get-started scripts ask, defaulting to yes, and an unattended fresh
install turns it on. To require pairing again, set `allow-unpaired = false` in the config and
restart the player.

### Pairing from another system

The pairing token is for a system that pairs the player on your behalf, such as a script or
a platform that sets players up through a server's API. To pair by hand, use
[a code](Pairing-a-Player) instead.

The token carries this player's identity and a pairing secret in one `SP:…` string. Print
it on the player's host:

```console
$ sendspin-cli pair-token
SP:0TNMH6…
```

A server given the token connects and pairs with no further step on the player:

```
I cli: Pairing started with server lhYYqOOH80zi…
I cli: Paired with server lhYYqOOH80zi…
I cli: Connected server is paired
```

The token is the same every time, across restarts, for as long as the
[state file](Configuration#the-state-file) is kept. While no server is paired the player
also logs it once at startup, to the terminal or the journal, never to a `--logfile`:

```console
$ journalctl -u sendspin-cli | grep 'Pairing token'
```

**Treat the token like a password.** Anyone who has it can pair a server with this player.
It stops being logged once a server is paired, and it works whichever code method the player
offers.

### Pairing with a server on the same host

`--pairing-token-endpoint <address>:<port>` (or `pairing-token-endpoint =`) serves the token
over HTTP so a server on the same host can fetch it and pair without anyone copying it. On
Home Assistant OS that address is the hassio network's `172.30.32.1`:

```
pairing-token-endpoint = 172.30.32.1:8930
```

The player answers `GET /` with its token as plain text:

```
SP:0TNMH6…
```

and lists the role `_ohf_local_pairing@v1`, with `{"port": 8930}`, in its `client/hello` so a
server knows the endpoint is there and which port to ask. The role name is provisional.
Without the option nothing listens and no such role is advertised.

How it stays local:

- **It listens on one address only.** The address is required and must be a numeric IP; a
  wildcard (`0.0.0.0`, `::`) or a bare port is refused at startup. Pick an address only the
  server's host can reach, never the LAN address. The port must be 1024–65535, the range
  Music Assistant fetches from.
- **It answers only that address's own subnet, and this host.** The player looks up the
  network interface that holds the address and refuses, with `403` and before reading its
  request, any peer outside its subnet — `172.30.32.0/23` for Home Assistant OS's
  `172.30.32.1`, `127.0.0.0/8` for `127.0.0.1` — unless the peer's address is one of this
  host's own. That admits a server on the host network, such as Music Assistant on Home
  Assistant OS, whose connection is masqueraded to the host's LAN address on the way in. Another
  machine on the LAN that routes packets to the address is refused.
- **It serves only until a server pairs.** Once a server pairs the endpoint closes, even if
  the pairing record could not be saved, and a player that is already paired at startup
  neither listens nor advertises the role. To pair a further server, use
  `sendspin-cli pair-token`.
- **Anything on that subnet or this host can pair while it serves.** On Home Assistant OS that
  is every app on the hassio network and on the host network; on a loopback address it is every
  process on the host, other users' included, which `pair-token`'s owner-only control socket would not allow. Turn the option on
  only where those are trusted.
- **A request must name it.** The `Host` header has to be the endpoint's own address and
  port, compared as an address, so a web page that rebinds its hostname to that address gets
  no token. It reads at most 4 KiB of request head and never a body, and serves at most four
  connections at once, closing any beyond them.
- **The server decides where to fetch from.** It acts only for an unpaired player on an
  encrypted connection, fetches from the internal address it knows rather than one the player
  names, and refuses a token issued for a different client id.
- **The token stays out of the log.** Requests are logged at `debug` without it, and the
  startup line that otherwise prints it points at `sendspin-cli pair-token` instead.

If the address cannot be bound, or no interface holds it, the player exits rather than
advertising a port nobody serves.

## Stream hooks

`--hook-start` and `--hook-stop` run a shell command when a stream starts or stops,
which is useful for switching an amplifier or an indicator. The event's facts arrive in
the environment as `SENDSPIN_EVENT` and, where known, `SENDSPIN_SERVER_ID`,
`SENDSPIN_SERVER_NAME`, `SENDSPIN_SERVER_URL`, `SENDSPIN_CLIENT_ID`, and
`SENDSPIN_CLIENT_NAME`. Hooks never block playback, and a non-zero exit is logged as a
warning rather than failing the player. See
[Controlling the Player](Controlling-the-Player#the-player-driving-your-hardware-stream-hooks)
for the full behavior.

Treat hook commands as local configuration: they run with the permissions of the player
process.

## All options

Every option and config key is listed by:

```bash
sendspin-cli --help
```

Config keys are the long flag names without their dashes; see
[Configuration](Configuration#every-key).
