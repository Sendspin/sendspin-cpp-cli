# Controlling the Player

The player listens on a **Unix socket**, and the same binary is its own client:
`sendspin-cli pause` on the player's own host drives it, with no server and no controller
app in the loop.

```console
$ sendspin-cli status
name: living-room
client id: fLNgT-h015The-sALW0IVza7J0FThgDU1leu1MLDww4
server: Music Assistant (connected)
trust: paired
paired servers: 1
pairing: none
state: playing
stream: receiving
codec: flac
track: Nils Frahm - Says
album: Spaces
position: 2:05 / 9:03 (estimated)
group volume: 55
group: Living room
repeat: off
shuffle: off
player volume: 80
output delay: 0 ms
note: state, position, repeat and shuffle are the server's last report; a server that does not resend them after a change will show stale values here
output: default (48000 Hz / 2 ch / 16-bit)

$ sendspin-cli pause
$ sendspin-cli vol 40
$ sendspin-cli seek-rel -30000
$ sendspin-cli delay 250
```

**The subcommand comes first, before any flag** — `sendspin-cli vol 50 --port 9000`, never
`sendspin-cli --port 9000 vol 50`. `argv[1]` is split off before the flag parser runs, which
is also what lets `seek-rel -5000` be an offset rather than a flag cluster.

## Every subcommand

| Command | Argument | What it does |
|---|---|---|
| `status` | | what this player and its group are doing — **answered locally** |
| `status-kv` | | `status` as `key=value` lines, for scripts and the TUI — **answered locally** |
| `watch` | | `status-kv`, then again each time it changes, until the player stops — **answered locally** |
| `tui` | | the [terminal remote](Using-the-TUI); it runs in your terminal, not over the socket |
| `play` | | resume or start playback |
| `pause` | | pause playback |
| `stop` | | stop playback |
| `next` | | skip to the next track |
| `prev` | | skip to the previous track |
| `vol` | `<0-100>` | set the **group** volume |
| `mute` | `on\|off` | mute or unmute the group |
| `seek` | `<ms>` | seek to an absolute position |
| `seek-rel` | `<+/-ms>` | seek by an offset; negative goes backwards |
| `repeat` | `off\|one\|all` | set the repeat mode |
| `shuffle` | `on\|off` | turn shuffle on or off |
| `switch` | | move this player through the groups available to it |
| `pair-token` | | print this player's pairing token — **answered locally** |
| `pair` | `confirm\|cancel` | allow or refuse a pairing attempt that is waiting — **answered locally** |
| `player-vol` | `<0-100>` | this player's **own** volume — **answered locally** |
| `player-mute` | `on\|off` | mute or unmute this player alone — **answered locally** |
| `delay` | `<0-5000>` | this endpoint's output delay — **answered locally** |
| `input-metadata` | `<json>\|clear` | what the `--input` audio is, reported to the server — **answered locally** |

Twelve of those go out to the server as `controller@v1` commands. Nine never leave the host
as commands:
`status`, `status-kv` and `watch`, formatted from the daemon's own view, `player-vol` and
`player-mute`, which set this player's own level, `delay`, which drives this endpoint's own
player role, `input-metadata`, which goes out in this player's own source state (see
[Describe what the input plays](Advanced-Usage#describe-what-the-input-plays)), `pair`, which is [Pairing a Player](Pairing-a-Player), and `pair-token`, which is
[Pairing from another system](Advanced-Usage#pairing-from-another-system). `tui` sends
nothing of its own: it is a screen that sends the others for you.

## Three that are easy to misread

**`vol` is the *group* volume, not this box's output level.** It goes to the server, which
spreads it across every player in the group and clamps it per player. It does not change
only this box, which is why `status` prints `group volume` and `player volume` as two named
lines rather than one ambiguous `volume:`. `player-vol` is this box's own level: it is applied
here, published to the server, remembered across restarts, and `status` then reads
`player volume: 30 (set on this player)`. `player-mute` does the same for mute. Under
`--fixed-volume` both are refused with exit status `2`.

**`switch` is not a source selector.** Per the spec's switch cycle it re-homes this client
between the groups available to it. It sits next to `play` and `pause` and means something
quite different.

**`delay` really is this endpoint's own**, and its direction is the opposite of what the
name suggests. It is not "play this speaker later"; it is "my gear is *already* this far
behind". The sync task **subtracts** the figure from every chunk's timestamp, so the player
hands audio to the device that much **earlier** and the sound lands on the timestamp the
server meant. If this speaker sounds 250 ms late against the rest of the group:

```console
$ sendspin-cli delay 250      # my amp adds 250 ms, so hand audio over 250 ms early
$ sendspin-cli status | grep 'output delay'
output delay: 250 ms
$ sendspin-cli delay 0        # off again
```

It works with **no server connected**, it is **remembered across restarts** (the spec
requires that of a client), and the player still tells the server, which needs it to work
out how far ahead to send audio. Out-of-range values are refused rather than clamped.
Changing it mid-stream re-times chunk scheduling, so expect a brief resync — set it while
stopped where you can.

The long version of all three is in
[Every subcommand](Controlling-the-Player#every-subcommand) above, and in
`sendspin-cli --help`.

## Reading `status`

**Four fields are the server's word and can lag what is true**: `state`, `position`,
`repeat` and `shuffle` all come from the server's last report, and the spec does not oblige
it to resend them after acting. Observed against a real server, `shuffle` read `off` for
minutes while it was demonstrably shuffling. If you have just changed something and the
figure has not moved, that is the likely reason — not a failed command. The `note:` line
above `output:` says so, and appears whenever a server is connected.

- **`position` says `(estimated)` while playing**, because the library interpolates forward
  from the last progress the server sent. After a seek the server does not re-report, the
  estimate drifts by however far you jumped. Paused, it is the server's own snapshot and
  carries no marker.
- **`pairing` is `none` unless a server is pairing right now.** While one is, a
  `pairing code` or `pairing window` line follows it; see [Pairing a Player](Pairing-a-Player).
- **`player volume` is the gain this box's output is applying**, and says
  `(default; no server has set it)` until a server sends a volume command — which is how you
  tell "nobody has set this" from a server that chose full output. Under `--fixed-volume` it
  reads `100 (fixed; the server cannot set it)`: the output plays at full gain, unmuted, the
  server is offered neither volume nor mute, and a volume remembered from an earlier run is
  kept but ignored until the flag is dropped. `vol` and `mute` still address the group.
  With `--alsa-mixer` it starts at the level the hardware control was already at, marked
  `(read from the hardware mixer at startup)`, until the server sends a volume of its own. A
  later change made outside the player — in alsamixer, `amixer`, or by a hardware knob — is
  picked up and reported, so a controller keeps showing the real level.
- **`state` and `stream` are different facts.** `state` is the *group's* transport state.
  `stream` is whether audio is arriving at *this* endpoint — a player dropped from the group
  loses it while the group plays on. A `stream: receiving` line with **no format after the
  device name** means the device refused the stream's format and its audio is being
  discarded; the log says so loudly at the same moment.
- **`album`, `group` and `codec` appear only when known.** `album` follows `track`, `group`
  is the name the server gave the group, and `codec` (`flac`, `opus` or `pcm`) is shown only
  while `stream` is `receiving`.
- **`input` appears only with `--input`.** It names the capture device and its format, then
  `streaming` while the server has the source started and `idle` otherwise.

## Status for scripts

`status` is written for people. `status-kv` prints the same facts as `key=value` lines for
programs:

```bash
sendspin-cli status-kv | grep '^title='
```

The rules:

- One `key=value` per line, in the fixed order below. The first line is `version=1`.
- The value runs to the end of the line, so it may contain `=` and spaces. A carriage return
  or newline inside a value (a track title, say) becomes a space.
- Booleans are `0` or `1`. An unknown or absent value is empty: `position_ms=` means no
  position has arrived, which is not the same as `position_ms=0`.
- There is no timestamp. Time a position from when you received the reply.
- **Keys are added, never renamed or removed** within a `version`. Ignore keys you do not
  know. A change that breaks that bumps `version`.

| Key | Value |
|---|---|
| `version` | the format version, `1` |
| `name` | the player's name |
| `client_id` | the public key servers know this player by |
| `connected` | `1` with a completed server handshake |
| `server_name` | the server's name, empty when not known |
| `server_id` | the server's id |
| `trust` | `paired`, `unpaired`, or empty while not connected |
| `paired_servers` | how many servers have a stored pairing |
| `pairing_server_id` | the server a pairing is in progress with, else empty |
| `pairing_code` | the dynamic pairing code on show, else empty |
| `pairing_window` | `1` while an attempt waits for `pair confirm` |
| `last_pairing_attempt` | the number of the last attempt, `0` for none |
| `last_pairing_outcome` | empty, `paired`, `failed` or `abandoned` |
| `last_pairing_server_id` | the server of that attempt |
| `last_pairing_reason` | why it failed, empty otherwise |
| `state` | the same word the `state:` line prints: `playing`, `paused`, `unknown`, or `playing (speed N/1000)` |
| `streaming` | `1` while audio is arriving at this endpoint |
| `codec` | `flac`, `opus`, `pcm` or `unsupported`; empty when not streaming |
| `sample_rate` | the output's sample rate in Hz, empty before it is configured |
| `channels` | the output's channel count, empty before it is configured |
| `bit_depth` | the output's bit depth, empty before it is configured |
| `title` | the current track's title |
| `artist` | the current track's artist |
| `album` | the current track's album |
| `position_ms` | the server's last position report; empty when none |
| `duration_ms` | the track's length; `0` for a live stream, empty when unknown |
| `group_state_known` | `1` once the server has sent controller state |
| `group_volume` | the group volume, empty until known |
| `group_muted` | the group mute, empty until known |
| `group_name` | the group's name, empty when unknown |
| `repeat` | `off`, `one` or `all`; empty until known |
| `shuffle` | the group's shuffle; empty until known |
| `player_volume` | the gain this endpoint is applying, 0-100 |
| `player_muted` | `1` when this endpoint is muted |
| `player_volume_source` | `default`, `restored`, `server`, `fixed`, `hardware` or `local` |
| `output_delay_ms` | this endpoint's output delay |
| `output` | the output device's name |
| `input` | the `--input` device, empty without one |
| `input_streaming` | `1` while the server has the input stream open |
| `input_signal` | `present`, `absent`, or `unknown` while waiting for a reading; empty without `--signal-threshold` |

### Following changes with `watch`

Instead of asking with `status-kv` again and again, a program can run `watch` (or send the line
`watch` on the control socket) and keep the connection open:

```bash
sendspin-cli watch
```

- The reply starts with `ok` and the current `status-kv` block. Every block ends with an empty
  line.
- A new block follows each time a value other than `position_ms` changes, for example the
  group volume set from Music Assistant. `position_ms` moves on its own while a track plays,
  so it never sends a block by itself; each block still carries the position at that moment.
- The player looks for changes every 100 ms.
- A `watch` connection counts towards the 8 control connections a player takes. One that does
  not read what it is sent is closed once 64 KiB are waiting.
- `watch` runs until the player closes the connection, then exits with `6`. A player older than
  `watch` answers with exit status `2`.

## Finding the socket

The default is `$XDG_RUNTIME_DIR/sendspin-cli-<port>.sock`, mode `0600`, where `<port>` is
`--port`. The port is in the name so two players on one host each get their own — **so a
subcommand needs the same `--port` as the player**, or an explicit `--control-socket`:

```bash
sendspin-cli --port 9000 &                                 # this player's socket carries 9000
sendspin-cli status --port 9000                            # ...so its subcommands need it too
sendspin-cli status --control-socket /run/user/1000/sendspin-cli-9000.sock   # or name it
```

**Under the systemd system unit**, both change. A system unit has no `$XDG_RUNTIME_DIR`, so
the unit passes `--control-socket /run/sendspin-cli/control.sock`, and the socket belongs to
the unprivileged `sendspin-cli` account the unit runs as, at mode `0600`. Root is what
connects to it, not being subject to the mode:

```bash
sudo sendspin-cli status --control-socket /run/sendspin-cli/control.sock
```

Put `control-socket = /run/sendspin-cli/control.sock` in `/etc/sendspin-cli.conf` and the
flag becomes unnecessary. The `sudo` is still needed. Why the daemon ignores that same key
while its subcommands read it is [Configuration](Configuration)'s precedence rule.

**On macOS the default works with nothing set**, because there is no `$XDG_RUNTIME_DIR`
there either and the path comes from the per-user directory under `/var/folders` that
launchd already provides. There is deliberately **no `/tmp` fallback anywhere**: `/tmp` is
world-writable, and a socket there would let any local user pause your music.

## Exit status is the interface for scripts

| Status | Means |
|---|---|
| `0` | sent, or answered locally (`status`, `status-kv`, `player-vol`, `player-mute`, `delay`, `pair-token`, `pair`); `watch` ends with `6` when the player closes the connection |
| `1` | the command line did not parse (`vol 500`, `delay 5001`) |
| `2` | the player refused the argument (a `seek` past the server's `seek_max_ms`) |
| `3` | **nothing is listening on that socket** — no player, or the wrong `--port` |
| `4` | the player is up but has **no server connection** |
| `5` | the server does not offer that command |
| `6` | the exchange broke down |

`3`, `4` and `5` are kept apart because they call for three different actions: start the
daemon, connect it to a server, or stop asking for a command this server does not offer. `4`
and `5` especially — a dropped connection *empties* the server's advertised command list, so
collapsing them would answer "pause is not supported" when the truth is that nothing is
connected.

`status`, `player-vol`, `player-mute`, `delay`, `pair-token` and `pair` are never refused by
any of them: nothing about them is sent, so a missing connection is no obstacle. A
disconnected player is exactly when reading `status` is worth doing.

```bash
if ! sendspin-cli status >/dev/null 2>&1; then
    case $? in
        3) echo 'no player running there' ;;
        *) echo 'something else' ;;
    esac
fi
```

## Driving it without this binary

Connect, send one line, read until the player closes. The first line back is `ok` or
`error <kind>: <reason>`; a `status` payload follows the `ok`. One command per connection.

```console
$ printf 'status\n' | socat - UNIX-CONNECT:/run/user/1000/sendspin-cli-8928.sock
ok
name: living-room
...
```

An argument travels as one word: whitespace, control bytes and `%` in it are sent as `%XX`,
which the player decodes. Only `input-metadata` ever needs it.

The socket is polled from the main loop rather than from a thread, so a request round-trips
in up to 10 ms. That is a deliberate trade — the library calls behind it are documented
main-thread-only, and a reader thread would be a data race.

## The player driving *your* hardware: stream hooks

The control channel is you driving the player; `--hook-start` and `--hook-stop` are the
player driving whatever sits around it. Each runs a shell command — through `/bin/sh -c`,
so pipes and `&&` work — when a stream starts and when it stops: the amplifier relay, the
light, the notification.

```bash
sendspin-cli -o hw:1,0 \
  --hook-start 'amixer -c 1 set Master unmute' \
  --hook-stop  'amixer -c 1 set Master mute'
```

The event's facts arrive in the environment, in the same vocabulary the Python
`sendspin-cli` uses — a hook script written against one runs unchanged against the other:
`SENDSPIN_EVENT` (`start` or `stop`) always, and `SENDSPIN_SERVER_ID`,
`SENDSPIN_SERVER_NAME`, `SENDSPIN_SERVER_URL` (`-s` runs only, and the URL this run
dialled rather than a statement about which server answered — see below),
`SENDSPIN_CLIENT_ID` (the id `status` prints) and `SENDSPIN_CLIENT_NAME` where known. An
unknown is left *unset* rather than exported empty, so `[ -n "$SENDSPIN_SERVER_ID" ]`
means what it says. A stop event carries the same server facts as the start it pairs
with — gathered when the stream started, because a stream usually ends when its
connection goes and there is nothing left to ask by then.

`SENDSPIN_SERVER_URL` is the one to read carefully: it is the URL this run dialled, not
which server answered. A lost connection clears it, and when discovery chose the server it
is exported only if the stream arrived from the server it dialled. On a literal `-s URL`
run the rest is out of the player's reach: `-s` leaves the inbound listener up, and a
server that dials *in* while that attempt is outstanding or has failed is a connection the
player cannot tell from its own — the library reports that one is up, not where it came
from. Read `SENDSPIN_SERVER_ID` when a hook has to be certain which server it is acting
on.

The hook never blocks playback: it is spawned and reaped from the main loop, its output
goes to the log, and a non-zero exit is a `W hook:` warning rather than a player failure.
Hooks run one at a time, in event order — a start hook that runs long cannot finish after
its own stream's stop hook and leave the amplifier on. While one runs, only the newest
event waits: a stop superseded by a start while an earlier hook is still running is
skipped entirely, since the hardware should end in the final state rather than replay a
stale one — a hook that *counts* events rather than setting state will see such flapping
coalesced away, and each skipped event is a `D hook:` line in the log.
Stopping the player while a stream is playing runs the stop hook before it
exits — beside a start hook that has still not finished, if it comes to that — so
`systemctl stop` switches the amplifier off rather than leaving it on. The hook is handed
nothing of the player's but that output stream — every other descriptor is closed and
SIGPIPE is back at its default — so `something | head -1` behaves as it would in any other
shell, and a slow hook cannot sit on the port a restart needs.
It fires on the stream lifecycle — for exactly as long as `status` says
`stream: receiving` — so a stream whose format the device refused still switches the
amplifier: audio is arriving either way. Both flags can also come from the config file, as
`hook-start` and `hook-stop`.

## Next

- [Configuration](Configuration) — making `control-socket` stick
- [Running as a Service](Running-as-a-Service)
- [Troubleshooting](Troubleshooting) — what exit `3` usually means
