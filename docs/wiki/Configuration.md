# Configuration

Two files. **One you write and the player only ever reads**, and **one the player writes and
you never need to touch.** The split is deliberate: a daemon that rewrote its own config
would destroy the comments and the ordering you put there, and a config the daemon could not
write would have nowhere to record a volume.

## The config file

Anything you would otherwise type on the command line. **Keys are the long flag names
without their dashes**, one `key = value` per line, and a value is exactly the string that
flag would have been given — so `sendspin-cli --help` is this file's reference rather than a
second document to keep in step with it.

```ini
# /etc/sendspin-cli.conf
name = kitchen
output = hw:1,0
buffer-ms = 250
output-delay = 40
control-socket = /run/sendspin-cli/control.sock
```

An annotated example is installed at `/usr/share/doc/sendspin-cli/sendspin-cli.conf.example`
by the packages and `/usr/local/share/doc/sendspin-cli/sendspin-cli.conf.example` by the
tarball, with every line commented out. **A package install already has it as
`/etc/sendspin-cli.conf`**, so just edit that. After a tarball install, copy it:

```bash
sudo cp /usr/local/share/doc/sendspin-cli/sendspin-cli.conf.example /etc/sendspin-cli.conf
```

### Where it is looked for

The **first of these that exists is read whole**, and nothing below it is merged over the
top:

1. `--config <path>` — **fatal if it cannot be read**, because you named it. Falling back
   would start a player on options nobody chose.
2. `$XDG_CONFIG_HOME/sendspin-cli/config`
3. `$HOME/.config/sendspin-cli/config`
4. `/etc/sendspin-cli.conf`

On Windows, the search is `$XDG_CONFIG_HOME/sendspin-cli/config`, then
`%APPDATA%\sendspin-cli\config`, and there is **no system-wide file**: unlike `/etc`, any user
can create files under ProgramData, so a config there could not be trusted by a player running
as someone else. `--config NUL` is Windows' `--config /dev/null`.

Finding none is silent and normal. There is no `--no-config` flag — `--config /dev/null`
already does that.

### Every key

| Key | Same as | Value | Default |
|---|---|---|---|
| `output` | `-o`, `--output` | a device: `hw:1,0`, `default`, `coreaudio:2`, `portaudio:2`, `null`, `stdout` | `default` where ALSA is built in, else `coreaudio`, else `portaudio`, else `null` |
| `name` | `-n`, `--name` | the friendly name a controller shows | this host's name |
| `manufacturer` | `--manufacturer` | the manufacturer `client/hello` reports | `sendspin-cpp-cli` |
| `product-name` | `--product-name` | the product name `client/hello` reports | `sendspin-cli` |
| `server` | `-s`, `--server` | `<host>[:<port>]`, a `ws://` URL, or `mdns:[<name>]` | none — wait to be discovered |
| `port` | `--port` | the port this player's own WebSocket server listens on | `8928` |
| `input` | `--input` | a capture device to stream to the server: `default`, `hw:1,0`, `alsa:<device>`, `pulse[:<source>]`, `pipewire[:<node>]`, `coreaudio[:<device>]` on macOS, `portaudio[:<device>]`, `loopback[:<sink>]` (on macOS `loopback[:<device>]`), `tone`, `null`; see [Stream a microphone or line-in](Advanced-Usage#stream-a-microphone-or-line-in) and [Stream what this host plays](Advanced-Usage#stream-what-this-host-plays) | none — nothing is captured |
| `signal-threshold` | `--signal-threshold` | report a signal on `input` above this level, `-90` to `-1` dBFS; keeps the input open; see [Start and stop on a signal](Advanced-Usage#start-and-stop-on-a-signal) | none — the source reports `absent` |
| `buffer-ms` | `--buffer-ms` | audio the output backend keeps queued, 10–2000 | `100` |
| `audio-format` | `--audio-format` | preferred formats, comma-separated in priority order: `codec:rate:depth:channels[,...]`, e.g. `flac:48000:24:2,pcm:48000:24:2`; offered first in that order, with the rest of the advertised list still behind them, so a server that cannot encode them falls back — a preference, not a restriction; refuses to start if the advertised list does not carry every one — next to stereo it carries only the 5.1 and 7.1 the [output places](Advanced-Usage#51-and-71-output) — and an `opus` entry at anything but 48000/16 and at most 2 channels is refused outright | none — device-derived order |
| `channel-map` | `--channel-map` | the speaker on each output of a 5.1 or 7.1 device, comma-separated in the device's own output order, e.g. `fl,fr,rl,rr,fc,lfe`: `fl`, `fr`, `fc`, `lfe`, `rl`, `rr`, and `sl`, `sr` for 7.1. For a device that plays channels on the wrong speakers; only that layout is then offered next to stereo, and an output that cannot play it refuses to start. ALSA, PulseAudio and PipeWire outputs only; see [5.1 and 7.1 output](Advanced-Usage#51-and-71-output) | none — the output places the channels |
| `output-delay` | `--output-delay` | latency this endpoint's hardware adds after the audio port, 0–5000. `static-delay` / `--static-delay` is still accepted as the old name | `0` |
| `allow-unpaired` | `--allow-unpaired` | `true`/`false` — let a server that has not paired with this player play on it | `false` |
| `fixed-volume` | `--fixed-volume` | `true`/`false` — play at full volume, unmuted, and offer the server neither volume nor mute, for an output whose level is set elsewhere (a line-out into an amplifier). A remembered volume is kept but ignored, and returns once the key is dropped | `false` |
| `alsa-mixer` | `--alsa-mixer` | `<card>:<control>` — drive this ALSA hardware mixer for volume and mute instead of scaling the stream in software, e.g. `0:Master`. The value is mapped over the control's dB range on the curve `alsa-mixer-curve` selects, and the level the mixer is at when the player starts is what it reports and keeps until a server sends its own. A change made outside the player (alsamixer, `amixer`, a hardware knob) is reported to the server, and volume 0 silences the stream even when the control's floor is not silent. ALSA outputs only; a mixer that cannot be opened or set falls back to software gain. Contradicts `fixed-volume` | none |
| `alsa-mixer-curve` | `--alsa-mixer-curve` | `spec` or `cubic` — how volume maps onto the mixer's dB range. `spec` (default) is the perceived-loudness curve, amplitude `(v/100)^1.5`; `cubic` is the steeper curve Snapcast uses, whose inverse `100*10^(dB/60)` is alsamixer's slider position, so the two track each other. Needs `alsa-mixer` | `spec` |
| `release-device` | `--release-device` | `true`/`false` — close the output device at each stream end and reopen it at the next stream start, for an exclusive device such as an ALSA `hw:` DAC shared with other players (Squeezelite, AirPlay, Spotify). The trade-off: another app can take the device between streams, and the next stream is then discarded; each stream also pays a fresh open. ALSA and PortAudio only; other backends ignore it | `false` |
| `keep-output-alive` | `--keep-output-alive` | `0`-`3600` seconds — keep an ALSA output running on silence for this long after the last audio instead of stopping it at each stream end, for an HDMI or S/PDIF receiver that needs seconds to re-lock (and swallows the start of the next stream) whenever the digital signal stops. Once the window runs out the output stops, so the receiver can still go to standby. ALSA only; other backends and `release-device` ignore it | `0` (off) |
| `pairing-code` | `--pairing-code` | exactly 8 digits — a static code a server can pair with, confirmed each time with `sendspin-cli pair confirm`; replaces the 6-digit code the player otherwise shows. See [Pairing a Player](Pairing-a-Player#2-static-code) | none |
| `pairing-token-endpoint` | `--pairing-token-endpoint` | `<address>:<port>` — serve the pairing token over HTTP on this one internal address, e.g. `172.30.32.1:8930` on Home Assistant OS; the port must be 1024–65535. Served only to peers on that address's subnet or this host, until a server pairs; and advertise it for local pairing. A wildcard address is refused. See [Pairing with a server on the same host](Advanced-Usage#pairing-with-a-server-on-the-same-host) | none — nothing listens |
| `no-mdns` | `--no-mdns` | `true`/`false` — do not advertise `_sendspin._tcp` | `false` |
| `mdns-name` | `--mdns-name` | the instance label to advertise, when it should differ from `name` | `name` |
| `control-socket` | `--control-socket` | the Unix socket the subcommands talk to | `$XDG_RUNTIME_DIR/sendspin-cli-<port>.sock` |
| `no-control` | `--no-control` | `true`/`false` — bind no control socket at all | `false` |
| `state-dir` | `--state-dir` | where the player keeps what it remembers | `$XDG_STATE_HOME/sendspin-cli` |
| `hook-start` | `--hook-start` | a shell command run when a stream starts — an amplifier relay, a light | none |
| `hook-stop` | `--hook-stop` | the same, when a stream stops | none |
| `log-level` | `-d`, `--log-level` | `none`, `error`, `warn`, `info`, `debug`, `verbose` | `info` |
| `logfile` | `-f`, `--logfile` | write the log here instead of to stderr | stderr |
| `pidfile` | `-P`, `--pidfile` | hold this path as a locked pidfile | none |

The middle column is the point rather than a convenience: the key **is** the long flag name
minus its dashes, which is what makes `sendspin-cli --help` this file's reference. The six
that had a short flag first — `-o -n -s -P -f -d` — grew long spellings for exactly this
reason, so that one vocabulary covers both.

Booleans take `true`/`yes`/`on`/`1` or `false`/`no`/`off`/`0`. A line whose first non-blank
character is `#` is a comment; a `#` anywhere else is not, so a name or a path is free to
contain one. Where a key appears twice, the last one wins.

**A `server` URL that carries userinfo belongs here rather than on the command line — and it
does not authenticate anything.** `ws://user:token@host:8927/sendspin` is accepted, and the
`user:token` is dropped before the handshake: Sendspin authenticates in the handshake, not in
the URL, so nothing turns userinfo into an `Authorization` header. If a proxy in front of
your server wants HTTP Basic, this is not the way to give it to it — and the player accepting
a credential it cannot send is a wrong it owes a fix, not a feature to configure around.

Where it still matters is what gets written down. A URL typed at `-s` is in the process's
`argv`, which `ps` shows to **every** local user for as long as the player runs; in this file
it is protected by the file's own permissions, so `chmod 0600` and an owner is the whole of
the fix. The player also masks userinfo out of every line *it* writes — `Connecting to
ws://user:***@host:8927/sendspin` — but every line tagged `sendspin.*` is the library's own
and prints the URL in full, at the default log level. Treat the log of a `-s` run with
userinfo in it as sensitive either way.

**Five things cannot come from a file**: `-l`, `-z`, `--config`, `--help` and `--version`.
Run shape stays on the command line, and a config naming one is refused as an unknown key.
Excluding them is reversible; debugging a `daemonize` that came out of a file under systemd
is not.

### Precedence

**Command line > config file > built-in default**, per option rather than per file. `-n
bathroom` on the command line of a player whose config also sets `buffer-ms` overrides only
the name.

That is why the system unit's own two flags win: `ExecStart` passes `--control-socket` and
`--state-dir`, so those two keys in a config file are **silently ignored** by the service.
Setting `control-socket` to the unit's path is still worth doing — it is what lets a
*subcommand* find the socket with no flags.

### It refuses rather than guessing

A configured value is validated by exactly the code that validates a typed one, with the
same message and the line to go and fix:

```console
$ sendspin-cli
error: /etc/sendspin-cli.conf:4: invalid --buffer-ms '5' -- expected 10-2000
```

An unknown key, or a line that is not `key = value`, is refused the same way — and a file
that exists and does not parse stops the run rather than falling through to `/etc`. A
silently ignored typo is the failure mode this whole surface exists to avoid. `--help`,
`--version` and `-l` short-circuit above all of it, so a broken config cannot stop `--help`
from telling you how to fix it.

Under systemd that means a bad config is a unit that fails and is retried every five
seconds, naming the file and the line in the journal each time. See
[Troubleshooting](Troubleshooting).

**Two keys parse and then fail under the shipped unit.** `logfile` and `pidfile` pointing
anywhere but `/run/sendspin-cli` or `/var/lib/sendspin-cli` are refused by
`ProtectSystem=strict` — `Read-only file system`, loudly, on every restart. Neither is the
shape for a unit whose stderr journald already has. See
[Running as a Service](Running-as-a-Service#what-is-hardened).

The full argument, including why the search does not merge layers, is in
[Where it is looked for](Configuration#where-it-is-looked-for) above.

## The state file

The other half: what the player remembers **for itself**, across restarts. You do not write
this one.

```ini
# Written by sendspin-cli. Edits are overwritten.
blob-keypair = 407f…
blob-output_delay = 7701
blob-pairing_psk = 9afb…
last-server = 7f3a…
muted = true
volume = 42
```

| Key | What it is |
|---|---|
| `blob-keypair` | this player's private key. Its public half is the client id servers know the player by, so **losing it makes this a new, unpaired player** |
| `blob-pairing_psk`, `blob-rec_*`, `blob-last_played` | the pairing secret, one record per paired server, and the server that played last |
| `blob-output_delay` | this endpoint's output delay. The spec **requires** a client to persist it |
| `volume`, `muted` | the gain and mute the output was last told to apply. RECOMMENDED by the spec |
| `last-server` | the server id, which mDNS discovery uses to break a tie between candidates |

The `blob-` keys are the sendspin-cpp library's own data, hex-encoded and opaque to the
player. **The file holds secrets** — treat it like an SSH private key, and do not copy it
between machines unless you mean to move the player's identity with it.

A state file written by 0.3.0 or earlier is upgraded in place: its `static-delay-ms` becomes
`blob-output_delay` once, and `last-server-hash` is dropped.

It lives at `$XDG_STATE_HOME/sendspin-cli/state`, then
`$HOME/.local/state/sendspin-cli/state` (on Windows, `%LOCALAPPDATA%\sendspin-cli\state`,
readable by you alone), and **`--state-dir <dir>` overrides both** — a
systemd *system* unit has neither variable and is handed `/var/lib/sendspin-cli` by
`StateDirectory=`. With none of the three the player still runs and simply remembers
nothing — which now includes its identity, so every run is a new, unpaired player to a
server, and the player warns about it at startup.

Under the unit the directory and the file belong to the unprivileged `sendspin-cli` account,
and a `/var/lib/sendspin-cli` left root-owned by an earlier root-run version needs nothing
done to it — `StateDirectory=` chowns a directory it finds as well as one it creates, so what
was remembered carries over. See
[Running as a Service](Running-as-a-Service#upgrading-from-a-version-that-ran-as-root).

Writes go through a temporary, an `fsync` and a `rename` at mode `0600`, so a player that
loses power mid-write leaves either the old file or the new one and never half of either.

**Two players on one host share this file** unless you give each its own `--state-dir`. They
already need different `--port`s; give them different state directories too, or they share
one identity and the second one to save its volume overwrites the first's.

### `output-delay` versus a remembered delay

`output-delay` in the config is a **first-run default, not an override**. The library prefers
whatever the state store remembers and reads the config value only when there is nothing
remembered — exactly as a restored volume beats the sink's default. So once a server or
`sendspin-cli delay` has set one, the remembered value wins every run after and the config
key is inert. Nothing in the log names which of the two won, so `sendspin-cli status` is
where you read the value actually in force.

Three things can set it: a server's `set_output_delay`, the `delay` subcommand, and this key
on a first run with nothing yet remembered. To make the config value take again, remove the
state file.

## Applying a change

The player reads its config once, at startup. There is no reload signal:

```bash
sudo systemctl restart sendspin-cli
```

`SIGHUP` reopens the `-f` logfile and nothing else — that is for `logrotate`, not for
configuration.

## Next

- [Controlling the Player](Controlling-the-Player) — what you can change without a restart
- [Running as a Service](Running-as-a-Service) — the two flags the unit passes, and why
- [Troubleshooting](Troubleshooting)
