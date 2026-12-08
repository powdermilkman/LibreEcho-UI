# LibreEcho-UI API Reference

Complete reference for the `/api/v1/` HTTP API.

## Authentication

| Header | Purpose |
|--------|---------|
| `Authorization: Bearer <token>` | Required for LAN access (if enabled) |
| `X-LibreEcho-CSRF: <token from GET /api/v1/config>` | Required for all state-changing requests; generated per daemon boot |
| `X-LibreEcho-Confirm: confirm-device-action` | Required for destructive actions |
| `Origin: http://<host>` | Required for CORS (if `--allowed-origin` set) |

When a private users file is supplied with `--users-file`, use `POST
/api/v1/auth/login` with a username and password to receive a short-lived
in-memory bearer session. `GET /api/v1/auth` checks the current session and
`POST /api/v1/auth/logout` invalidates it. User records contain only a username,
salt and SHA-256 password digest; the users file is never returned by the API.
Failed user logins are rate limited after five attempts in a 60-second window.

When the users file is absent, the API reports `authentication: bootstrap-required`
and the root page becomes the first-run account setup page. `POST
/api/v1/auth/bootstrap` accepts `username`, `password`, and `password_confirm` and
creates the first account atomically. The endpoint is one-shot: once it succeeds,
normal authentication is immediately required and the response includes a session
token for the new account.

Authenticated administrators can manage local accounts with `GET /api/v1/auth/users`,
`POST /api/v1/auth/users`, and `DELETE /api/v1/auth/users/{username}`. The last
remaining user cannot be removed. Passwords are never returned by these endpoints.

The development image may explicitly use `--allow-insecure-lan`, but that only
relaxes the Origin check. It does not disable configured user or bearer-token
authentication.

## Response Format

All responses use the same envelope:

```json
{
  "ok": true|false,
  "data": { ... },
  "error": {
    "code": "not_supported|invalid|io|busy|auth|update_rejected",
    "reason": "Optional sanitized machine-readable reason",
    "message": "Human-readable description"
  }
}
```

## Endpoints

For `POST /api/v1/system/update/upload`, a rejected installer response may include
`error.reason`, a bounded token containing only lowercase letters, digits, `_`, and
`-`. For example, `current_slot_not_confirmed` identifies the installer check
that refused the package; the field is omitted when the helper emits no `ERROR:`
token. `manifest_update_channel_mismatch` also receives a channel-specific human
message.

### Device telemetry

#### GET /api/v1/light

Returns ambient-light telemetry from the TSL2540 vendor driver. `available` is
false when no usable sensor is present; `lux` and `calibrated_lux` may be `0`
for a dark room. `bus` reports the actual detected I²C device, such as
`i2c 0-0039` or `i2c 1-0039`. Unsupported methods, including `HEAD`, return
`405`; a backend without this sensor returns `501`.

**Response:**
```json
{
  "ok": true,
  "data": {
    "available": true,
    "lux": 95,
    "calibrated_lux": 95,
    "visible": 93,
    "infrared": 190,
    "gain": 64,
    "integration_us": 346368,
    "auto_gain": false,
    "powered": true,
    "driver": "tsl2540",
    "bus": "i2c 0-0039"
  },
  "error": null
}
```

### System Status

#### GET /api/v1/setup

Returns first-boot setup defaults and the connectivity prerequisites needed by
the setup page. The response remains available during a degraded Linux boot
when audio, network, or wake-word companion services are unavailable.

`vendor_firmware.state`, `verification`, `source_layout`, and `error` mirror
the bounded boot-time vendor-import status. `force_next_boot` reports whether
the one-shot compatibility marker is pending, and `wlan0_registered` reports
whether the kernel currently exposes the Wi-Fi interface. A degraded wake-word
adapter returns the valid fallback `wake_word: "LibreEcho"`.

```json
{
  "ok": true,
  "data": {
    "wake_word": "Alexa",
    "vendor_firmware": {
      "state": "ready",
      "verification": "hash-pinned",
      "source_layout": "etc/firmware",
      "error": "none",
      "force_next_boot": false
    },
    "wlan0_registered": true
  },
  "error": null
}
```

#### POST /api/v1/setup

On the Linux backend, setup and Wi-Fi connection run in a single bounded
configuration worker. Reads remain available. Concurrent API mutations return
HTTP 409 (`busy`) until the worker finishes; retry them afterwards. Authentication,
CSRF and Origin checks still apply. Successful setup becomes visible to the parent
from the durable completion marker and saved setup fields, without replacing live
sessions. Mock-backend operations remain synchronous and in-process.

Validates and applies the first-boot hostname, initial volume, Wi-Fi profile,
wake-word preferences, and privacy choices. Hostname, audio, Wi-Fi, and durable
configuration failures abort the transaction with stage-specific errors.

`timezone` (POSIX TZ string) and `timezone_name` (IANA name) are optional;
the wizard sends the browser's zone. They follow the rules of
`PUT /api/v1/system/timezone`; `timezone_name` without `timezone`, or an
invalid value, is rejected with 400. Without them the device keeps UTC.

Wake-word support is optional: if its companion service returns
`LE_NOT_SUPPORTED`, setup continues, the submitted `wake_word` and
`wake_sensitivity` are still written to the canonical configuration, and the
boot-time restore retries them when the service becomes available. Other
wake-word errors abort setup. The bundled image currently exposes `Alexa` as
the supported first-run wake model. After settings and Wi-Fi are committed,
setup synchronously invokes the no-argument `/usr/local/sbin/libreecho-reconcile-features`
helper and waits for `/run/libreecho/startup-ready`. A reconciliation or
readiness failure returns `503` and leaves the setup-completion marker unwritten,
so setup remains retryable. Wi-Fi credentials are passed to the network
adapter for association but are never returned by the API or written to the
web configuration. The successful response includes the best-known `ip`; the
completion page uses the device's HTTP port `8080` for both the primary `<ip>`
LAN link and the separate `<hostname>.local` mDNS alternative. It must not copy
a host-side ADB forwarding port or reverse-proxy port from the setup page's
visible origin into normal user-facing device links. The `.local` name depends
on client mDNS support, so the IP link remains available.

#### POST /api/v1/setup/vendor-import-force-next-boot

Schedules one forced, owner-local firmware import for the next boot. This
endpoint creates only the mode-`0600` one-shot marker; it does not reboot the
device. The import remains structurally checked but is reported as
`forced-unverified`, never hash-pinned.

The request requires normal authentication, `X-LibreEcho-CSRF`, and this exact
confirmation body:

```json
{ "confirm": "force-unverified-owner-local-import" }
```

A successful response reports `force_next_boot: true`,
`reboot_required: true`, and `verification: "forced-unverified"`. An absent or
incorrect confirmation returns `400`; non-Linux backends return `501`; and a
marker write failure returns `503`.

#### GET /api/v1/status

Returns system health and telemetry. `light_lux` is the current ambient-light
reading in lux, or `-1` when no usable sensor is present; `0` is a valid dark-room
reading.

**Response:**
```json
{
  "ok": true,
  "data": {
    "backend": "linux",
    "simulated": false,
    "uptime_seconds": 3600,
    "cpu_percent": 15,
    "cpus": {
      "count": 4,
      "cores": [
        { "id": 0, "online": true, "utilization_percent": 12, "frequency_khz": 1300000 }
      ]
    },
    "memory_percent": 45,
    "memory_used_mb": 450,
    "memory_total_mb": 1000,
    "storage_percent": 30,
    "storage_used_mb": 2400,
    "storage_total_mb": 8000,
    "storage_available": true,
    "storage_state": "filesystem",
    "temperature_c": 42,
    "light_lux": 95,
    "device_state": "online"
  },
  "error": null
}
```

When the recovery image has only its in-memory root filesystem mounted, the
API reports `storage_available: false`, `storage_percent: null`, and
`storage_used_mb: null`. It may still report the raw eMMC capacity in
`storage_total_mb` with `storage_state: "block-device-unmounted"`; this is
capacity information, not a claim about used space.

#### GET /api/v1/device

Returns device information.

**Response:**
```json
{
  "ok": true,
  "data": {
    "name": "LibreEcho",
    "hostname": "libreecho",
    "room": "Kitchen",
    "model": "LibreEcho device",
    "serial": "unavailable",
    "os_version": "LibreEcho OS",
    "kernel": "6.1.x",
    "hardware_revision": "adapter pending",
    "backend": "linux",
    "audio": {
      "capture": {
        "rate_hz": 16000,
        "raw_channels": 9,
        "microphones": 7,
        "transport_channels": 2,
        "format": "pcm_s24_3le",
        "valid_bits": 16,
        "beamforming": "12 fixed superdirective beams on mics 0, 1, 3 and 4 with SNR-based beam selection",
        "high_pass_hz": 80,
        "digital_gain": "4.0x",
        "response": "flat within 0.5 dB, 200 Hz to 7 kHz",
        "noise_floor_dbfs": -65.3,
        "thd_n_percent_max": 0.2,
        "clipping_from_input_amplitude": 16000
      },
      "output": {
        "rate_hz": 48000,
        "channels": 2,
        "format": "pcm_s16_le",
        "mixer_volume_range": "0-175, unity at 127",
        "buses": ["media", "system", "announcement", "alarm"]
      },
      "streaming": {
        "decoders": [],
        "available": ["sendspin", "bluetooth-a2dp"],
        "note": "no compressed-audio decoder on this image; Sendspin and Bluetooth A2DP provide streaming playback"
      }
    }
  },
  "error": null
}
```

`audio` describes what the hardware and this image can do; it is reference
information and none of it is settable here. Every member is optional: an older
daemon omits `audio` entirely and the mock backend does not synthesize one, so
clients must render what is present rather than assume a field exists.

`streaming.decoders` being empty is the meaningful case today — the device has
no compressed-audio decoder, so it cannot play a stream URL itself.
`streaming.available` lists how audio does reach it: already decoded, over
Sendspin and Bluetooth A2DP.

On supported devices, the first-boot hostname is platform-defined and can be
changed by the user. A selected hostname is stored in
`/data/libreecho/config/web-config.json` and takes precedence on later boots.
Device-specific identifiers are not included in public API examples.

#### GET /api/v1/local-services
#### PUT /api/v1/local-services

Persistent local services (#170): the owner's own programs under
`/data/libreecho/local/services`, run by the Platform supervisor once
`/data/libreecho/local/enabled` exists. GET returns
`{available, enabled, path_safe, state, services:[{name, state}], path}`:
`available` is whether this build has the supervisor, `path_safe` is false when
`/data/libreecho/local` is a symlink or not a directory, and `state` /
`services` come from the supervisor's status (`running`, `disabled`,
`not-running`, `skipped:boot-loop-guard`, `skipped:path-unsafe`; per service
`running`, `down`, `failed`, `exited:<code>`). Only names and states are
reported. PUT `{"enabled": true|false}` (a single top-level boolean, CSRF
required) creates or removes the marker; switching on creates the directory
layout (mode 0700) and clears the boot-loop guard. A symlinked or non-directory
root is refused with `409` and never followed.

`room` is the optional room this device is in, or `""` when unset.

#### PUT /api/v1/device

Set or clear the optional room (`{"room":"Kitchen"}`; `""` clears it). The room
is at most 48 bytes of UTF-8 on one line, without quotes or backslashes; other
input returns `400` and changes nothing. It is stored in `web-config.json`, so it
works whatever the assistant mode. The local assistant tells the model "The
device is in the Kitchen." on each turn, and in Home Assistant mode it is sent as
the ESPHome `suggested_area` when Home Assistant adds the device. Home Assistant
can also read and change it through the ESPHome **Room** text entity, which
writes the same field; this API reads the saved value, so the newest change
from either side is the one shown and kept. It is included
in configuration export and restored by import.

**Response:** device information (same as GET).

### Audio

#### GET /api/v1/playback

Returns the unit's unified playback state. `state` is one of `idle`, `playing`,
`paused`, `system`, `announcing`, or `alarm`; priority buses can overlap.
`paused` is Music Assistant only: its queue has stopped but still names a
track, and `play` resumes it. `source`
identifies the active integration when known. Track metadata is nullable
because not every sender or future integration supplies it.

```json
{
  "ok": true,
  "data": {
    "state": "playing",
    "source": "radio",
    "buses": {
      "media": true,
      "system": false,
      "announcement": false,
      "alarm": false
    },
    "metadata": {
      "available": true,
      "title": "Artist - Track title",
      "artist": null,
      "album": null,
      "station": "Groove Salad",
      "duration_ms": null,
      "position_ms": null,
      "artwork_url": null
    },
    "transport": {
      "play": false,
      "pause": false,
      "stop": true,
      "next": false,
      "previous": false,
      "reason": "A live radio stream can be stopped but not paused; starting it again rejoins the broadcast where it is now."
    }
  },
  "error": null
}
```

`source` is `radio` while radiod is streaming, and that answer comes from
radiod rather than from the audio engine's status file: radiod writes straight
onto the media bus, so it reporting a live player is a fact even when the
engine that writes the status file is not running.

`metadata.station` is the station's display name — the `name` from the stored
station list when the playing URL matches one, otherwise the `icy-name` the
stream sent about itself, and `null` when neither exists.

`metadata.title` for radio is the ICY `StreamTitle` the station interleaves
into the audio. It is `null` when the station sends no metadata at all, which
many do not: no title is derived from the URL or the station name to fill the
gap. `artist` and `album` are always `null` for radio — `StreamTitle` is one
free-text field, usually but not reliably `Artist - Title`, and splitting it on
a hyphen would invent structure the station never sent.

Music Assistant reaches the speaker over Sendspin (`source` is `sendspin`).
Its audio goes to the engine through the Sendspin sink rather than a media
bus, so the engine's status file never reports it; the state comes from
`sendspind` instead. `title`, `artist` and `album` are what Music Assistant
sent over the Sendspin metadata role. `duration_ms` and `position_ms` are the
track length and position in milliseconds, `null` when unknown, for a live
stream, and for every other source. `artwork_url` is
`/api/v1/playback/artwork?v=N` while Music Assistant has sent a cover, where
`N` changes with every new cover, and `null` otherwise.

`transport` says what this device can actually do to whatever is playing, so a
client can disable a control with a reason instead of offering one that fails:

| Field | Meaning |
| --- | --- |
| `play` | `POST /api/v1/playback/transport` with `play` will start something |
| `pause` | Music Assistant is playing and offers pause; otherwise `false`, see below |
| `stop` | there is something playing that this device can stop |
| `next`, `previous` | Music Assistant offers skipping in its queue |
| `reason` | one sentence explaining the limit, suitable for display |

For Music Assistant, `play`, `pause`, `next` and `previous` follow the
controls the server says it offers (`play` only while paused, `pause` only
while playing), and `stop` is `false`: pausing keeps the queue position.

For every other source `pause`, `next` and `previous` are `false`, and this is
a property of the device rather than a gap in the implementation. Internet radio is a live stream with no buffered
position to resume from, so radiod can stop and reconnect but cannot pause.
AirPlay and Bluetooth are the other way round: the phone is the controller and
LibreEcho is the speaker. `airplayd` exposes status and an enable switch only,
and the Bluetooth stack here is an AVRCP *target*, which answers transport
commands and has no path to send them.

#### POST /api/v1/playback/transport

Starts, stops, pauses or skips what is playing. Requires `X-LibreEcho-CSRF`.

**Request:**
```json
{ "action": "stop" }
```

While Music Assistant is the source, `play`, `pause`, `next` and `previous`
are sent to it through the Sendspin controller role, and only when the
`transport` block offers them; anything else is `409`. Music Assistant reports
the change on its next update, so the state in the response may still be the
old one.

Otherwise `stop` stops internet radio. `play` starts the last station started in this
session again; that is a fresh connection which rejoins the broadcast live, not
a resume. The remembered station is held in memory only and is forgotten on
restart, because after a reboot nothing was interrupted and offering to resume
something would be a guess.

For any other source `pause` is accepted and answered `501` with the reason,
rather than rejected as an unknown action: a client that asks deserves to be
told why the device cannot do it. `next` and `previous` are `409`.

| Status | Meaning |
| --- | --- |
| `400` | `action` was missing or was not `play`, `pause`, `stop`, `next` or `previous` |
| `405` | method other than `POST` |
| `409` | nothing to stop, nothing to start again, a stream is already playing, Music Assistant does not offer that control now, or skipping outside Music Assistant |
| `501` | `pause` outside Music Assistant, or this image has no stream player |
| `503` | the command reached the player and failed |

The successful response is the same document as `GET /api/v1/playback`, read
after the action, so a client can re-render from it without a second request.

#### GET /api/v1/playback/artwork

The album cover Music Assistant sent for the track playing now, as `sendspind`
wrote it: an `image/jpeg` of at most 96 KiB (300×300). `GET /api/v1/playback`
names it in `metadata.artwork_url` with a `?v=` counter that changes with each
cover, so a client fetches it once per cover. `404` when no cover is showing,
`405` for methods other than `GET` and `HEAD`. It needs the same
authentication as the rest of the API, so the control centre fetches it with
its bearer token and shows it from a `blob:` URL (the static pages' CSP allows
`img-src 'self' blob:`).

This is the only transport in the product. `agentd` has no radio path, so
"stop" spoken over the music does not reach radiod, and the physical buttons
do not either: `buttond` handles volume up, volume down and microphone mute
only, so the `Play / pause` short-press action stored by `PUT /api/v1/buttons`
is a saved preference that nothing acts on yet.

#### GET /api/v1/audio

Returns current audio state. `volume` and `notification_volume` are audiod's
logical 0–100 master, not a readback of the physical PCM codec index. On Linux,
audiod holds the codec at 0 dB (raw minimum + 127) and atomically publishes the
logical level at `/run/libreecho-audio/master.volume` for pre-DSP gain on every
playback bus. Sender callbacks can temporarily change that level; local API or
button choices immediately publish their level and become the post-playback
restoration target. A later sender callback may change playback again without
changing that local restoration target.
The physical index is guarded even during AirPlay; ordinary volume changes
publish software gain without rewriting the codec. A valid runtime master level
wins on audiod restart over the persisted `LE_AUDIO_VOLUME` configuration (which
is a fallback only when the runtime level is absent or invalid, such as after a
reboot clears `/run`). A pending AirPlay restoration retains its saved local
baseline until it can publish it, before accepting new sender or local changes.
audiod creates and verifies the runtime directory before publication and retries
transient startup publication failure; missing or unknown PCM reference remains
unavailable rather than using an unsafe mixer-percentage fallback.
A failed output initialization is reported through `output_available: false`,
not inferred from a default level. When the audio adapter is absent, this remains a
successful `200` response with `data.available: false` and
`data.unavailable: true`; the browser uses that explicit capability result to
render the existing unsupported state without logging an HTTP error.

**Response:**
```json
{
  "ok": true,
  "data": {
    "volume": 50,
    "microphone_gain": 65,
    "notification_volume": 70,
    "microphone_muted": false,
    "startup_sound": true,
    "amplifier_on": true,
    "output_available": true,
    "volume_leveling": false,
    "reply_volume": 50,
    "reply_volume_custom": false,
    "duck_percent": 25,
    "duck_percent_custom": false,
    "eq": { "preset": "flat", "bass": 0, "low_mid": 0, "high_mid": 0, "treble": 0 },
    "boost_db": 0,
    "microphone_mix": "beamformer",
    "microphone_lane": -1,
    "tts_voice": "southern-female",
    "tts_voices": [
      { "id": "southern-female", "name": "Southern English — female" },
      { "id": "northern-male", "name": "Northern English — male" }
    ]
  },
  "error": null
}
```

#### PUT /api/v1/audio

Update audio settings.

**Request:**
```json
{
  "volume": 75,
  "microphone_gain": 80,
  "microphone_muted": false,
  "microphone_mix": "beamformer",
  "microphone_lane": -1,
  "tts_voice": "southern-female",
  "volume_leveling": true,
  "reply_volume": 35,
  "duck_percent": 5,
  "eq": { "preset": "vocal" },
  "boost_db": 3
}
```

All fields are optional. `volume` is kept across reboots however it was
set (this API, the buttons, Home Assistant or Music Assistant): audiod saves
the level about five seconds after it stops changing. `0` is not saved, so a
device silenced before a reboot comes back at its last audible level.
`microphone_mix` chooses how the four speech
microphones become the mono voice stream: `beamformer` (the default; fixed
beams, following the strongest talker), `average` (the mean of the four
speech microphones) or `single` (the lowest-numbered speech microphone). It
is persisted, applied to the running voice stream without a restart, and an
unknown value is rejected with `400`. `microphone_lane` picks the array
microphone used by `single`: `0` to `6` is array microphone 1 to 7, and `-1`
(the default) is automatic, the lowest-numbered speech microphone. It is
persisted, applied at once, and kept while the mode is not `single`; a value
outside `-1` to `6` is rejected with `400`. Only one array microphone can be
chosen this way: USB and Bluetooth microphones are not available on this
hardware (see `docs/MICROPHONE_ARCHITECTURE.md`). The beamformer keeps running in every
mode, so the direction-of-arrival preview stays live; only the output
changes. `volume_leveling` switches the audio engine's
stock-style music automatic volume leveling (AVL) on or off. It is
**experimental and off by default** (the current leveler can make loudness
surge on some music; a stock-accurate rework is planned), persisted across
restarts, and applies only to music (Bluetooth,
media and AirPlay), never to announcements, alarms or system sounds. A
non-boolean value is rejected with `400`.

`reply_volume` (integer `0`–`100`) gives spoken assistant replies (local and
Home Assistant), announcements and chimes their own level, separate from the
music: audiod persists it and publishes it as
`/run/libreecho-audio/reply.volume`, and the audio engine plays the system and
announcement buses at that level on the same curve as the master, while music,
other media and alarms keep `volume`. Master volume `0` still silences
everything. `"reply_volume_custom": false` returns replies to following the
master (the default; the runtime file is then absent). GET reports
`reply_volume` (equal to `volume` while following), `reply_volume_custom`, and
`notification_volume` as the level replies actually use. An out-of-range or
non-integer `reply_volume`, a non-boolean `reply_volume_custom`, or
`reply_volume_custom: true` without `reply_volume` is rejected with `400`
before anything changes. Home Assistant sees the same level as the `Reply
volume` number entity (config category, 0–100 %); setting it there sets a
separate level. The audible effect needs a LibreEcho-Platform audio engine
that reads `reply.volume` (0.14.6 and later); older engines ignore it.

`duck_percent` (integer `0`–`100`) is the residual media level while music and
other media are ducked under higher-priority audio — voice turns,
announcements and chimes. `0` mutes media completely while ducked. It is
persisted by audiod and published for the audio engine as
`/run/libreecho-audio/duck.volume` (a plain percent, like `reply.volume`).
`"duck_percent_custom": false` returns ducking to the engine's compiled
default (about 25 percent; the runtime file is then absent). Alarms always
mute media fully regardless of this setting. GET reports `duck_percent`
(the level in effect, equal to the engine default while following) and
`duck_percent_custom`. An out-of-range or non-integer `duck_percent`, a
non-boolean `duck_percent_custom`, or `duck_percent_custom: true` without
`duck_percent` is rejected with `400` before anything changes. A Home
Assistant voice turn keeps media ducked from
the wake word until the reply has played: esphomed keeps
`/run/libreecho-audio/duck.hold` fresh for the turn and the engine ducks
while it is (a hold older than 3 s is ignored), at the custom level or, with
`duck_percent_custom: false`, at its compiled one. The audible effect needs a LibreEcho-Platform
audio engine that reads `duck.volume` and `duck.hold` (0.14.7 and later);
older engines keep their compiled duck level.

`eq` is the owner's four-band equaliser: `bass` (low shelf), `low_mid`
(peaking, 400 Hz), `high_mid` (peaking, 2.5 kHz) and `treble` (high shelf),
each a number from `-6` to `6` dB in steps of `0.5`, plus `preset`, one of
`flat`, `bass_boost`, `treble_boost`, `vocal`, `loudness`, `late_night`,
`warm` or `custom`. Any subset may be sent: bands left out keep their value.
A named preset sets its own four values (below), and bands sent with it
override them. The preset name is for display only; the four numbers are what
apply. GET reports the name that matches the values: a named preset only
while all four are exactly its own, `flat` whenever all four are `0`,
otherwise `custom` (moving a band of a preset without naming one makes it
`custom`).

| `preset` | `bass` | `low_mid` | `high_mid` | `treble` |
|---|---|---|---|---|
| `flat` | 0 | 0 | 0 | 0 |
| `bass_boost` | +5 | +1 | 0 | 0 |
| `treble_boost` | 0 | 0 | +2 | +5 |
| `vocal` | −2 | +1 | +4 | +1 |
| `loudness` | +4 | −1 | +1 | +4 |
| `late_night` | −4 | 0 | +2 | 0 |
| `warm` | +3 | +1 | −1 | −3 |

`boost_db` (`0`, `3` or `6`) is the speaker gain boost, a makeup gain ahead of
the speaker protection, which still limits loud passages. audiod persists both
and publishes them for the audio engine as `/run/libreecho-audio/tone.conf`
(`schema=2` with `bass_db`, `low_mid_db`, `high_mid_db`, `treble_db`) and
`boost.conf` (`schema=1`, `boost_db`), each written atomically and absent while
flat / 0 dB. A band outside `-6`–`6` or off the `0.5` step, a non-number band,
an unknown band or preset name, an `eq` that is not an object, and a
`boost_db` other than `0`, `3` or `6` are rejected with `400` before anything
changes. The configuration export and import carry them as `eq_preset`,
`eq_bass`, `eq_low_mid`, `eq_high_mid`, `eq_treble` and `boost_db` (optional on
import), and the settings copy carries the same keys in the `audio` group. The
audible effect needs a LibreEcho-Platform audio engine that reads the schema 2
`tone.conf` and re-reads both files while playing.

**Response:** Updated audio state (same as GET).

#### GET /api/v1/audio/room

Room equaliser: up to eight peaking filters measured for the room the Echo
stands in, normally by the room tuning page (`/room-eq.html`, served over
HTTPS so a phone may use its microphone). `src/room_eq.h` holds the limits.

```json
{
  "ok": true,
  "data": {
    "enabled": true,
    "active": true,
    "filters": [{"frequency": 52.6, "q": 4.66, "gain_db": -7.8}],
    "max_filters": 8,
    "sweep": {"playing": false, "start_hz": 20, "end_hz": 16000, "sweep_ms": 3000,
              "gap_ms": 700, "lead_ms": 1000, "fade_ms": 20, "level_dbfs": -12,
              "sample_rate": 48000, "repeats_default": 10, "repeats_max": 16},
    "ident": {"tones": 8, "slots_max": 8, "low_hz": 1000, "span_hz": 3000,
              "tone_ms": 1500, "fade_ms": 50, "level_dbfs": -18}
  },
  "error": null
}
```

`active` is `enabled` with at least one filter: only then does audiod publish
`/run/libreecho-audio/room.conf` for the audio engine (schema 1, see
LibreEcho-Platform `speaker_room.h`), which runs the filters right after the
owner equaliser and before the speaker protection. `sweep` is the exact
calibration signal, so a page can regenerate it and deconvolve its recording.

#### PUT /api/v1/audio/room

Accepts `enabled` (boolean) and/or `filters` (array of at most 8 objects with
exactly `frequency` 20–20000 Hz, `q` 0.3–16 and `gain_db` −15 to +6), nothing
else. Values are rounded to 0.1 Hz, 0.01 and 0.1 dB. `filters` replaces the
whole list (`[]` clears it); `enabled` alone keeps the measured filters, so the
owner can compare on and off. Anything out of range, a duplicate or unknown
member, or a non-number is rejected with `400` before anything changes. audiod
persists the choice in `/data/libreecho/config/room-eq`.

**Response:** The room equaliser state (same as GET).

#### POST /api/v1/audio/room/sweep · DELETE /api/v1/audio/room/sweep

POST plays the calibration sweep on the system audio bus: `lead_ms` of silence,
then `repeats` (optional, 1–16, default 10) exponential sine sweeps of
`sweep_ms` from `start_hz` to `end_hz`, each followed by `gap_ms` of silence,
at `level_dbfs` before the master volume. It returns
`{"playing": true, "repeats": n}`, or `503` when the output is unavailable or a
sweep is already playing. DELETE stops it.

#### POST /api/v1/audio/room/ident

Body `{"slot": s, "slots": n}` (both required integers, `n` 1–8, `s` 0 to
n−1). Plays this Echo's identifying chord so a phone can tell which of
several Echos it is nearest: every Echo in the home is asked at once, each
with its own slot, and plays `tones` sine tones for `tone_ms` at `level_dbfs`
(the whole chord, before the master volume). Tone k of slot s is
`low_hz + round(span_hz × (k·n + s) / (tones·n))` Hz, so the combs interleave
and never share a frequency, and each spans 1–4 kHz to average out the room.
Returns `{"playing": true, "slot": s, "slots": n}`, or `503` while the sweep or
another chord is playing. `web/js/room-eq-dsp.js` (`identScores`) scores a
recording against every comb.

#### POST /api/v1/audio/test

Play test tone.

**Response:**
```json
{
  "ok": true,
  "data": { "playing": true },
  "error": null
}
```

#### POST /api/v1/audio/sample

Play one bundled raw sound by name for previewing the action-button rotation.
The request is state-changing and requires `X-LibreEcho-CSRF`.

**Request:**
```json
{ "name": "action-1" }
```

Names must be 1–48 characters and contain only lowercase letters, digits,
hyphens, or underscores. The mock backend returns `501` because it has no
speaker; a target without `audiod` does the same.

**Response:**
```json
{
  "ok": true,
  "data": { "playing": true },
  "error": null
}
```

Other methods return `405`.

#### POST /api/v1/audio/announce

Speak text through the local TTS service and `audiod` announcement bus. This
is the supported path for external local services; they do not need direct
access to the model, PCM FIFO, ALSA device, or amplifier.

**Request:**
```json
{
  "text": "Now playing Don’t Look Back in Anger by Oasis"
}
```

**Response:**
```json
{
  "ok": true,
  "data": { "speaking": true },
  "error": null
}
```

Use `POST /api/v1/audio/announce/stop` with `{}` to interrupt the active
announcement. State-changing API calls require the normal CSRF header and,
when configured, local API authentication.

### Microphone beams

#### GET /api/v1/microphones/beams

A live snapshot of micd's fixed beamformer, for checking that beamforming
works and roughly where sound is coming from. The **Audio** page draws it as
the *Direction of arrival* preview under **Microphones**, polling about four
times a second. No audio is returned.

micd refreshes the snapshot every 8 ms hop while a beamformed stream is
running; the wake word service keeps one open. Angles are degrees clockwise
from the front (the volume-down side) viewed from above, the frame the
microphone array geometry is defined in.

```json
{
  "ok": true,
  "data": {
    "running": true,
    "age_ms": 3,
    "hops": 51234,
    "hop_ms": 8,
    "switches": 17,
    "reference": "0 deg front (volume down), clockwise viewed from above",
    "selected_deg": 90,
    "locked": false,
    "doa_deg": 88.4,
    "peak_db": -41.2,
    "contrast_db": 5.1,
    "lane_windows": 37,
    "occluded_lanes": [],
    "lane_levels": [
      { "lane": 0, "db": 0 },
      { "lane": 1, "db": -1 },
      { "lane": 3, "db": 0 },
      { "lane": 4, "db": -2 }
    ],
    "beams": [
      { "deg": 0, "power_db": -46.0, "snr_db": 1.2 },
      { "deg": 30, "power_db": -43.9, "snr_db": 3.0 }
    ]
  },
  "error": null
}
```

- `beams`: one entry per beam (12). `power_db` is smoothed speech-band
  (312 Hz–4 kHz) power in dB relative to a full-scale tone; `snr_db` is that
  power over the beam's running noise floor, which is what beam selection
  scores, so steady sources such as music fade from it within a few seconds.
- `doa_deg`: the strongest beam refined by a parabola through it and its two
  neighbours. Treat it as a rough direction: with the stock four microphones
  the beams are broad below about 1 kHz.
- `contrast_db`: how far the strongest beam stands above the average beam.
  Near 0 dB the sound field is diffuse and `doa_deg` means little.
- `selected_deg`: the beam currently feeding the voice pipeline; `locked` is
  true when it has been pinned rather than chosen automatically.
- `lane_levels`: the most recent one-second level of each lane in the current
  microphone set, in dB relative to the loudest lane (so the loudest reads 0).
  These are the pre-beamformer lanes and are not affected by the digital gain.
- `occluded_lanes`: lanes the watch found more than 12 dB below the median
  lane for three consecutive seconds. A covered or failed lane is left out of
  the `average` mix and out of the automatic `single` pick; it is still part
  of the beamformer, which keeps the microphone set it was designed for. The
  list clears once the lane has been back at array level for two seconds.
- `lane_windows`: how many one-second windows the watch has evaluated.
- `running` is `false` (with a `reason`) when no beamformed stream is open.
- The mock backend returns a simulated source circling the device every 20 s,
  with `"simulated": true`.

`503` when micd is not running or its beam state cannot be read.

### Timers and alarms

#### GET /api/v1/timers

Returns the bounded timer schedule. Each entry has an `id`, `kind` (`countdown`,
`alarm` or `reminder`), `state` (`pending` or `ringing`), `seconds_remaining`,
and an optional `label`. A `reminder` also carries its `time` (local `HH:MM`)
and `days`, and is never in the `ringing` state: the device speaks it at its
time and it leaves the schedule, or moves to its next day when it repeats. The response also includes `ringing`, `missed`, and
`available`. When `timerd` is absent, this GET still returns HTTP 200 with
`available: false`, an empty `timers` array, and zero `ringing`/`missed`
counts. Timer writes return the standard 503 unavailable response instead.

#### POST /api/v1/timers

Creates a countdown and requires `X-LibreEcho-CSRF`.

```json
{ "seconds": 600, "label": "pasta" }
```

`seconds` is required and must be 1–604800. `label` is optional, but if
present must be a valid JSON string whose UTF-8 encoding is no longer than 47
bytes; oversized, malformed, or control-character labels return HTTP 400 rather
than being truncated or changed. Leading whitespace is preserved when the
schedule is persisted and restored. Success returns
HTTP 201 with `{ "id": number }`. The fixed schedule holds at most 16 active
entries; a valid request when it is full returns HTTP 409 with error code
`busy`.

#### POST /api/v1/timers/dismiss

Dismisses all currently ringing timers, leaves pending timers untouched, and
returns `{ "dismissed": number }`. Requires `X-LibreEcho-CSRF`.

#### DELETE /api/v1/timers/{id}

Cancels one pending timer by numeric ID. Ringing timers are not cancelled by
this route; use `/timers/dismiss` to silence them. The entire path component
must be a nonzero decimal integer; malformed, ringing, out-of-range, missing,
or already-cancelled IDs return HTTP 404 without removing another timer.
Requires `X-LibreEcho-CSRF`.

#### POST /api/v1/reminders

Sets a spoken reminder and requires `X-LibreEcho-CSRF`. At its time the device
plays a short chime and then says "Reminder: " followed by the label.

```json
{ "time": "08:00", "label": "take the pills", "days": "weekdays" }
```

`time`, `label` and `days` follow the rules for `POST /api/v1/alarms`, except
that `label` is the spoken text. Leave `days` out for a one-off reminder, which
fires at the next occurrence of `time` and then leaves the schedule. Success
returns HTTP 201 with `{ "id", "time", "days", "due_epoch" }`. Reminders share
the schedule and its 16-entry capacity, persist across restarts, and are listed
on `GET /api/v1/timers` with `kind: "reminder"`. Cancel one with
`DELETE /api/v1/timers/{id}`. A malformed body returns 400; an unset clock or a
full schedule returns 409 with error code `busy`.

#### GET /api/v1/alarms

Returns the pending and ringing alarms, a subset of the shared timer schedule
(`/timers` lists them too, with `kind: "alarm"`). Each entry has an `id`,
`state` (`pending` or `ringing`), `time` (the local 24-hour `HH:MM` it rings
at), `days` (the repeat days as a comma list, or `""` for a one-off),
`due_epoch` (the same instant as Unix seconds), `seconds_remaining`, and an
optional `label`. A repeating alarm's `time` is the time it is set for, even
while a snooze has moved its `due_epoch`. `available` is `false` when `timerd`
is absent.

#### POST /api/v1/alarms

Sets an alarm and requires `X-LibreEcho-CSRF`.

```json
{ "time": "07:00", "label": "wake up", "days": "weekdays" }
```

`days` is optional. Leave it out (or send `""`) for a one-off alarm. Otherwise
send a comma list of lower-case names (`sun,mon,tue,wed,thu,fri,sat`), or one
of `daily`, `weekdays`, `weekends`. A repeating alarm rings at its time on each
of those days, in the device time zone, and after it rings or is stopped it
moves to its next day rather than disappearing. Cancelling it removes the
whole repeat. An unknown day list returns 400.

`time` is required and must be `HH:MM` on a 24-hour clock (no seconds and no
am/pm). It rings at the next occurrence of that time in the device time zone:
if the time has passed today it is tomorrow, so an alarm is never in the past.
A pending alarm keeps its local time when the device time zone changes (see
`PUT /api/v1/system/timezone`): it is rescheduled to the same `HH:MM` in the new
zone, except while it is snoozed.
`label` is optional, with the same rules as timer labels. Success returns HTTP
201 with `{ "id", "time", "days", "due_epoch" }`. A malformed body or time returns 400.
An unset clock (no network time yet), a full schedule, or a time-of-day that
cannot be placed returns 409 with error code `busy`; retry once the clock is
set. Alarms survive a restart: they are persisted with the other timers and
restored once the clock is valid.

#### DELETE /api/v1/alarms/{id}

Cancels one pending alarm. The id must name an alarm: a countdown id, a
ringing alarm, or an unknown id returns HTTP 404 and removes nothing. Use
`/timers/dismiss` to silence a ringing alarm. Requires `X-LibreEcho-CSRF`.

#### POST /api/v1/alarms/snooze

Snoozes every ringing alarm for the snooze length (9 minutes unless changed
under `/api/v1/alarms/settings`); it rings again then, and a
repeating alarm keeps its days. Countdowns are not snoozed. Returns 200 with
`{ "snoozed": n }`, where `n` is zero when no alarm was ringing. Requires
`X-LibreEcho-CSRF`. The same snooze is available from the action button while
an alarm rings, and by saying "snooze".

#### GET /api/v1/alarms/sunrise

Returns the sunrise wake light lead time as `{ "lead_minutes": n }`. Zero is
off; a device that has never been set uses 15 minutes. While an alarm is pending and inside its lead, the LED ring
fades up from dark red to warm white over that many minutes, then holds warm
white until the alarm is dismissed or snoozed. Voice, playback and other ring
states keep priority over the fade.

#### PUT /api/v1/alarms/sunrise

Sets the lead time for every alarm. The body is a single top-level integer,
`{ "lead_minutes": n }`, where `n` is 0 (off) or from 5 to 30. Anything else
returns HTTP 400 and changes nothing. Returns 200 with the saved value. The
setting is stored separately from the alarm schedule and survives restarts.
Requires `X-LibreEcho-CSRF`.

#### GET /api/v1/alarms/settings

Returns the wake-up settings as
`{ "volume": v, "ramp_seconds": r, "snooze_minutes": s }`, by default 50, 60
and 9. While an alarm rings the master volume starts at a quarter of `volume`
and rises to it over `ramp_seconds`, then returns to where it was when the
alarm is stopped or snoozed. `volume` 0 keeps the volume as it is (and ramps up
to it). A volume change during the ring wins: the ramp stops and nothing is
restored. Countdown timers are not ramped.

#### PUT /api/v1/alarms/settings

Sets any of `volume` (0-100), `ramp_seconds` (0-300) and `snooze_minutes`
(1-30), each a single top-level integer; the others keep their values. Anything
out of range, unknown or duplicated returns HTTP 400 and changes nothing.
Returns 200 with all three values. Stored by timerd and kept across restarts.
Home Assistant shows the same settings as the Alarm volume, Alarm volume ramp
and Snooze length entities. Requires `X-LibreEcho-CSRF`.

Alarms can also be set and cancelled by voice without a language model:
"set an alarm for 7am", "wake me at seven thirty in the evening", "set an
alarm for 6:30am on weekdays", "cancel my alarm", "snooze". Reminders work the
same way: "remind me to take the pills at 6pm", "remind me every weekday at 8
am to check the cooker", "cancel my reminder". A reminder's text runs from "to"
to the last "at" in the request; a time without am or pm is asked about. A clock time
without am or pm is asked about, not guessed. Snooze only does something while
an alarm rings; otherwise the request goes to the language model as before.

The timer page refreshes its status while open so countdowns and ringing state
remain current. Timer state is persisted atomically with a restrictive
permissions policy and is restored after the wall clock becomes valid.

### Owner sounds

The owner can replace three device sounds with their own (#410). Nothing
changes until a sound is uploaded: with no upload every event keeps its
built-in sound.

| Event | Plays | Built-in sound | Longest sound |
|---|---|---|---|
| `wake` | when the local assistant starts listening | the short chirp | 1000 ms |
| `end` | when the local assistant stops listening | none | 2000 ms |
| `timer` | while a timer or alarm rings | the two-tone ring | 5000 ms |

With Home Assistant, the owner's `wake` sound replaces the built-in listening
earcon and the `end` sound replaces the stopped-listening earcon (see Voice
sounds below); follow-up and error earcons are always built in. A timer sound longer
than the two-second ring period plays back to back. Dismissing the timer stops
it: the writer ends on a faded chunk, and what is already queued for the
speaker (at most about a third of a second) plays out. The speaker can take
about 1.5 seconds to wake from idle; a longer sound waits for it and then plays
in full.

Sounds are stored as 48 kHz mono files (`sound-<event>.raw`, mode 0600)
directly in `/data/libreecho/config`. They survive reboots and OTA updates,
are included in a device backup and are removed by a factory reset. They are
not part of the JSON configuration export.

### Voice sounds

Short built-in tones for the Home Assistant satellite (generated on the
device, `src/adapter/earcon.h`): `listen` when the wake word is heard,
`followup` when a reply asks a question and the microphone opens again, `end`
when the microphone closes and `error` when a request fails. Cancelling a
request, and a follow-up nobody answers, stay silent. Do not disturb silences
them. They are stored as top-level web configuration keys (`voice_sounds`,
`voice_sound_<name>`, `voice_followup_seconds`) that are written only once
changed; the satellite reads them on its settings poll, so a change applies
within about two seconds without a restart. `voice_sounds` is also the
**Voice sounds** switch in Home Assistant.

#### GET /api/v1/voice-sounds

```json
{"ok":true,"data":{"enabled":true,"listen":true,"followup":true,"end":false,"error":true,"whisper":true,"followup_seconds":6,"whisper_volume":25},"error":null}
```

`followup_seconds` (2-15) is how long a follow-up question waits for speech to
start before it ends quietly. `whisper` (key `voice_whisper_replies`, default
on) answers a whispered request quietly, at `whisper_volume` percent of the
reply's normal level (key `voice_whisper_volume`, 10-100, default 25).

#### PUT /api/v1/voice-sounds

Changes only the fields it names; the others keep their values. Switches must
be `true` or `false` `followup_seconds` a whole number from 2 to 15 and `whisper_volume` one from
10 to 100, or the
request is refused with 400 and nothing changes. Returns the same body as GET.

#### GET /api/v1/sounds

Returns `rate`, `format` (`"wav"`), `max_upload_bytes` and a `sounds` array.
Each entry has `id`, `name`, `selected` (`custom` or `default`), `uploaded`,
`duration_ms` of the uploaded sound, `max_ms` and `default` (the built-in
sound).

#### PUT /api/v1/sounds/{event}

Uploads the owner's sound and selects it. The body is a WAV file sent as-is
(`Content-Type: audio/wav`). It must be 16-bit integer PCM, mono or stereo,
8000-48000 Hz, and no larger than 1 MiB. It is averaged to mono, resampled to
48 kHz and stored atomically. This route streams past the 16 KiB API body
limit like the OTA upload, one upload at a time. It requires
`X-LibreEcho-CSRF`.

```sh
curl -X PUT -H "X-LibreEcho-CSRF: $CSRF" -H 'Content-Type: audio/wav' \
     --data-binary @chime.wav http://echo.local:8080/api/v1/sounds/wake
```

Invalid files are rejected and the stored sound is left unchanged:

- 400 `invalid_sound`: not WAV, or not 16-bit PCM mono or stereo at 8-48 kHz
- 413 `sound_too_long`: longer than the event allows
- 413 `sound_size`: larger than 1 MiB
- 404: unknown event
- 409 `busy`: another upload is running

The web UI also accepts Opus, Ogg, MP3 and anything else the browser can
decode. It converts the file to WAV in the browser before uploading.

#### POST /api/v1/sounds/{event}/select

`{ "selected": "custom" }` or `{ "selected": "default" }`. Switching to
`default` keeps the uploaded sound so it can be selected again. Selecting
`custom` with nothing uploaded returns 409. Requires `X-LibreEcho-CSRF`.

#### POST /api/v1/sounds/{event}/preview

Plays the uploaded sound on the device, whether or not it is selected.
Returns 409 when nothing is uploaded or another sound is still playing.
Requires `X-LibreEcho-CSRF`.

#### DELETE /api/v1/sounds/{event}

Removes the uploaded sound. The event goes back to its built-in sound.
Requires `X-LibreEcho-CSRF`.

### Voice assistant

Home Assistant is the only voice pipeline. The device detects the wake word
itself, then streams post-AEC microphone audio to Home Assistant through the
ESPHome native API; speech recognition, intent handling and replies are Home
Assistant's. There is no on-device speech recognition or assistant. Timers,
alarms and the announce action still speak through the on-device
text-to-speech daemon.

#### GET /api/v1/voice-pipeline

Returns the voice mode (`home-assistant` or `off`), the ESPHome satellite
state, the persisted `listening` object and the latest bounded restart state:

```json
{
  "mode": "home-assistant",
  "listening": { "noise_suppression": false },
  "restart": {
    "state": "ready",
    "phase": "",
    "error": ""
  }
}
```

`noise_suppression` (boolean, default `false`, stored as
`voice_noise_suppression`) runs an on-device steady-noise suppressor on the
speech `libreecho-esphomed` streams to Home Assistant. It is a short-time
Wiener filter (256-point frames, 15 dB deepest cut, 16 ms added delay) that
runs after echo cancellation; the wake word keeps hearing the unsuppressed
audio. Changing it restarts the voice pipeline.

#### PUT /api/v1/voice-pipeline

Updates the voice mode and noise suppression. Both fields are optional and
are validated before any setting is committed:

```json
{
  "mode": "home-assistant",
  "noise_suppression": true
}
```

A malformed field returns HTTP 400 and leaves the previous configuration
unchanged. The request requires `X-LibreEcho-CSRF`.

The mode and the Home Assistant integration bit 1 select the same ESPHome
satellite on TCP 6053. Selecting `home-assistant` enables it; selecting `off`
disables it, which leaves the device without a voice assistant. A device with
no saved mode, or with the `local` or `custom` mode of an older build, starts
in `home-assistant`.

On Linux, activation is a bounded tracked restart job without blocking normal
APIs. The accepted response is `202` with `restart.state: "pending"`; a second
voice update while pending receives `409`. Poll GET for completion. While
pending, `restart.phase` is `starting` for the requested pipeline and
`rolling-back` after a failed start; it is empty when no transition is pending.
A read-only GET never starts a rollback; the once-a-second server tick does. The
job has a 120-second overall deadline, above the assistant daemon's dependency
wait, so a healthy slow start is not cut off while a wedged one is. A deadline
stops the init script's process group before the transition moves on, and
`restart.error` then reports that the transition timed out. A failed transition
restores persisted voice intent and the prior running service graph, then
reports `failed` with a nonempty `restart.error`. Rollback failure is reported
explicitly. The next PUT acknowledges the completed failure with `503`. HA
activation is rejected with `501` if `libreecho-esphomed` is not installed.

The response always includes:

```json
"home_assistant": {
  "protocol": "esphome",
  "port": 6053,
  "ready": false,
  "connected": false
}
```

`ready` binds validated daemon status to the trusted executable, PID/start
time/boot identity and ownership of the expected listening socket. `connected`
additionally reflects a real native API session. Audio readiness remains
separately gated by adapter/privacy state. An unrelated listener or pidfile is
not evidence; missing, malformed, stale or mismatched status reports false.
Both fields are false outside HA mode.

The private `esphome_noise_key` is a validated, canonical base64 32-byte Noise
PSK, stored in mode-0600 configuration and backups. Like an ESPHome YAML
`api: encryption: key:`, the satellite always owns a key: `libreecho-esphomed`
generates a random one on first start when none is stored, and a key Home
Assistant later pushes replaces it. A plaintext client receives ESPHome's
explicit "requires encryption" reject, so Home Assistant asks for the key.
Missing or old `ha_protocol` normalizes to `esphome`. Ordinary config
GET/export, voice status, logs and diagnostic exports must not reveal the key;
only `GET /api/v1/home-assistant` returns it.

#### GET /api/v1/home-assistant

Home Assistant onboarding details for the web UI's "Set up in Home Assistant"
panel:

```json
{
  "url": "http://homeassistant.local:8123",
  "default_url": "http://homeassistant.local:8123",
  "encryption_key": "<base64 key>"
}
```

`url` is the owner's Home Assistant address (default
`http://homeassistant.local:8123`); the UI links to its "add ESPHome
integration" page. `encryption_key` is the key to paste when Home Assistant
asks for it. It is returned only to an authenticated owner while the Home
Assistant integration is enabled and once the daemon has generated it;
otherwise it is empty.

#### PUT /api/v1/home-assistant

Sets the Home Assistant address. Requires `X-LibreEcho-CSRF`.

```json
{ "url": "http://homeassistant.local:8123" }
```

Only `http://` or `https://` addresses (optional port and path, at most 199
bytes, no spaces, quotes or markup characters) are accepted; anything else
returns HTTP 400 and leaves the saved address unchanged. Saving the address
does not restart the voice pipeline.

#### GET /api/v1/home-assistant/options

The optional features of the ESPHome satellite, shown as switches in the web
UI's Home Assistant panel:

```json
{
  "server_wake": false,
  "bluetooth_proxy": false,
  "speech_text_sensors": false,
  "room_level_sensor": false,
  "reloaded": false
}
```

Each is stored as a top-level boolean `esphome_<name>` in the web configuration
and reads as `false` when absent. `server_wake` lets Home Assistant run wake
word detection on a continuous microphone stream; `bluetooth_proxy`
(experimental) forwards Bluetooth Low Energy advertisements;
`speech_text_sensors` offers the **Last transcript** and **Last reply**
sensors; `room_level_sensor` offers the **Room level** sensor. See
`docs/HOME_ASSISTANT_VOICE.md`. `reloaded` is always `false` on a read.

#### PUT /api/v1/home-assistant/options

Switches one or more options. Requires `X-LibreEcho-CSRF`.

```json
{ "bluetooth_proxy": true }
```

Only the named options change; the others, and every other setting, are kept.
A body with none of the four names, or with a value that is not `true` or
`false`, returns HTTP 400 and saves nothing. The response has the same shape as
the read. `reloaded` is `true` when a running `libreecho-esphomed` was asked to
reload (SIGHUP, sent only to the process the pidfile and status file identify
as the trusted daemon); Home Assistant then reconnects. It is `false` when the
satellite is not running, in which case the options apply when it next starts.
Saving does not restart the voice pipeline.

#### POST /api/v1/audio/simulate

Renders `text` with the device's own text-to-speech and plays it into the
**microphone** path, so wake-word detection, speech-to-text and the assistant
process it exactly as though it had been spoken in the room. Intended for
testing; nothing is recorded and nothing leaves the device.

```json
{ "text": "Alexa, what time is it?" }
```

The audio is substituted for the microphones without interrupting the capture
stream, so no daemon is restarted and wake detection continues throughout. If
the capture mux is not present on the image, the request fails with 501 and the
microphones are unaffected.

### LED

#### GET /api/v1/led

Returns LED ring state. When `ledd` is absent, this remains a successful `200`
response with `data.available: false` and `data.unavailable: true`; mutating LED
requests retain their normal unavailable-adapter error behavior.

**Response:**
```json
{
  "ok": true,
  "data": {
    "colour": { "r": 72, "g": 216, "b": 118 },
    "brightness": 70,
    "visualizer_enabled": true,
    "visualizer_active": false,
    "visualizer_owner": "",
    "visualizer_mood": "idle",
    "speech_reactive": true,
    "speech_style": "glow",
    "music_style": "lively",
    "ring_aim": true,
    "auto_brightness": false,
    "room_light": { "lux": 120, "scale_percent": 100 },
    "visualizer_levels": [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0],
    "pixels": [
      { "r": 50, "g": 151, "b": 83 }
    ],
    "boot_profile": { "r": 72, "g": 216, "b": 118, "brightness": 70 },
    "profiles": {
      "listening": "#48b9ff",
      "thinking": "#a873ef",
      "error": "#ef5050",
      "dnd": "#be2323"
    }
  },
  "error": null
}
```

`visualizer_enabled` is the persistent user preference. When false, incoming
music spectrum frames are ignored and the ring displays the underlying
pattern, animation or steady state. `pixels` contains 12 entries on the
physical IS31FL3236 ring. During an enabled audio-reactive frame these are the
brightness-scaled colours currently sent to the hardware.

`speech_reactive` is the persistent preference for the ring following the
assistant's voice. When true (the default), the ring glows in the Listening
theme's colour and brightens with the loudness of a Home Assistant reply or
announcement while it plays. When false, the Thinking pulse carries on until
the reply ends. `speech_style` is the look while it follows the voice:
`glow` (the default) brightens the whole ring, `bloom` widens an arc at the
front of the device, and `drift` circles a soft highlight round a dim ring.
`ring_aim` points that light at the person talking. When true (the default),
the Listening pulse after the wake word is brightest on the side the
microphone array hears the talker (micd's beam direction, see
`GET /api/v1/microphones/beams`), and the bearing taken while listening is held
through the reply: the glow leans that way, the bloom opens there and the
drift highlight sways about it. Only clearly directional sound moves it, and
a diffuse room leaves the ring evenly lit. When false the ring looks as it
did before. `ledd` stores all three in its own state file.

`music_style` is the music visualizer's look, also kept by `ledd`. `lively`
(the default) is the beat-driven visualizer. `tide`, `breathe`, `drift` and `bands` are
album-coloured looks: Music Assistant sends each track's primary
and accent colours over Sendspin and `sendspind` passes them to the ring
(other sources use a soft warm palette). They swell and dim with the song's
loudness against its own recent level and give beats a soft pulse rather than
a flash; `tide` turns bands of the colours round the ring, `breathe` fades the
whole ring between them and `drift` lets a few soft lights wander. `bands`
splits the ring into one segment per album colour, low frequencies on the
first colour up to high on the last; each segment pulses with its own band
(quick rise, slow fall) over a resting glow, and the pattern turns slowly.
On the Echo `sendspind` also reads up to six colours from the album cover and
passes them after Music Assistant's two.

`auto_brightness` (off by default) makes the ring follow the room light from
the TSL2540 sensor: everything the ring draws is scaled from a quarter of its
brightness at 3 lux or less up to its full brightness at 250 lux or more,
roughly logarithmically between. The sensor is read every 2 s; the ring eases
up quickly and down slowly, so a passing shadow does little. The sensor sits
under the ring, so while the ring itself is bright the reading is skipped and
the level holds. Do not disturb has its own quiet brightness, so the room light
does not dim the ring further while it is on. `room_light` reports the last
reading (`lux`, `-1` when off or there is no sensor) and the share of the
brightness drawn now (`scale_percent`). The curve and timings are first
guesses until they are tuned on a real Echo.

#### PUT /api/v1/led

Update LED settings.

**Request:**
```json
{
  "r": 255,
  "g": 0,
  "b": 0,
  "brightness": 80,
  "visualizer_enabled": true,
  "speech_reactive": true,
  "speech_style": "glow",
  "music_style": "lively",
  "ring_aim": true,
  "auto_brightness": false
}
```

Every field is optional. `visualizer_enabled`, `speech_reactive`,
`ring_aim` and `auto_brightness` must be booleans, `speech_style` one of `glow`, `bloom` or `drift`
and `music_style` one of `lively`, `tide`, `breathe`, `drift` or `bands`; anything else
is `400` and nothing is applied.

#### PUT /api/v1/led/profile

Save one named LED profile. The profile name must be `listening`, `thinking`,
`error`, or `dnd`; colour channels are 0–255 and brightness is optional from
0–100 (default 100).

**Request:**
```json
{
  "name": "listening",
  "r": 72,
  "g": 216,
  "b": 118,
  "brightness": 80
}
```

**Response:** The updated LED state using the standard success envelope. Invalid
names, colours, or brightness values return `400`; unavailable hardware returns
`501`. The request requires `X-LibreEcho-CSRF`.

#### POST /api/v1/led/test

Run LED test pattern.

**Response:**
```json
{
  "ok": true,
  "data": { "testing": true },
  "error": null
}
```

#### GET /api/v1/dnd

Do not disturb is one mode with an optional daily schedule. It replaces the
old switch, LED night mode and the sleep light. GET reports the settings and
whether the mode is on right now.

```json
{ "ok": true, "data": {
  "enabled": true, "until": 1764658800,
  "schedule": true, "start_minute": 1320, "end_minute": 420,
  "ring": "dim", "pulse": false, "quiet_brightness": 12,
  "indicator": true, "announcements": false
}, "error": null }
```

- `enabled`: the mode is on now, switched by hand or by the schedule.
- `until`: unix seconds when that changes on its own (a hand-made change ends,
  or the schedule starts or ends); `0` when it will not.
- `schedule`, `start_minute`, `end_minute`: the daily window, in minutes past
  **local** midnight (1320 to 420 is 22:00-07:00, wrapping midnight). The device
  time zone must be right; see `PUT /api/v1/system/timezone`.
- `ring`: the resting ring while the mode is on: `dim` (the usual lights,
  capped), `off` (dark until something happens) or `night_light` (a soft warm
  glow; `pulse` makes it breathe slowly).
- `quiet_brightness`: 0-100, the cap on everything the ring draws while on.
- `indicator`: one red front LED shows the mode is on (with `dim` or `off`).
- `announcements`: Home Assistant announcements still play.

While the mode is on:

- **Sounds:** audiod drops chimes, press tones, wake chirps, voice tones and
  action samples. The reply is still `ok` with `"suppressed": true` on the
  audio command. Timer and alarm rings are priority and still play.
- **Home Assistant announcements:** unless `announcements` is true, esphomed
  acknowledges an announcement as finished without playing it.
- **Ring:** capped to `quiet_brightness`; the resting ring follows `ring` and
  `indicator`. Listening, thinking and errors still show, dimmed.

The wake word, voice replies and the microphone are not affected.

#### PUT /api/v1/dnd

Changes any of the settings above; send only the ones to change. Unknown
members, a wrong type or an out-of-range value are `400` and nothing changes.

- `enabled` switches the mode now. With the schedule on, the change lasts until
  the next start or end (switched off at 23:00 inside 22:00-07:00, the mode
  comes back the next evening); without it, until it is switched again.
- Changing `schedule`, `start_minute` or `end_minute` drops a hand-made change,
  so the new schedule applies at once.

```json
{ "schedule": true, "start_minute": 1290, "ring": "night_light", "quiet_brightness": 5 }
```

The response is the same as GET. The settings live in
`/data/libreecho/config/dnd.json`, which audiod, esphomed and ledd read; ledd
is told at once. On the first start after updating, ledd moves the old settings
in: night mode becomes the schedule (so it now silences sounds too), its
brightness the quiet brightness, the sleep light the night light, and an old
switch that was on stays on. `PUT /api/v1/led/night` and `PUT
/api/v1/led/sleep` are gone (`404`).

### Network

#### GET /api/v1/network

Returns Wi-Fi association state plus an independent gateway-liveness result. A
`connected` association is not considered healthy until the gateway probe has
succeeded.

**Response:**
```json
{
  "ok": true,
  "data": {
    "state": "connected",
    "connectivity": "healthy",
    "recovery_stage": "none",
    "gateway_reachable": true,
    "liveness_failures": 0,
    "ssid": "MyNetwork",
    "signal": 75,
    "rssi_dbm": -47,
    "ip": "192.0.2.10",
    "gateway": "192.0.2.1",
    "dns": "8.8.8.8, 8.8.4.4",
    "hostname": "libreecho",
    "wifi_mac": "",
    "wifi_mac_factory": "",
    "wifi_mac_configured": "",
    "bt_mac": "",
    "bt_mac_factory": "",
    "bt_mac_configured": "",
    "internet": true,
    "dhcp": true,
    "ssh": true,
    "ssh_available": true,
    "ssh_state": "ready",
    "api_lan": false,
    "api_lan_effective": false,
    "api_lan_forced": false
  },
  "error": null
}
```

`ssh` is the owner's SSH switch (saved in `web-config.json`; the Platform SSH
supervisor follows it within about 2 seconds). It is on by default; only a saved
`false` turns SSH off. `ssh_available` says whether this
image carries SSH at all, and `ssh_state` is the supervisor's non-secret
`account_state`: `ready`, `disabled`, `waiting-for-valid-webui-users`
(switched on but no valid web account yet; accounts named `root`, `.`, `..` or
`libreecho-ssh` keep SSH stopped and cannot be created), `stopped`, or
`unavailable`. SSH accounts are the web accounts, never root.

`connectivity` is one of `unknown`, `healthy`, `degraded`, `recovering`, or
`disconnected`. `gateway_reachable` is `null` until a probe can be completed.
While no default route exists, no probe can run: before this boot has observed
a healthy gateway the liveness result stays `unknown`, and once a healthy
probe has been observed a lost route counts as a failed liveness result.
After this boot has observed a healthy gateway, three consecutive failures arm
bounded recovery: wpa reassociation, then a one-second interface down/up cycle.
If the gateway is still unreachable after both grace periods, `networkd` tries
to atomically reserve `/data/libreecho/network-recovery-reboot.guard` before
submitting `/tmp/reboot.request` to the initramfs reboot supervisor. A successful
submission reports `recovery_stage: reboot-requested`.

The same guarded reboot is requested when the Wi-Fi link itself is lost: once
this boot has observed a healthy gateway, if the device then stays without any
association (including the interface disappearing, as when the MT8163
Wi-Fi/Bluetooth chip hangs and its whole-chip reset fails) for 10 minutes,
`networkd` skips reassociation and the interface cycle, which need a working
radio, and requests the reboot directly. A boot that never reached the gateway
never triggers it, the timer is held while the recovery access point owns the
radio, an explicit `disconnect` resets it, and only one request is made per
outage.

The guard is released once the gateway has answered without a failure for one
hour, so a recovery reboot that worked restores the budget for the next outage.
If the network never stays healthy that long, the guard persists: recovery that
exhausts again after a later daemon or device restart reports
`recovery_stage: exhausted` and does not request another recovery reboot until
the network recovers or an operator removes the guard. A failed or colliding request also reports
`exhausted`; liveness probes continue so a later healthy reply clears the
recovery state without reissuing the failed reboot request. An existing request
is accepted only when its exact content is `reboot`. Each recovery action is
attempted at most once per cycle. The daemon never accesses `/dev/wmtWifi`
directly, preserving the one-radio-transition-per-boot rule.

Liveness probes use a raw ICMP echo on the Wi-Fi interface.
`SO_BINDTODEVICE` is attempted to scope the probe to that interface, but the
MT8163 kernel reports `ENOPROTOOPT` for that option on raw ICMP sockets; that
specific failure is treated as advisory and probing continues. Reply matching
still validates the gateway source address, ICMP identifier, sequence number,
and both header checksums, so an unmatched reply cannot mark the gateway
healthy. Any other bind failure remains fatal and reports the probe as
unavailable.

#### PUT /api/v1/network

`api_lan` is the persisted setting. `api_lan_effective` is the access state
that is actually in force. `api_lan_forced` is true when the daemon was
started with the development-only `--allow-insecure-lan` override, in which
case the effective access remains enabled even if the persisted setting is
false.

**Request:**
```json
{
  "hostname": "myecho",
  "ssh": false,
  "api_lan": true,
  "discoverable": true,
  "nearest_answers": true,
  "wifi_mac": "<six hexadecimal octets>",
  "bt_mac": "<six hexadecimal octets>"
}
```

`wifi_mac` and `bt_mac` are optional persistent overrides. Each must contain
six hexadecimal octets separated by colons or hyphens and must be a unicast
address; send an empty string to clear an override. The values are applied by
the web daemon during the next Linux boot: Wi-Fi uses the platform `ip` tool,
and Bluetooth uses the platform `btmgmt` public-address command. If a target
lacks the required helper or controller operation, startup records a bounded
warning while leaving the configured value visible for diagnosis.

The response fields `wifi_mac` and `bt_mac` report live interface values;
`*_factory` reports board identity values when available; and `*_configured`
reports persisted overrides. Empty strings mean that a value is unavailable or
unset.

`discoverable` (default `true`, persisted, also reported by `GET
/api/v1/network`) advertises this device on the local network. While it is on
and the HTTP listener is reachable from the LAN (any bind other than
loopback), the web daemon holds a `_libreecho._tcp` lease on the
shared `libreecho-mdnsd` responder. The record's instance name is the
hostname; its TXT records are `version` (LibreEcho version), `room` (may be
empty) and `path=/`. Turning it off withdraws the record within a few seconds.
A hostname or room change is re-advertised within about five seconds.

`nearest_answers` (default `true`, persisted, also reported by `GET
/api/v1/network`, exported and imported with the configuration) makes only
the device that heard the wake word best answer when several hear it (#408).
There is nothing to set up: devices on one local network trust each other.
On each wake, `libreecho-waked` broadcasts a claim (LESIG1 type `wake.claim`,
UDP port 6054 on the local network), waits for the other devices' claims, and
passes the wake to the voice assistant only when no claim ranks above its
own. The claim body is `v=2 id=<16 hex> snr=<0..900> level=<-1200..0>
score=<0..1000>`.

Ranking: the wake word's signal-to-noise ratio first (`snr`, tenths of a dB:
the loudest quarter of the last 1.2 s before the detection against the
quietest fifth of the 3 s before it, in the echo-cancelled microphone
signal), so a device that is playing music, sits next to a fan or has a
hotter microphone does not win on loudness alone. Ratios within 1.5 dB count
as equal; then the wake detector's `score` decides, then the raw `level`,
then the lower `id`.

Timing: the window is 300 ms, or `nearest_answers_window_ms` in the saved
configuration (150 to 1000; a key for tuning, not exposed in the API). A
device that hears a claim from more than 150 ms before its own wake treats
that turn as taken and stays quiet. Devices also broadcast a `wake.hello`
every 30 s; a device that has heard no other device for 150 s answers at
once without waiting (after its first 45 s, while it cannot know yet).

Trust: claims are sealed with a key built from a public phrase, not a secret.
Malformed or replayed claims and claims more than 30 s off this device's
clock are ignored, but anything on the local network that speaks this
protocol can make a device stay quiet for a wake. waked re-reads the switch
every two seconds. Its `status` command reports `nearest_answers` with
`enabled`, `paired` (a key is loaded), `active`, `peers`, `window_ms`, `won`,
`yielded`, `alone`, `heard` and `rejected`. A device whose own voice
assistant is not set up should be switched off here: it would still win a
turn it cannot answer.

#### Device pairing and signed wake claims (#450)

Devices in one home share a 32-byte **house key**. The owner creates it on one
device and enters its pairing code on the others. A device without the key
signs nothing and trusts no device. This is off until the owner pairs a
device.

The key is stored in `peer.key` beside the configuration file (mode 0600,
temp file + fsync + rename, no backup copy). It is not part of the
configuration export or any GET answer. `key_id` is a fingerprint of the key
(the first 4 bytes of HMAC-SHA256(key, "LibreEcho key id v1"), in hex). It is
the same on every device paired with that key and does not reveal the key.

**GET /api/v1/network/pairing** returns `{"supported", "paired", "key_id"}`.

**POST /api/v1/network/pairing** (CSRF required):
- `{"action":"create"}` makes a new random key and returns it once as `code`
  (16 groups of 4 hex digits).
- `{"action":"join","code":"..."}` takes the code from another device. Any
  case is accepted, with `-` or spaces between digits.
- `{"action":"show"}` returns `code` again so another device can join.

A paired device answers 409 to `create` and `join` until it is unpaired.
Unknown fields and bad codes answer 400.

The pairing endpoints follow the API's normal authentication. On a device
with no web login and LAN API access on, anyone on the network can call
`show` and read the house key, and with it pose as any paired device. Set up
a login on every paired device.

**DELETE /api/v1/network/pairing** unpairs this device and removes the key.

**Message authentication.** Signed device-to-device messages use one MAC (`src/peer_auth.h`):

```
mac_key = HMAC-SHA256(house_key, "LibreEcho peer mac v1")
mac     = HMAC-SHA256(mac_key, "LESIG1\n" type "\n" ts "\n" nonce "\n" body)
```

`type` is `[a-z0-9.-]{1,32}`, `ts` is decimal Unix seconds and `nonce` is 32
lowercase hex digits. A distinct `type` per message kind keeps a signature
for one kind from being accepted as another. The nearest-device wake claims
(`wake.claim`, see `nearest_answers` above) use the sealed form
`LESIG1 <key_id> <type> <ts> <nonce> <mac>\n<body>`. The receiver checks the
key id, the MAC (constant time), the type and a time window, and keeps a
64-entry replay cache. That cache fails closed: when it is full of in-window
messages, anything as old as an evicted entry is refused.

#### GET /api/v1/network/wifi/scan

Scan for WiFi networks. Results are ordered with 5 GHz networks first, then by
signal strength (strongest first), with SSID as a stable tie-breaker. The
response is bounded to the first 12 distinct results for the fixed adapter
message size. Every result retains frequency_mhz, channel, band, rssi_dbm, and
advertised security capabilities. WPA3/SAE advertisements remain visible.

While the recovery access point owns the single radio its net-up helper has
stopped wpa_supplicant, so this route serves the scan through the kernel's
AP-forced scan (the `NL80211_SCAN_FLAG_AP` request `iw dev <iface> scan
ap-force` makes) instead of the supplicant. The setup and recovery portals'
automatic and manual **Scan again** actions therefore keep working in the exact
flow that offers them.

`security` is `open`, `wpa2`, `wpa3-transition` (WPA2-PSK and WPA3-SAE),
`wpa3-only`, or `wpa`. `wpa2_attempt` is true only when the advertisement
includes a WPA2/PSK path that the shipped client can explicitly try. A
`wpa3-only` network remains visible but does not receive a WPA2 button.

**Response:**
```json
{
  "ok": true,
  "data": {
    "networks": [
      {
        "ssid": "MyNetwork", "security": "wpa3-transition",
        "capabilities": "WPA2-PSK, WPA3-SAE", "signal": 75,
        "rssi_dbm": -54, "frequency_mhz": 5180, "channel": 36,
        "band": "5 GHz", "wpa2_attempt": true
      },
      {
        "ssid": "WPA3Only", "security": "wpa3-only",
        "capabilities": "WPA3-SAE", "signal": 45,
        "rssi_dbm": -68, "frequency_mhz": 2412, "channel": 1,
        "band": "2.4 GHz", "wpa2_attempt": false
      }
    ]
  },
  "error": null
}
```

#### POST /api/v1/network/wifi/connect

Connect to a WiFi network. The `security` field accepts exactly `open` or `wpa2`;
if omitted, it defaults to `wpa2` for backward compatibility. For a scan result
with `wpa2_attempt: true`, the UI's explicit **Try WPA2** action submits
`security: "wpa2"`. This is a bounded compatibility attempt only: the client
does not claim WPA3/SAE support, and the response/error reports the actual
association result.
Malformed or unsupported security values are rejected with HTTP 400 before any
adapter request is made.

**Request:**
```json
{
  "ssid": "MyNetwork",
  "password": "secret123",
  "security": "wpa2"
}
```

For an open network, use `"security": "open"` and omit `password`. The endpoint
never silently converts an invalid security value to an open or WPA2 network.

**Response:**
```json
{
  "ok": true,
  "data": { "state": "connecting" },
  "error": null
}
```

Invalid security values return the standard error envelope with HTTP 400.

#### POST /api/v1/network/wifi/disconnect

Disconnect from WiFi.

**Response:**
```json
{
  "ok": true,
  "data": { "state": "disconnected" },
  "error": null
}
```

### System Control

#### GET /api/v1/system

Returns system information, NTP synchronization, PMIC RTC persistence, and OTA
state. The hardware clock is maintained in UTC.

**Response:**
```json
{
  "ok": true,
  "data": {
    "update_channel": "stable",
    "ota": {
      "supported": false,
      "design": "A/B",
      "current_slot": "A",
      "inactive_slot": "B",
      "state": "idle",
      "progress": 0,
      "rollback_available": false
    },
    "timezone": "UTC",
    "timezone_name": "",
    "timezone_source": "manual",
    "boot_estimate_seconds": null,
    "ntp": true,
    "ntp_state": "synchronized",
    "ntp_servers": "time.cloudflare.com,time.nist.gov,ntp1.npl.co.uk,ntp2.npl.co.uk",
    "last_sync_epoch": 1784927059,
    "clock_valid": true,
    "clock_source": "ntp",
    "rtc_available": true,
    "rtc_persisted": true
  },
  "error": null
}
```

The legacy `boot_estimate_seconds` field is always `null`: no end-to-end
restart measurement is available. Daemon-start uptime is not a restart duration.
The browser ignores old numeric estimates (including those from older builds)
and shows indeterminate reconnect progress until the device answers again.
No restart duration is persisted or inferred from daemon-only restarts.

#### GET /api/v1/system/boot

Reports the boot-control record `libreecho-init` writes to userdata on every
boot. The preloader refuses a slot whose retry count reaches zero while its
success flag is `0`, and only `libreecho-bootctl confirm` clears that countdown,
so this record is the evidence that explains a device which stopped booting.

`available` is `false` when no record exists on the image; nothing is inferred.
`state` is `booting`, `pending`, `confirmed`, `failed`, `restarting` or
`skipped` (`unknown` if the record is malformed), and `confirmed` mirrors
`state == "confirmed"`. `last_check` names the check that last failed, or
`services-degraded` when the boot/recovery plane passed while the complete
application service graph did not — `strict_graph` records that observation, and
`mode` distinguishes a `first-boot` confirmation from an `ota` one.
`running_slot_tries` is the remaining number of attempts the bootloader will
grant the running slot, and `history` carries one bounded line per boot with the
previous boot's verdict.

**Response:**
```json
{
  "ok": true,
  "data": {
    "available": true,
    "state": "failed",
    "mode": "first-boot",
    "confirmed": false,
    "running_slot": "a",
    "selected_slot": "a",
    "pending_slot": "-",
    "boot_count": 4,
    "attempt": 6,
    "passed": 1,
    "last_check": "services-degraded",
    "strict_graph": false,
    "running_slot_tries": 0,
    "running_slot_success": 0,
    "slot_a": { "priority": 15, "tries": 0, "success": 0 },
    "slot_b": { "priority": 14, "tries": 7, "success": 0 },
    "history": [
      "epoch=1700000000 boot=4 mode=first-boot running=a selected=a pending=- a=15/0/0 b=14/7/0 prev=failed:services-degraded prev_slot=a"
    ]
  },
  "error": null
}
```

#### POST /api/v1/system/reboot

Reboot device. Requires `X-LibreEcho-Confirm: confirm-device-action`.

**Response:**
```json
{
  "ok": true,
  "data": { "accepted": true },
  "error": null
}
```

#### POST /api/v1/system/reboot-bootloader

Restarts the device into the bootloader's installer (fastboot). Requires
`X-LibreEcho-Confirm: confirm-device-action`. The daemon only writes the one-shot
request file `/tmp/reboot.request` containing `fastboot` (the path can be
overridden for tests with `LIBREECHO_REBOOT_REQUEST`); the init supervisor reads
it, writes the bootloader command and performs the reboot. Returns HTTP 503 if
the request file cannot be written and HTTP 501 when the daemon is not running as
root or the backend has no such action. The bootloader clears its one-shot
command on entry, so `fastboot reboot` (or a power cycle) returns to LibreEcho
without reinstalling. The supervisor refuses the request, without rebooting,
unless the Kaeru boot chain is proven present.

**Response:**
```json
{
  "ok": true,
  "data": { "accepted": true },
  "error": null
}
```

#### POST /api/v1/system/shutdown

Shutdown device. Requires confirmation.

#### POST /api/v1/system/factory-reset

Permanently removes every file and nested directory below the product image's
`/data/libreecho/config` and `/data/libreecho/secrets` directories, including
device-local accounts, setup completion, Wi-Fi profiles/PSKs, assistant
credentials, timers, and all mutable user configuration. The daemons that own
that state are stopped first and confirmed stopped -- including the service
supervisor, which would otherwise restart a deliberately stopped daemon or
finish a recovery it had already started, and waked, which opens its microphone
dump output inside the reset scope once its startup work is done rather than
reading it from the persistent configuration -- and any that could not be
stopped aborts the reset before anything is removed. The reset then synchronizes
both persistent directories and reboots. Installed feature payloads, OTA
artifacts, and release identity outside those directories are preserved.
The operation requires `X-LibreEcho-Confirm: confirm-device-action`; missing
directories are accepted, while any unexpected deletion or durability failure
aborts the reboot, restores the stopped daemons, and returns HTTP 503. A
restored microphone and wake-word pair is restarted as a unit, microphone
service first, so the restarted consumer attaches to a stream it can use.
Unprivileged Linux deployments and backends without destructive-action support
return HTTP 501.

#### GET /api/v1/system/update

Reports signed A/B update state: installed and latest verified versions, the
source and channel, check timestamps and errors, pending activation, slots,
rollback state, the identity of the candidate the last completed check
resolved, and whether the installed helper supports unsigned manual uploads.

```json
{
  "ok": true,
  "data": {
    "supported": true,
    "current_slot": "b",
    "inactive_slot": "a",
    "state": "idle",
    "progress": 0,
    "pending_reboot": false,
    "pending_version": "",
    "installed_version": "LibreEcho OS 0.13.9",
    "latest_version": "0.14.0",
    "resolved_release_tag": "radar-puffin-build-0123456-0123456789abcdef-fedcba9876543210",
    "ota_sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
    "channel": "dev",
    "source": "github-releases",
    "source_reachable": "true",
    "check_status": "update-available",
    "check_error": "",
    "last_check_epoch": 1789000000,
    "last_success_epoch": 1789000000,
    "automatic_updates": false,
    "rollback_available": false,
    "rollback_version": "",
    "allow_unsigned": false,
    "max_upload_bytes": 33554432,
    "max_upload_ceiling_bytes": 33554432
  },
  "error": null
}
```

`resolved_release_tag` and `ota_sha256` are additive to the check record written
by the update helper. They name the candidate the last completed check
resolved, so an available development build can be identified exactly rather
than by a version string that successive builds share:

- `resolved_release_tag` is the immutable GitHub release tag the pointer
  resolved to, matching
  `radar-puffin-(build|nightly)-<7 hex>-<16 hex>-<16 hex>`.
- `ota_sha256` is the lower-case SHA-256 the device verifies the OTA download
  against: exactly 64 hexadecimal digits.

Both are empty strings when the check resolved no immutable candidate: a
`stable` candidate (which has no immutable tag of its own), a failed check, a
superseded in-flight status, a device that has not checked yet, or an update
helper older than these keys. The UI must render the version-only result in
that case rather than inventing or remembering an identity, and a client must
treat an absent key, an empty value, and a value that does not match the
grammar above as equally unknown. A malformed or oversized value is never
truncated into a plausible-looking tag or digest; it is reported as empty.

Every field of this response is read from one snapshot of the device's check
record, so a check that lands while the response is assembled cannot describe
two different checks at once: a client never sees an `up-to-date` status beside
the next check's release tag.

#### PUT /api/v1/system/update/channel

Select the signed GitHub Releases channel. Changing the channel clears the
previous check result; run the update check again before installing.

```json
{"channel":"stable"}
```

`channel` must be `stable` or `dev`.

#### POST /api/v1/system/update/upload

Upload a manually selected OTA tar to the inactive slot. The upload is
signature-verified by default and requires `X-LibreEcho-CSRF`.

`GET /api/v1/system/update` reports two sizes for this endpoint:

| Field | Meaning |
| --- | --- |
| `max_upload_ceiling_bytes` | The fixed ceiling, 33554432 (32 MiB). A body larger than this is always refused. |
| `max_upload_bytes` | What this device will actually accept: the ceiling, capped by the free space on the filesystem the package is staged to, less a margin for the installer. Never greater than the ceiling. |

Read `max_upload_bytes` and show it before a file is chosen. The package is
streamed to a file under `/data/libreecho/update/incoming/` before the installer
is handed it, so a device with less free space there than the ceiling cannot
take a package of that size no matter what the ceiling says. Both limits are
checked before the body is read: a body over the ceiling answers `413` with
`reason: update_size` and the generic message, and a body under the ceiling but
over what the device can stage answers `413` naming the device's own limit.
Sending it anyway costs the whole upload before it fails.

The two differing means free space is the binding limit rather than the ceiling,
which is worth telling the user apart — one says the package is too big, the
other says the device needs clearing out.

The device does not report the size of the image already installed in a slot, so
a client can only show the size of the file it is about to send.

`GET /api/v1/system/update` reports `allow_unsigned: true` only when the
installed update helper supports unsigned manual installation. When that flag
is true, clients may send `X-LibreEcho-Allow-Unsigned: 1` for this upload only.
That bypasses signature verification for the selected package; fetched and
automatic updates never honor the header. The UI explicitly warns about this
trust decision before uploading.

#### GET /api/v1/system/ntp

Returns the time servers (#369). `servers` is the saved override as a
comma-separated list, or `""` when the image defaults apply; `custom` says
which. `defaults` lists the image's public servers and `active` the peers the
time daemon is using now (from `/run/libreecho/time.status`).

```json
{ "servers": "192.168.1.1,ntp.lan", "custom": true,
  "defaults": "time.cloudflare.com,time.nist.gov,ntp1.npl.co.uk,ntp2.npl.co.uk",
  "active": "192.168.1.1,ntp.lan" }
```

#### PUT /api/v1/system/ntp

Sets up to four time servers, separated by commas or spaces, as host names or
IPv4/IPv6 addresses. Each is 1–253 characters of letters, digits and `.-_:`,
the same rules `libreecho-timed` applies. They are written atomically as
`server <peer>` lines to `/data/libreecho/config/ntp.conf` (beside
`web-config.json`, mode 0600), the persistent override described in
`docs/TIMEKEEPING.md`. An empty string removes the override so the image
defaults apply again.

```json
{ "servers": "192.168.1.1, ntp.lan" }
```

The time daemon reads its peers only at start, so on a device it is restarted
and the response (the GET body) reports `"applies": "now"`;
`"next-start"` means the file was saved but no restart was possible (the mock
backend). A fifth server, any other character, or a non-string is rejected with
400 and the saved file is left untouched; 503 means the file could not be
written or the time daemon could not be restarted.

#### GET /api/v1/system/timezone

Returns the configured timezone, the IANA name it was picked as, and who sets it:

```json
{ "timezone": "GMT0BST,M3.5.0/1,M10.5.0", "name": "Europe/London", "source": "manual" }
```

`name` is `""` when unknown (an older client, or a zone Home Assistant sent).
`source` is `manual` or `home_assistant`.

#### PUT /api/v1/system/timezone

Sets the timezone as a POSIX TZ string, for example `CST6CDT,M3.2.0,M11.1.0`.
There is no zoneinfo database on the device, so Olson names such as
`America/Chicago` are **not** accepted as `timezone` (400; libc would read the
name as a zone with no offset and silently run on UTC); the web UI maps them
with its own table (`web/js/timezones.js`, generated from tzdata by
`tools/generate-timezones.py`). `name` optionally records the IANA name so the
picker can show it again; it is cleared when omitted.

```json
{ "timezone": "CST6CDT,M3.2.0,M11.1.0", "name": "America/Chicago", "source": "manual" }
```

Angle-bracket names, as tzdata and Home Assistant write zones without a letter
abbreviation (`<+04>-4`), are stored with letters instead (`LST-4`, and `LDT`
for a second name): the offsets and rules are unchanged, only the abbreviation
`%Z` prints differs, and the initramfs only exports plain characters as `TZ`.

`"source": "home_assistant"` makes esphomed take the zone Home Assistant
reports over the ESPHome connection (GetTimeResponse, sent for HA's configured
zone) and store it as `timezone`, with `name` cleared. `timezone` is optional
then: the current zone stays in use until HA reports one. While HA is the
source, the zone in `web-config.json` is authoritative and is never
overwritten by the web daemon's copy.

The daemons that render local time or schedule by it (do not disturb, the
assistant's clock, the live-session time tool, and `timerd`) follow the stored
zone within about ten seconds, so the response reports `"applies": "now"`.
When `timerd` sees a new zone it moves every pending alarm and reminder to the
same local time of day in the new zone (a 09:00 alarm stays a 09:00 alarm);
countdown timers, a ringing alarm and a snoozed alarm are not moved. Every
other daemon gets the zone as `TZ` at the next boot. Anything that is not a plausible TZ string, name or source is
rejected with 400 rather than written.

#### GET /api/v1/system/features

Reports the optional feature switches. They are off by default.

**Response:**
```json
{
  "ok": true,
  "data": {
    "simulation": false,
    "usb_host": false,
    "usb_role": "device",
    "usb_role_supported": true,
    "https": false,
    "https_active": false,
    "https_port": 8443,
    "https_expires": "<certificate not-after date; empty until a certificate exists>",
    "https_fingerprint": "<SHA-256 fingerprint; empty until a certificate exists>",
    "acoustic_events": false,
    "acoustic_events_available": false
  },
  "error": null
}
```

`usb_host` reports whether the OTG port is currently in host mode, `usb_role` is
the raw role read back from the kernel (`device`, `host` or `none`), and
`usb_role_supported` is `false` on hardware or images with no switchable role.

`https` is the persisted preference for serving HTTPS after the next restart;
`https_active` reports whether the HTTPS listener is active now, while
`https_port`, `https_expires` and `https_fingerprint` describe the active
certificate (or are zero/empty when HTTPS is inactive).

`acoustic_events` is a persisted preference reserved for future acoustic-event
detection. Detection is not implemented, so `acoustic_events_available` is
always `false`; clients must gate any acoustic-event UI or claims on that field
rather than on the preference alone.

`simulation` gates `POST /api/v1/audio/simulate`, which plays rendered speech
into the microphone path so wake-word detection, speech-to-text and the
assistant can be exercised without speaking in the room. It is a testing
capability rather than something a live device should offer, so while it is off
the endpoint answers `403` and the web interface hides its Simulation page.

`https` is the persisted HTTPS switch; `https_active` reports whether the TLS listener is serving on this boot, and `https_port`, `https_expires` and `https_fingerprint` describe the listener and the self-signed certificate the device generates and keeps beside its configuration.

#### PUT /api/v1/system/features

Switches one or more feature settings on or off. The persisted settings are
saved with the rest of the configuration, and the response is the new feature
state. Send any supported boolean field; `simulation` is not required when
updating only `acoustic_events` (or `https`).

```json
{ "acoustic_events": true }
```

`simulation`, `https` and `acoustic_events` must each be booleans when present;
anything else is rejected with `400`, including a mixed update where one field
is valid and another is not. `acoustic_events` only stores a preference for the
future detector: because detection is not implemented,
`acoustic_events_available` remains `false` and clients must not present the
preference as active detection.

```json
{ "simulation": true, "acoustic_events": false }
```

`simulation` gates `POST /api/v1/audio/simulate`, which plays rendered speech
into the microphone path so wake-word detection, speech-to-text and the
assistant can be exercised without speaking in the room. It is a testing
capability rather than something a live device should offer, so while it is off
the endpoint answers `403` and the web interface hides its Simulation page.

`https` stores whether the HTTPS listener should be enabled after the next
restart; it does not take effect until then.

`usb_host` moves the OTG port between host mode, where an attached USB drive is
enumerated, and device mode, where the port serves ADB:

```json
{ "usb_host": true }
```

The port cannot do both at once. Unlike `simulation` this is **not persisted**:
`libreecho-init` pins the role back to device on every boot, so a stored setting
can never leave the ADB gadget — this device's only recovery path — switched
off. It is applied immediately and answers `501` when the running kernel exposes
no switchable USB role.

The switch is written to the kernel's `usb_role` class, not to the MUSB `mode`
attribute. Writing `mode` blocks until a USB session that cannot occur while the
port is powered by a host, and takes the ADB gadget down with it; the role
switch is register writes only and returns immediately.

`https` enables or disables the HTTPS listener:

```json
{ "https": true }
```

The listener binds at startup, so the change is stored and applies after a restart; disabling it also removes the persisted sessions.

### HTTPS certificate and private CA

Both routes need the CSRF header on writes. Each returns the usual envelope; a
failed write changes nothing on disk. On builds without TLS (`tls_available`
false) every write answers 501.

**`GET /api/v1/https/certificate`** returns `tls_available`, `custom` (an owner
certificate is installed), `https_expires` and `https_fingerprint` for the
certificate in use. The private key is never returned.

**`PUT /api/v1/https/certificate`** takes `{"certificate_pem": "...", "private_key_pem": "..."}`.
The certificate must parse, the key must be unencrypted and match it, and the
certificate must not have expired; otherwise the answer is 400. A valid pair
replaces the self-signed certificate in the configuration directory. New TLS
connections use it immediately, and boot keeps it rather than regenerating a
self-signed pair while the custom marker exists.

**`DELETE /api/v1/https/certificate`** removes the owner certificate and generates a
new self-signed pair.

**`GET /api/v1/https/private-ca`** returns `configured`.

**`PUT /api/v1/https/private-ca`** takes `{"ca_pem": "..."}` with one or more CA
certificates (basic constraints CA:TRUE). The system roots and the CA are written
to `trust-bundle.pem` in the configuration directory, so the CA is added to the
roots and never replaces them. Verification stays on. The Home Assistant service
(`esphomed`) reads the bundle when it next starts.

**`DELETE /api/v1/https/private-ca`** removes the CA and the bundle built from it.

The web UI does not yet have a certificate page; these routes are the supported
path for now. Radio streams and OTA downloads are outside this change (see the
release notes).

### Configuration

#### GET /api/v1/config

Returns API configuration.

**Response:**
```json
{
  "ok": true,
  "data": {
    "api_version": 1,
    "os_version": "LibreEcho OS 0.14.0",
    "csrf_token": "<64-character per-boot token>",
    "authentication": "development-disabled",
    "bind_policy": "lan-development",
    "max_request_body": 16384,
    "ui_theme": "classic",
    "color_mode": ""
  },
  "error": null
}
```

`ui_theme` (`classic` or `setup`) and `color_mode` (`dark`, `light`, or `""`
when not chosen on the device) are the saved appearance, public so that pages
can apply it before sign-in. They are cosmetic and carry nothing sensitive.

#### GET /api/v1/ui/preferences
#### PUT /api/v1/ui/preferences

Read or set the appearance (#188): `{"ui_theme":"classic"|"setup","color_mode":"dark"|"light"|""}`.
`color_mode` is `""` until the owner picks one; a PUT with `"color_mode":""`
clears the device choice again, so a client can save back the body GET returned.
A PUT may send either field or both; any other member, a duplicate, an unknown
value or an empty object is `400`, and nothing is changed. The values are saved
in `web-config.json` and carried by configuration export/import. `setup` applies
the setup wizard's palette to the control centre in dark mode; light mode keeps
the classic light theme. Until the owner picks a `color_mode`, each browser keeps
its own light/dark choice; the header ☼ button saves one.

**Response:** `{"ui_theme":"setup","color_mode":"dark"}`.

#### GET /api/v1/config/export

Export the confirmed-safe configuration as JSON. The export remains useful on
Linux when an optional hardware adapter is absent: `partial` is `true` and
the omitted field names are listed in `unsupported`. Passwords, Wi-Fi PSKs,
authentication material, logs and media metadata are never included.

**Response:** The configuration object is returned in the normal API envelope.
The mock backend normally returns `partial: false` and `unsupported: []`.
`hostname_persisted: true` distinguishes a user/config-selected hostname from
the IDME-derived first-boot default. When audio is available the export also
holds the owner equaliser and speaker boost as `eq_preset`, `eq_bass`,
`eq_low_mid`, `eq_high_mid`, `eq_treble` (dB, steps of 0.5) and `boost_db`;
import accepts them optionally with the rules of `PUT /api/v1/audio`.

#### POST /api/v1/config/import

Import configuration from JSON.

**Request:** Raw config JSON (same format as export).

**Response:**
```json
{
  "ok": true,
  "data": { "restored": true, "schema_version": 1 },
  "error": null
}
```

### Logs & Diagnostics

#### GET /api/v1/logs

Returns recent log entries.

**Response:**
```json
{
  "ok": true,
  "data": {
    "entries": [
      {
        "timestamp": 1721476800,
        "boot_seconds": 42,
        "level": "info",
        "message": "LibreEcho web daemon started"
      }
    ],
    "bounded": true,
    "capacity": 128
  },
  "error": null
}
```

#### GET /api/v1/logs/stream

Returns SSE-formatted log stream (one-shot). Each entry includes
`boot_seconds` when produced by the current logging protocol; this monotonic
value remains useful when the device wall clock is not synchronised.

#### GET /api/v1/diagnostics

Returns diagnostic information. The `wake word` check requires recent capture
and inference progress, not just a reachable process, loaded model, or positive
voice activity detection. It reports `degraded` for missing/stale evidence,
`disabled` when wake is intentionally disabled, and `muted` when microphone
privacy is enabled. Healthy mock fixtures report `development`, never hardware
acceptance.

**Response:**
```json
{
  "ok": true,
  "data": {
    "checks": [
      { "name": "configuration", "status": "ok" },
      { "name": "backend", "status": "ok" },
      { "name": "hardware adapters", "status": "development" }
    ]
  },
  "error": null
}
```

#### GET /api/v1/storage/usb

Lists a USB drive attached to the OTG port.

**Response:**
```json
{
  "ok": true,
  "data": {
    "present": true,
    "device": "sda",
    "partition": "sda1",
    "size_bytes": 124006694912,
    "filesystem": "exfat",
    "mounted": true,
    "path": "/run/libreecho/usb",
    "entries": [{ "name": "Music", "directory": true, "size_bytes": 0 }],
    "entry_count": 1
  },
  "error": null
}
```

The port must be in host mode first — `PUT /api/v1/system/features {"usb_host":
true}`. In device mode the kernel enumerates no disk and this answers
`present: false`, which is the same answer as no drive being plugged in.

The mount is read-only (`MS_RDONLY|MS_NOSUID|MS_NODEV`) and nothing in this
endpoint writes to the drive. Bounded like the rest of the API: the first disk,
its first partition, and at most 64 top-level entries. Invalid paths return
`400`; methods other than `GET` return `405`.

#### POST /api/v1/storage/usb/play

Starts an MP3 file from the attached USB drive through `radiod`. The request
body must contain a path relative to the drive root:

```json
{ "path": "Music/track.mp3" }
```

The path is limited to 255 bytes and is rejected if any path component is `.`
or `..`, contains a backslash, or starts with a slash. Ordinary names such as
`a..b.mp3` are allowed. The file must exist, be a regular file, and have
an `.mp3` extension. Other formats return `415` because this image has no AAC
decoder. The response is an ordinary success envelope; the shared radio stop
operation (`POST /api/v1/integrations/radio/stop`) also stops USB playback.
Methods other than `POST` return `405`.

#### GET /api/v1/diagnostics/kernel

Returns the tail of the kernel ring buffer, most recent last, bounded to the
last 80 records and drained non-blocking from `/dev/kmsg`.

**Response:**
```json
{
  "ok": true,
  "data": {
    "lines": ["usb 1-1: new high-speed USB device number 2 using musb-hdrc"],
    "count": 1
  },
  "error": null
}
```

This exists because switching the USB port to host mode removes the ADB gadget,
which is the only root shell this image offers (SSH, when included, signs in as
non-root web accounts). The kernel
log therefore becomes unreadable over USB at precisely the moment it matters,
such as when checking whether an attached drive enumerated. Reading it over the
network closes that gap.

#### GET /api/v1/diagnostics/kernel.log

Streams the complete output of `dmesg` as an attachment. The response is
`text/plain; charset=utf-8` with `Content-Disposition:
attachment; filename="libreecho-kernel.log"` and chunked transfer encoding; it is
not wrapped in the JSON response envelope. If kernel-log access is unavailable,
it returns HTTP 503 with the standard JSON error envelope before sending any
success headers. The server allows at most four concurrent kernel-log workers.

#### POST /api/v1/diagnostics/export

Create and return a bounded structured diagnostic bundle for attachment to a
private or public report. The action requires the normal authenticated API
session (when authentication is configured) and `X-LibreEcho-CSRF`; an empty
JSON object is the request body. The response is ordered consistently and is
capped at 24 KiB of bundle data, so this endpoint does not create a server-side
temporary file or archive.

The bundle includes public-safe product/release identity (including source
commit/digest, running web-service identity, channel, slot/update state and
kernel/UI/platform fields when available), system resource summaries,
reset/pstore summaries, network liveness without SSID/addresses, audio and
voice health, Bluetooth/profile state without remote identifiers, playback
state without media metadata, privacy/button capability state, and up to eight
recent web log entries. Unavailable or malformed subsystem data is represented
as `available: false` or a bounded placeholder and does not abort the export.

**Response:**
```json
{
  "ok": true,
  "data": {
    "schema_version": 1,
    "format": "libreecho-diagnostic-bundle",
    "bounded": true,
    "max_bytes": 24576,
    "summary": "backend=mock;network=healthy;audio=available;bluetooth=disabled",
    "release_identity": {
      "product_version": "LibreEcho OS 0.13.5",
      "channel": "stable",
      "active_slot": "unavailable",
      "pending_slot": "unavailable",
      "ota_state": "idle",
      "source_commit": "public-build-identity",
      "running_service": { "name": "libreecho-web", "version": "LibreEcho OS 0.13.5" }
    },
    "network": { "available": true, "connectivity": "healthy", "gateway_reachable": true },
    "manifest": {
      "redactions": ["wifi_credentials", "ssid_bssid", "ip_addresses", "bluetooth_addresses", "owner_identifiers", "tokens_cookies", "private_paths", "media_metadata"]
    }
  },
  "error": null
}
```

The manifest also lists omitted private keys, OTA signing material, raw pstore
and requester-supplied paths. The browser's **Download diagnostic bundle**
action downloads this response as JSON and offers its short `summary` for
copying into an issue template. No server-side temporary file is created.

### Wake Word

Read-only health fields: `health_available`, `model_loaded`, `capture_active`,
`processed_frames`, `capture_age_ms`, `inference_active`, `inference_age_ms`.
Ages use monotonic time; `-1` means no usable observation. Capture is fresh for
2,000 ms and inference for 5,000 ms. Silence counts as capture progress; VAD
indicates speech, not stream liveness. Missing fields from an older daemon are
unknown, not healthy. A loaded model with stalled capture or inference is
reported degraded in diagnostics. These fields cannot be changed through PUT.

Returns wake word state. When the wake-word service is absent, this remains a
successful `200` response with `data.available: false` and
`data.unavailable: true`.

**Response:**
```json
{
  "ok": true,
  "data": {
    "enabled": true,
    "wake_word": "LibreEcho",
    "sensitivity": 68,
    "cooldown_ms": 2000,
    "model_status": "loaded",
    "detected_count": 5,
    "cpu_cost_percent": 15,
    "memory_cost_mb": 50,
    "local_processing": true
  },
  "error": null
}
```

#### PUT /api/v1/wake-word

Update detection sensitivity without resubmitting or changing the model.

**Request:**
```json
{
  "sensitivity": 75
}
```

The installed on-device model determines the phrase. The bundled `waked`
reports `Alexa` and accepts only `Alexa` or `alexa` through its existing
`set_word` command; LibreEcho, Computer, Echo and Custom model are not installed
choices. Unsupported selections fail rather than switching models. The web UI
therefore displays the adapter-reported word read-only and saves sensitivity
only. Owner-staged models are managed by the endpoints below; training is not
part of this API.

Home Assistant can select or disable the installed Alexa model through the
ESPHome native API with its `esphome_active_wake_word` setting. The web page reports the wake adapter, not that HA
selection or proof that voice capture is active. Existing settings are not
migrated or rewritten by viewing the page or saving sensitivity.

#### Owner-staged wake models

An owner-staged model is a microWakeWord folder under
`/data/libreecho/wakeword-models/<name>/` holding exactly two regular files:
`<name>.tflite` (TensorFlow Lite Micro model) and `<name>.json` (its manifest).
The manifest declares `type: "micro"`, `version: 2`, a non-empty `wake_word`,
`model` equal to `<name>.tflite`, and a `micro` object with
`probability_cutoff` (0–1), `sliding_window_size`, `feature_step_size` and
`tensor_arena_size` (1–65536 bytes). The model must have one subgraph, an int8
`[1, N, 40]` input, a uint8 `[1, 1]` output, and only the operators the device
resolver registers. The contract is in `docs/wake-word-training.md` in the
product repository. The stock model is always installed and remains the
default. Folder names may use letters, digits, `.`, `_` and `-`, may not start
with `.`, may be 63 characters at most; `alexa` and `vad` are reserved.

The bundled `vad` folder is copied to
`/data/libreecho/wakeword-models/vad/` the first time an owner model runs, so
every word folder shares one VAD model beside it. That copy is not listed as a
selectable word. A folder holding anything other than the required pair fails
the check and the device falls back to the stock word.

Uploads are chunked because a request body is capped at 16 KiB: each file is
sent as base64 chunks that decode to at most 8192 bytes, a model file is at
most 8 MiB, a manifest at most 64 KiB, and a chunk's `offset` must equal the
bytes already staged for that file. Nothing is installed until `commit`
passes.

`GET /api/v1/wake-word/models` lists committed folders with validation results:

```json
{
  "ok": true,
  "data": {
    "stock": {"name": "alexa", "wake_word": "Alexa", "phrase": "Alexa"},
    "selected": "my-word",
    "selection_error": false,
    "models": [
      {"name": "my-word", "phrase": "My Word", "valid": true, "reason": "", "bytes": 2650112, "selected": true}
    ],
    "truncated": false,
    "limits": {"files": 2, "file_bytes_max": 8388608, "chunk_bytes_max": 8192}
  },
  "error": null
}
```

`PUT /api/v1/wake-word/model` with `{"model": "my-word"}` selects a committed
folder; `{"model": "alexa"}` or `{"model": ""}` selects the stock model.
The selection is written to `/data/libreecho/config/wake-model`, mirrored into
`esphome_active_wake_word` for Home Assistant, and applied immediately: the
response is `200` with `{"selected": "my-word", "restarting": true}` and the
main process restarts the wake service (`libreecho-waked.init restart`, which
also bounces `micd` because it holds waked's only stream offer). Concurrent
selections coalesce into one restart. There is no `restart_required` field; the
new model is in use once the restart completes. A folder that fails the check
cannot be selected (`400`), and a missing one returns `404`.

`POST /api/v1/wake-word/models/{name}/files/{file}` with
`{"offset": 0, "data": "<base64>"}` stages one chunk. `file` is `<name>.json`
or `<name>.tflite` for that folder.

`POST /api/v1/wake-word/models/{name}/commit` checks the staged files and moves
the folder into place. The check covers the two file names and sizes, every
manifest field and the arena cap, and the model's FlatBuffer structure: bounds,
one subgraph, the input and output tensor types and shapes, the allowed
operators, and the absence of a custom operator. A folder that fails is
discarded and the `422` response says why.

`DELETE /api/v1/wake-word/models/{name}` removes a folder and every file in it.
The selected folder cannot be removed (`409`); select the stock model first.
Folders left by the openWakeWord releases hold `.onnx` files; the listing marks
them invalid with a reason naming openWakeWord, and this call removes them.

The wake status reports the loaded model: `wake_word` is `Alexa` for the stock
model and the manifest's `wake_word` (or a prettified folder name) for an
owner-staged one, and `model` is `alexa` or the folder name. Detection events
carry at most 23 characters of the name. The ESPHome/Home Assistant voice
configuration lists the stock model plus every
valid staged model with the same derived phrase, reports the selection file's
model as active, and accepts any listed id in `VoiceAssistantSetConfiguration`
(an empty list disables wake). Selecting there writes the same selection file
and mirrors the id, so both surfaces stay in agreement.

#### POST /api/v1/wake-word/test

Trigger wake word test.

**Response:**
```json
{
  "ok": true,
  "data": { "detected": true },
  "error": null
}
```

### Buttons

#### GET /api/v1/buttons

Returns the saved button settings and the live capability state reported by
`libreecho-buttond`. `available` is true only for a fresh connected status
record. `volume_capable`, `hardware_mute`, and `action_capable` reflect the
keys found on the currently discovered evdev devices; `stale` is true when the
status record is missing, disconnected, or older than 15 seconds.

`privacy_latch` reports the kernel's privacy latch, which lights the lamp in the
mute button: `true` when it is engaged, `false` when it is released, and `null`
when there is no fresh reading — absence of a reading is not evidence that the
latch is released. Software cannot assert or release that latch, and while it is
engaged the button owns the lamp. `hardware_mute` above is a capability ("this
device has a mute button"), not a state. On an image without the mute-lamp
control the latch is the only source for the lamp's state: a software mute
(`microphone_muted` on `/audio`) lights the light ring and leaves the lamp dark,
because the lamp is wired to the latch rather than to the audio path. Where
`lamp_control` below is `true`, a software mute lights that lamp as well, which
is what that field reports.
`lamp_control` reports whether software can light the lamp in the mute button at
all: `true` when the kernel exposes the mute-lamp control and last accepted a
write, `false` when the kernel refuses the write outright (a board whose hardware
latch owns the line) or software cannot write the attribute at all (an image that
predates the control, or a driver that has not bound yet), and `null` when there
is no fresh reading or nothing has tested the control yet — a daemon that has not
tried to write it has not learned that software cannot. Only a definite kernel
refusal settles the question: a missing attribute, or any failure that may pass,
is probed again, so a driver that binds later turns the field `true` without
restarting the daemon. A write the kernel defers while the button's latch is
engaged is not a refusal either: the request is recorded and applied when the
line is free, so the field keeps the answer it already had — `null` while nothing
has tested the control, and `true` where a write has already been accepted, since
a deferral does not unlearn proven support — rather than becoming `false`. It is
what the UI uses to describe the lamp: with the control, a software mute lights
it, and without it the lamp can only follow the button.
Both fields describe the lamp indication; neither reports that software engaged
the hardware privacy latch, which only the button can do.

`available_sounds` lists the installed raw sounds that can be previewed, and
`action_sounds` is the comma-separated rotation list in play order. Sound names
are lowercase letters, digits, hyphens, or underscores and are at most 48
characters each; an empty `action_sounds` disables sound playback while keeping
the action-button ring flash.

#### PUT /api/v1/buttons

Update any supported button setting. The request is persisted after every
successful update. `tones` controls the short rising/falling press cues;
`action` controls the separate action-button behavior, and `action_brightness`
and `mute_brightness` are LED-ring brightness values from 0 to 100. `action`
is one of `sound`, `listen`, `playpause`, `next`, `previous` or
`disabled`:

- `sound` plays the next sound in `action_sounds`.
- `listen` starts a voice request as if the wake word had been heard
  (push-to-talk), in whichever voice mode is active: on-device, Home Assistant
  or a live session. `libreecho-waked` publishes the same `wake_detected` event
  a detection does, with `model` set to `button` and `cutoff` 0, and lights the listening
  ring. While the microphone is muted the press is refused with a low tone and
  a ring flash, since the request could not hear anything.
- `playpause` pauses internet radio and resumes it on the next press. When
  Music Assistant is playing to this speaker over Sendspin, the press asks the
  server to pause the queue (or stop it, if it cannot pause), and the next press
  asks it to play. With nothing paused by the button, a press also starts the
  queue of a connected server. Bluetooth is controlled from the phone; with only
  that playing, or nothing at all, the press is refused with a low tone and a
  ring flash.
- `next` and `previous` skip in the Music Assistant queue through the Sendspin
  server. With no server connected, or one that does not offer the command,
  the press is refused with a low tone and a ring flash.
- `disabled` does nothing.

`action_long` is what holding the action button does: `same` (the default) or
any `action` value. With `same` there is no separate long press and the button
acts the moment it is pressed, as before. With any other value a press held
for 800 ms runs `action_long` while the button is still down, and a shorter
press runs `action` when the button is released.

Whatever the action, a press while a Home Assistant voice request is in
progress (listening, thinking or replying) cancels that request instead; a
`disabled` button stays inert. See `docs/HOME_ASSISTANT_VOICE.md`.
`action_sounds` is a comma-separated list of installed sound names in rotation
order. Each name follows the same 1–48-character lowercase-name rule as the
preview endpoint; an empty string is valid and means no sound is played.
At least one recognized button field is required. The legacy `short_press` and
`long_press` strings are limited to 31 bytes each; they are stored and returned
for compatibility, but no daemon acts on them and the web UI no longer offers
them: `action` and `action_long` are the action button's short and long press. Missing settings, malformed
fields, unsupported actions, and brightness values outside 0–100 return the
standard 400 error envelope. If persistence fails, the API returns 503 and the
previous in-memory preferences remain active.

**Request:**
```json
{
  "short_press": "Start listening",
  "long_press": "Open pairing mode",
  "tones": true,
  "knock_commands": false,
  "action": "sound",
  "action_long": "same",
  "action_sounds": "action-1,action-2,action-3",
  "action_brightness": 70,
  "mute_brightness": 60
}
```

**Response:**
```json
{
  "ok": true,
  "data": {
    "short_press": "Start listening",
    "long_press": "Open pairing mode",
    "available": false,
    "state": "stale",
    "volume_capable": false,
    "hardware_mute": false,
    "privacy_latch": null,
    "action_capable": false,
    "stale": true,
    "tones": true,
    "knock_commands": false,
    "action": "sound",
    "action_long": "same",
    "action_sounds": "action-1,action-2,action-3",
    "available_sounds": ["action-1", "action-2", "action-3"],
    "action_brightness": 70,
    "mute_brightness": 60
  },
  "error": null
}
```

`knock_commands` (off by default) turns on knock commands: buttond turns on
waked's knock detector and acts on two knocks on the table or the top of the
device. Two knocks silence a ringing timer or alarm, else end the reply that is
playing, else play/pause like the Action button; with nothing to do they are
silent. Two or three knocks are also sent to Home Assistant as the satellite's
**Knock** event entity (`double_knock`, `triple_knock`), listed only while the
setting is on. It is saved as `knock_commands` in the web configuration.

Configuration export/import includes `button_action_sounds` and
`button_action_long` alongside the other button settings. Imports from older
exports may omit them; omitted values retain the current setting, while any
present value is validated and restored.

### Bluetooth

#### GET /api/v1/bluetooth

Returns native HCI controller state, Classic/LE capability flags, active
discovery results, stored bond records, and any pending pairing request. When
the Bluetooth adapter is absent, this remains a successful `200` response with
`data.available: false` and `data.unavailable: true`.
The response also includes `profile_state`, `profile_error`, and
`profile_services`. Kernel protocol support is not reported as a userspace
profile: `profile_services` is true only when the corresponding SDP/profile
service is registered and supervised. The current production image reports
`profile_state: "pairing-only"` until an SDP/profile implementation is added.

The response also includes `last_disconnect_reason` and
`last_connect_failed_status`: the most recent MGMT device-disconnected reason
(for example `remote-terminated (0x03)`) and connect-failed status (for
example `connect-failed (0x04)`), retained for pairing/connection triage. Both
are empty strings until the first event of each kind has been observed in this
boot. Connection failures additionally populate `last_error`.

The response also includes `address`, `address_factory`, and
`address_configured` for the controller. `address` is the live HCI address,
`address_factory` is the board-recorded address when available, and
`address_configured` is the persisted override (empty means no override).

#### PUT /api/v1/bluetooth

Update one controller setting:

```json
{ "enabled": true }
```

`discoverable` and `connectable` can also be supplied as booleans. Enabling
the controller is explicit and is limited to one activation attempt per boot.
A successful `enabled` change is saved as the `bluetooth` integration (the same
setting as `PUT /api/v1/integrations/bluetooth`), so it survives a reboot; if
the save fails the response is 503 `io_error`.

#### POST /api/v1/bluetooth/pairing-mode

Enter or leave pairing mode:

```json
{ "enabled": true }
```

Entering pairing mode automatically makes the controller connectable,
discoverable, and bondable. It also starts a yellow breathing LED pattern;
leaving it restores the controller settings that were active beforehand.

#### POST /api/v1/bluetooth/scan and POST /api/v1/bluetooth/scan/stop

Start or stop a combined Classic + LE discovery scan. Results are returned by
`GET /api/v1/bluetooth`.

Starting a scan clears the previous discovery results, so `discovered` is empty
in the response to the `POST` itself. The scan then ends by itself when the
controller's inquiry period expires; there is no completion callback, so a
client polls `GET /api/v1/bluetooth` and treats `scanning` returning to `false`
as the end of the scan, with `discovered` then holding what that scan found.
Starting a second scan while one is running discards the results collected so
far. Only devices that are bonded or connected survive into the next scan.

The status snapshot travels in one bounded adapter message. When more devices
are present than fit, `known_devices` is written first and `discovered` is
clipped to what remains, and the clipping is logged; the snapshot is never
dropped. `GET /api/v1/bluetooth` therefore always reports the bonds even in a
crowded radio environment.

Each `discovered` and `known_devices` entry includes `name`, `rssi`, and
`rssi_valid`. Names are refreshed from the remote device's connected EIR data
and persisted with the bond. Connected BR/EDR devices are queried with the
controller's Read RSSI command; `rssi_valid: false` means no current or
persisted measurement is available, not that the signal is 0 dBm. A valid RSSI
is a signed dBm value and may be negative, for example:

```json
{
  "address": "AA:BB:CC:DD:EE:FF",
  "name": "iPhone",
  "type": 0,
  "rssi": -54,
  "rssi_valid": true,
  "paired": true,
  "connected": true
}
```

#### POST /api/v1/bluetooth/pair

Start pairing with a discovered or known device:

```json
{ "address": "AA:BB:CC:DD:EE:FF", "type": 0, "io_capability": 3 }
```

The UI handles pending confirmation, passkey, and PIN requests through
`POST /api/v1/bluetooth/pairing/response`. `POST /api/v1/bluetooth/unpair`
removes the bond and stored controller keys; `POST
/api/v1/bluetooth/disconnect` terminates an active connection.

The LED adapter protocol defines transient `pulse`, `flash`, and
`full_ring_flash` patterns. `half_ring`, `chase`, `dance`, and `random` are
reserved for the per-pixel LED backend; the current full-ring backend rejects
them explicitly rather than pretending to render them.

### Privacy

#### GET /api/v1/privacy

Returns the privacy settings and the effective audio-retention state. Audio
retention is explicit: `none`, `local`, or `remote`. `remote` is only a
configuration contract in this release: the destination uses an HTTPS URL and
credentials are supplied out of band, but the upload transport is not shipped
on the host-verifiable image. Therefore a configured remote target reports
`state: "unavailable"`, `available: false`, `effective_mode: "none"`, and
`fallback: "disabled"`; the device does not silently fill local storage or
pretend that audio was delivered.

The duration is bounded to `24`, `168`, or `720` hours and the size cap is
bounded to `16`, `64`, or `256` MiB. Remote URLs are limited to 255 characters,
require `https://`, and cannot contain embedded credentials, query strings, or
fragments. Configuration exports may include the destination URL, but never
contain remote credentials, API keys, or microphone audio.

**Response (remote configured but unavailable):**
```json
{
  "ok": true,
  "data": {
    "audio_retention": "remote",
    "audio_retention_mode": "remote",
    "audio_retention_hours": 24,
    "audio_retention_max_mb": 64,
    "audio_remote_destination": {
      "configured": true,
      "url": "https://nas.example/retained-audio",
      "transport": "https-post",
      "authentication": "required-out-of-band",
      "credential_state": "not-configured",
      "available": false,
      "state": "unavailable",
      "effective_mode": "none",
      "fallback": "disabled",
      "last_error": "Remote retention transport is unavailable on this release"
    }
  }
}
```

#### PUT /api/v1/privacy

Update privacy settings. The request requires `X-LibreEcho-CSRF` and the normal
same-origin/authentication checks. `audio_retention: "24h"` remains accepted as
a compatibility alias for `local`.

**Request:**
```json
{
  "local_only": true,
  "audio_retention": "remote",
  "audio_retention_hours": 168,
  "audio_retention_max_mb": 64,
  "audio_remote_url": "https://nas.example/retained-audio",
  "diagnostic_telemetry": false,
  "crash_reports": false,
  "log_retention_hours": 24
}
```

Remote mode without a valid HTTPS destination is rejected with `400`. All
mutations persist atomically using the existing `0600` configuration store.

`local_only: true` means no microphone audio leaves the device. It is accepted
only while the Home Assistant integration is off and is rejected with `409`
while it is on; turning the integration on clears it.

### Integrations

#### GET /api/v1/tuner

The threshold tuner's data. Each call renews a 30 second watch lease on the
wake word service; while the lease is live, the service writes each
detector's trace and keeps the audio of its peaks under
`/run/libreecho/tuner` (tmpfs, mode 0600, override with
`LIBREECHO_TUNER_DIR`). Audio is never written while nobody is watching, at
most 8 clips per detector are kept, and they are deleted 5 minutes after the
lease lapses, by `POST /api/v1/tuner/clear`, or on restart.

Returns `{available, watching, now_ms, watch_ms, forget_ms, detectors}`.
`available` is false when no wake word service runs. Each detector:

| Field | Meaning |
| --- | --- |
| `name` | `wake`, `wake2` (second wake word) or `stop` |
| `label` | the word's name, for example `Alexa` |
| `control` | the setting the threshold moves: `wake_sensitivity` or `stop_sensitivity` |
| `now_ms`, `bucket_ms` | when the trace was written, and the bucket width (200 ms) |
| `scores` | 600 bucket maxima in thousandths, oldest first; `-1` where the detector was not listening |
| `floor` | scores at or above this start a peak (0.3) |
| `threshold`, `default`, `min`, `max`, `step` | the live threshold, the model's own cutoff, the reachable range and the step |
| `peaks` | up to 8 `{t_ms, score, threshold, fired, clip}`; `clip` is a clip id or `null` |

Times are the device's monotonic milliseconds; the top-level `now_ms` is the
time of the response, so a peak is `now_ms - t_ms` old.

#### PUT /api/v1/tuner/{name}

Sets a detector's threshold, live, and saves it. Requires `X-LibreEcho-CSRF`.
Body: `{"threshold": 0.85}` (0 to 1). The value is clamped to `min..max` and
stepped: sensitivity 50 is the default threshold and each point lowers it by
`step`, so the wake word's sensitivity (the same one `PUT /api/v1/wake-word`
sets) and the stop word's own `stop_sensitivity` (saved in the configuration)
follow. Returns `{name, control, sensitivity, threshold}` with the threshold
actually applied. A malformed body returns 400, a detector with no current
trace 404, and a detector whose threshold cannot be set 409.

#### GET /api/v1/tuner/clips/{id}

Downloads the audio of one peak as `audio/wav`: about 1.3 s of 16 kHz mono
audio ending at the peak's highest score. An unknown or malformed id returns
404 with the JSON error envelope.

#### POST /api/v1/tuner/clear

Deletes every tuner clip and forgets the peaks; the scores stay. Requires
`X-LibreEcho-CSRF`. Returns `{"cleared": true}`.

#### GET /api/v1/voice/clips

Lists saved wake training clips. Two kinds are captured, each behind its own
switch, and both are off by default:

- `near`: a near miss, a wake score that reaches the near-miss floor (0.35)
  with speech present but stays under the detection threshold.
- `wake`: an accepted wake, including false wakes, kept so it can be labelled.

Labelled clips have kind `pos` (it was the wake word) or `neg` (it was not).
The response reports `near_miss_enabled`, `wake_enabled`, `count`, `bytes`,
`labelled` (`{"positive": N, "negative": N}`), the store `limits`
(`max_count` 256, `max_bytes` 16 MiB, `max_samples` 32768, `sample_rate`
16000), the clips newest first as `{id, kind, created, bytes}`, and `upload`
(the same object as `GET /api/v1/voice/clips/upload`). Clips are
kept under `/data/libreecho/voice-clips` as 16 kHz mono WAV files at mode
0600. When a bound is reached the oldest unlabelled clips are removed first,
then the oldest labelled ones.

#### PUT /api/v1/voice/clips

Enables or disables clip capture. Requires `X-LibreEcho-CSRF`. Body:
`{"near_miss_enabled": true, "wake_enabled": false}`; either field may be
omitted to keep its saved value, but at least one is required. Disabling stops
new clips; saved clips stay until deleted. A non-boolean value returns 400.
The response reports both settings.

#### POST /api/v1/voice/clips/{id}/label

Labels one clip for training. Requires `X-LibreEcho-CSRF`. Body:
`{"label": "positive"}` or `{"label": "negative"}`. The clip is renamed to
kind `pos` or `neg` and the response is `{"id": "<new id>", "label": ...}`.
An unknown clip returns 404 and any other label returns 400. A labelled clip
can be labelled again to change its label.

#### GET /api/v1/voice/clips/upload

Reports the upload server settings and the last result:
`{enabled, url, device, delete_after, token_set, last_success, last_attempt,
last_error, sent, failed, pending}`. Uploads are off until a `url` is saved. The token
is never returned, only `token_set`. `last_success` and `last_attempt` are
unix seconds (0 = never); `sent` and `failed` count the last batch, and
`last_error` is the curl exit code of its last failure (0 = none; 7 = could not
connect, 22 = the server refused the clip, 28 = timed out, 60 = untrusted
certificate).

When uploads are on, every new clip and every relabelled clip is sent in the
background by the device's curl as a raw `audio/wav` body (the device's curl
has no multipart support), with these headers:

| Header | Value |
| --- | --- |
| `X-LibreEcho-Clip` | the clip id, such as `near-1796355295-0001` |
| `X-LibreEcho-Kind` | `near`, `wake`, `pos` or `neg` |
| `X-LibreEcho-Device`, `X-Source-Device` | the device name |
| `X-Original-Name` | `<id>.wav` |
| `X-Event-Type` | `close_miss` (near), `false_trigger` (neg) or `wake` (wake, pos) |
| `X-Audio-Format` | `wav` |
| `Authorization` | `Bearer <token>`, when a token is set |

The `X-Original-Name`, `X-Source-Device`, `X-Event-Type` and `X-Audio-Format`
headers are the ones a microWakeWord trainer such as Tater's reads. A `url`
with no path (`http://192.168.1.20:8789`) is taken to be such a trainer, and
clips go to `/api/upload_captured_audio_raw` on it. Any other `url` is used as
given; `tools/wake_clips_receiver.py` is a matching receiver. Any 2xx response
counts as delivered.

A clip the server does not take stays queued on the device, and `pending`
counts the queue. The queue is sent with the next clip, by "send all", and by
the wake daemon every 5 minutes, so a trainer on a laptop that leaves the house
gets the clips when it is back. Once the server is unreachable (curl exit 6, 7
or 28) the rest of a batch waits instead of timing out clip by clip. A queued
clip that is deleted, relabelled or evicted is dropped from the queue, and
setting `url` to `""` forgets the queue.

#### PUT /api/v1/voice/clips/upload

Changes the upload settings. Requires `X-LibreEcho-CSRF`. Body: any of `url`
(`http://` or `https://`, or `""` to turn uploads off), `token` (1 to 127 of
`A-Za-z0-9._~+/=-`, or `""` to forget it; omit it to keep the saved one),
`device` (1 to 32 of `A-Za-z0-9._-`, or `""` for the hostname) and
`delete_after` (delete each clip from the device once the server accepts it).
Returns the `GET` object. Invalid values return 400. The token is stored at
mode 0600 apart from the other settings.

#### POST /api/v1/voice/clips/upload/send

Queues every clip on the device for upload and returns `{"queued": N}`.
Requires `X-LibreEcho-CSRF`. Returns 409 when no upload server is set.

#### GET /api/v1/voice/clips/{id}

Downloads one clip as `audio/wav`. This is the only response that is not a JSON
envelope. An unknown or malformed id returns 404 with the JSON error envelope.

#### DELETE /api/v1/voice/clips/{id}

Deletes one clip. Requires `X-LibreEcho-CSRF`. Returns 404 when the clip does
not exist.

#### POST /api/v1/voice/clips/clear

Deletes every saved clip. Requires `X-LibreEcho-CSRF`. Returns
`{"removed": N}`.

#### GET /api/v1/sendspin

Returns the Sendspin player status (Music Assistant multiroom). Read-only;
other methods return `405`.

**Response:**
```json
{
  "ok": true,
  "data": {
    "installed": true,
    "enabled": true,
    "running": true,
    "state": "connected",
    "listening": true,
    "discoverable": true,
    "connected": true,
    "paired": true,
    "streaming": false,
    "time_synced": true,
    "volume": 64,
    "muted": false,
    "server": "Music Assistant"
  },
  "error": null
}
```

`installed` reports whether the audio feature carries the player; `enabled` is
the `sendspin` integration (bit 64 of `integrations`, off by default). `state`
is `unavailable` (not installed), `disabled`, `starting` (enabled but the player
is not yet listening), `waiting` (listening and advertised over mDNS, no server
connected), `connected` or `playing`. The other fields come from the running
player: `volume` is `null` while it is not running, `server` is the connected
server's JSON-escaped name or `null`, and `paired` is true when that server
connected with a stored pairing. `unpaired_access` is the play-without-pairing
choice (see `PUT /api/v1/sendspin/unpaired-access`); it is kept while the player
is stopped. Status never contains pairing material.

Sendspin volume is the device volume: a server volume change is applied like
the volume buttons, and local changes are reported back to the server. A
server mute silences Sendspin audio only; alarms, timers and voice still play.

#### POST /api/v1/sendspin/pairing

Returns the player's pairing token, to paste into Music Assistant (or show as
a QR code) to pair this player. Requires authentication and the CSRF header
like every changing request.

**Response:**
```json
{ "ok": true, "data": { "pairing_token": "SP:..." }, "error": null }
```

- **409** — Sendspin is disabled.
- **503** — the player is not running yet.

The token is never part of status, logs or configuration export, and clients
must not store it.

#### PUT /api/v1/sendspin/unpaired-access

Sets whether Music Assistant servers that have not paired with this player may
play to it. Off by default on every install, and paired servers are never
affected. Body: `{ "enabled": true }` or `{ "enabled": false }`. The choice is
stored by the supervisor and applied by restarting the player when it is
running. Requires authentication and the CSRF header.

**Response:**
```json
{ "ok": true, "data": { "unpaired_access": true }, "error": null }
```

- **400** — the body has no boolean `enabled`.
- **503** — the choice could not be stored.

The pending-approval queue (holding a first connection from a new server until
the owner approves it) is not part of this setting and is not implemented yet.

#### POST /api/v1/sendspin/unpair

Forgets every server paired with the player. The player is stopped, its
pairing state is removed and, when Sendspin is enabled, it restarts with a new
identity and a new pairing token, so each server has to pair again. Allowed
while Sendspin is disabled (it only clears state). Requires authentication
and the CSRF header.

**Response:**
```json
{ "ok": true, "data": { "reset": true }, "error": null }
```

- **501** — this image has no Sendspin player.
- **503** — the reset could not be applied.

#### PUT /api/v1/integrations

Update integration toggles. The `rest` integration is the canonical LAN REST API access control: its `enabled` value mirrors the effective LAN API state, and its `forced` value is true when development binding keeps access enabled regardless of persisted `api_lan`.

The `home-assistant` toggle also selects the active voice pipeline. Enabling it
persists `home-assistant` mode and clears local-only processing in the same
transition (microphone audio leaves the device). Disabling it persists the
`off` mode, which stops the ESPHome satellite. The text-to-speech daemon keeps
running in both modes, because timers, alarms and the `announce` device action
speak through it.

Because the pipeline transition restarts daemons, the response is asynchronous
on the Linux backend:

- **200** — the toggle and any pipeline change were applied; the body is the
  integration list.
- **202** — the Home Assistant pipeline transition was accepted and is still
  running. The body is the voice-pipeline document (`/api/v1/voice-pipeline`
  shape) whose `restart.state` is `pending`.
- **409** — a voice pipeline restart is already in progress.
- **501** — the Home Assistant voice pipeline is not installed on this image.
- **503** — the integration change could not be saved or applied.

**Request:**
```json
{
  "enabled": true
}
```

(Use query parameter or path to specify integration: `?integration=home-assistant`)

The `mqtt` entry stores a setting only: the image has no MQTT client yet, so the web UI does not show it.

**Response (200):**
```json
{
  "ok": true,
  "data": {
    "items": [
      { "id": "home-assistant", "name": "Home Assistant", "enabled": true },
      { "id": "mqtt", "name": "MQTT", "enabled": false },
      { "id": "rest", "name": "Local REST API", "enabled": true, "forced": false },
      { "id": "bluetooth", "name": "Bluetooth audio", "enabled": false },
      { "id": "sendspin", "name": "Sendspin (Music Assistant)", "enabled": false, "installed": true }
    ]
  },
  "error": null
}
```

**Response (202, pending pipeline transition):**
```json
{
  "ok": true,
  "data": {
    "mode": "home-assistant",
    "home_assistant": { "ready": true },
    "stt": { "engine": "sherpa", "reachable": false },
    "tts": { "engine": "sherpa", "reachable": false },
    "restart": { "state": "pending", "phase": "starting", "error": "" }
  },
  "error": null
}
```

#### GET /api/v1/integrations/radio

Returns the stored internet radio stations. A station is asked for by its
`word`; `name` is what is displayed and `url` is the stream.

**Response:**
```json
{
  "ok": true,
  "data": {
    "max_stations": 32,
    "playback_supported": true,
    "playing": true,
    "playing_url": "https://ice1.somafm.com/groovesalad-128-mp3",
    "stations": [
      {
        "word": "groove",
        "name": "Groove Salad",
        "url": "https://ice1.somafm.com/groovesalad-128-mp3",
        "enabled": true
      }
    ]
  },
  "error": null
}
```

`playback_supported` is answered by asking radiod rather than by a constant, so
an image without a stream player reports `false` and a client can say so rather
than implying playback works.

`playing` is radiod's own state and is the authoritative answer to whether a
stream is running; `playing_url` is empty when it is not. The track title and
station name radiod read off the stream are reported by
`GET /api/v1/playback` rather than here, so a client shows now-playing from one
document. A client verifying
that playback stopped should read `playing` rather than a log line. The
amplifier reported by `GET /api/v1/audio` as `amplifier_on` is a useful second
witness — it powers up only when PCM is actually flowing — but it is not a
substitute: it also stays up while the device speaks, so it lags the stream.

#### POST /api/v1/integrations/radio/play

Starts the station whose `word` matches, by its stored URL.

**Request:**
```json
{ "word": "groove" }
```

| Status | Meaning |
| --- | --- |
| `400` | `word` was missing or empty |
| `404` | no station has that word |
| `409` | the station exists but is switched off |
| `501` | this image has no stream player |
| `503` | the station could not be played |

The successful response has the same shape as `GET`, so `playing` and
`playing_url` come back with it.

Supported stream formats: MP3 and AAC (ADTS) over HTTP(S) in Icecast/Shoutcast
style, and HLS playlists (`.m3u8`, or a playlist content type) whose segments
are MPEG-TS carrying AAC-LC or HE-AAC v1 — this covers BBC radio. Not
supported: fragmented-MP4 HLS, encrypted (AES-128) HLS and HE-AAC v2. HLS
playlists may redirect up to three times and are restarted as a whole when the
stream drops. No station name or now-playing title is invented for HLS: the
fields stay empty unless the stream provides them.

The assistant does not reach this endpoint. `agentd` has no radio path at all,
so a spoken request for a station cannot start one; playback is started over the
API today.

#### POST /api/v1/integrations/radio/stop

Stops whatever radiod is playing. Stopping a stream that is already stopped is
not an error, so this is safe to send unconditionally as cleanup. Answers `501`
when the image has no stream player and `503` when the stop failed. The
successful response has the same shape as `GET`.

This is the only way to stop the radio today, for the same reason: `agentd` has
no radio path, so "stop" spoken over the music does not reach radiod.

#### PUT /api/v1/integrations/radio

Replaces the whole list. The body is **flat and numbered** rather than an array:
the daemon reads JSON scalars by key and has no array parser, and hand-rolling
one for client-supplied nested data is the sort of code that turns into a buffer
bug. Reads still return a proper array, which is what clients want.

**Request:**
```json
{
  "station_count": 2,
  "station_0_word": "groove",
  "station_0_name": "Groove Salad",
  "station_0_url": "https://ice1.somafm.com/groovesalad-128-mp3",
  "station_0_enabled": true,
  "station_1_word": "drone zone",
  "station_1_name": "Drone Zone",
  "station_1_url": "https://ice1.somafm.com/dronezone-128-mp3",
  "station_1_enabled": false
}
```

For every index `i` below `station_count`, `station_i_word` and `station_i_url`
are required; `station_i_name` and `station_i_enabled` are optional.

| Field | Rule |
| --- | --- |
| `station_count` | 0 to 32 |
| `station_i_word` | 1-31 characters of lowercase letters, digits, spaces or hyphens; no leading or trailing space; unique across the list |
| `station_i_name` | under 64 characters; defaults to the word when blank or absent |
| `station_i_url` | starts `http://` or `https://`, printable ASCII with no spaces, under 512 characters |
| `station_i_enabled` | boolean; defaults to `true` |

Nothing is written unless every station validates, so a rejected request leaves
the stored list untouched. A failure answers `400` with a message describing the
rule that was broken; surface that message rather than a generic error. The
successful response has the same shape as `GET`.

The list is stored beside the other configuration as `radio-stations.json`.

### Events

#### GET /api/v1/events

Returns SSE-formatted event stream (one-shot snapshot).

**Response:** `text/event-stream`
```
id: 1
event: log
data: {"timestamp":1721476800,"boot_seconds":42,"level":"info","message":"started"}

id: 2
event: audio
data: {"changed":true}

event: status
data: {"refresh":true}
```

## Feature-batch additions (0.14)

Endpoints added or extended for the 0.14 feature batch. All responses keep the
`{ok,data,error}` envelope; auth and CSRF are unchanged, and no route here (the
recovery routes included) bypasses the management auth/CSRF gate.

### LED
- `GET /api/v1/led` — `data` now also carries `idle_mode`,
  `idle_auto_off_minutes`, `idle_asleep` and the
  `output` and `music` objects matching `ledd` status. Existing controls
  (`colour`/`brightness`/`visualizer_enabled`/`night`/`profiles`) are preserved.
- `PUT /api/v1/led/idle` — `{"mode":"off"|"indicator"|"always"}` (required) ->
  `set_idle_mode`; a missing or unknown mode is `400`. The default is
  `indicator`: the two front-centre pixels lit green at 20% brightness while the
  device is idle and listening for the wake word. `off` is fully dark; `always` lights
  the whole ring in the saved colour. On the first boot of 0.14, `ledd` resets
  the idle mode of every existing device to `indicator` once (the persisted
  `idle.policy` marker records that this happened); a mode the owner chooses
  afterwards is kept across reboots and updates.
  Optional `auto_off_minutes` (`0`, `5`, `10`, `30` or `60`; anything else,
  including a fraction or a string, is `400`) turns the idle light off after that
  long with no activity; `0` (the default) keeps it on, and omitting the field
  keeps the stored value. Only the resting base goes dark: mute, setup/recovery,
  errors, voice, Bluetooth pairing, announcements and playback are never
  suppressed. Any LED
  request other than a status read is activity (a pattern or meter stop only
  when one was showing), and a web volume change sends `ledd` an `activity`
  request. `idle_asleep` reports whether the idle light is off right now.


### USB storage / playback
- `GET /api/v1/storage/usb` — adds `playable_formats`: `["mp3"]`, or
  `["mp3","opus","ogg"]` only when `radiod` reports a working Opus decoder. A missing or
  unknown capability reads as `["mp3"]`.
- `POST /api/v1/storage/usb/play` — independently capability-gates `.opus` and
  `.ogg` (radiod sniffs the Ogg container, so either extension can carry Ogg
  Opus): refused with `415` unless `radiod` reports the decoder, checked before
  the file is opened so an unknown capability fails closed; the
  `playable_formats` hint is not the enforcement. Path confinement unchanged.

### Network / recovery
- `GET /api/v1/network` — adds `mode` and a `recovery` object matching `networkd`
  (`mode`, `trigger`, `available`, `ssid`, `address`, `reason`, `error`,
  `secret_available`, `led_owner`, `enabled`, `net_configured`, `auto_enabled`,
  `auto_timeout_ms`, `auto_pending`, `auto_countdown_ms`, `rate_count`,
  `children`). `address` is the recovery AP's portal IPv4 (not a secret). No
  Wi-Fi PSK or internal `psk_path` is exposed in this status.
- `PUT /api/v1/network/recovery` — `{"enabled":bool,"auto_enabled":bool,
  "timeout_seconds":30..600}` (all required). The API maps `timeout_seconds` to the
  daemon `auto_timeout_ms`. The getter is `GET /api/v1/network`.
- `POST /api/v1/network/recovery/prepare` — authenticated owner plus CSRF,
  client-connected only; returns `{ssid,psk}` with `Cache-Control: no-store`. The
  secret is rendered only on an explicit user action and never stored in
  `localStorage` or logs; the persistent PSK lives in
  `/data/libreecho/config/recovery-psk`, not tmpfs. Refused (`409`/`501`) rather
  than returning a fake secret.
- `POST /api/v1/network/recovery/stop` — auth/CSRF; stops recovery mode.

#### Captive portal (recovery AP only)
While `networkd` reports the recovery AP actively serving (`recovery.mode ==
"recovery-ap"`), the web layer makes joining the AP land on the recovery
sign-in page, and only then:
- a captive-probe path (`/generate_204`, `/gen_204`, `/hotspot-detect.html`,
  `/library/test/success.html`, `/connecttest.txt`, `/ncsi.txt`,
  `/canonical.html`, `/success.txt`), a request whose `Host` is not the portal
  address, or a bare `GET /` all answer `302` with
  `Location: http://<portal-address>/?recovery=1`;
- `GET /?recovery=1` (and any hinted root) is served as `setup.html`, the
  recovery sign-in landing.

The redirect target is the unauthenticated login landing, so no authenticated
surface or secret is exposed by it. Outside recovery mode every request is
served exactly as before (no redirect). The generated dnsmasq config also
advertises RFC 8910 DHCP option `114` pointing at the same recovery page so a
joining client is directed there without a probe round-trip.

Contract tests: `tests/test_feature_batch_api.sh` drives every route above over a
real mock-backend server, with `tests/test_feature_batch_api_agent.py` standing
in for `agentd` (validation, auth/CSRF denial, capability gating, recovery secret
handling and the voice-history routes). `tests/run_recovery_backend_integration.sh`
drives the same routes through a real `networkd` and additionally proves the
captive redirect fires only while the recovery AP is active.

## Error Codes

| Code | HTTP | Description |
|------|------|-------------|
| `not_supported` | 501 | Hardware daemon not running |
| `invalid` | 400 | Invalid request (bad JSON, missing field) |
| `io` | 503 | I/O error (hardware unavailable) |
| `busy` | 409 | Resource busy (e.g., scan in progress) |
| `auth` | 401/403 | Authentication/authorization failed |

## Rate Limits

- Max 16 concurrent HTTP clients
- Max 16KB request body
- Max 12 WiFi scan results
- Max 128 log entries in memory
- Max 4 adapter clients per daemon

#### GET /api/v1/provenance

Returns additive build provenance and the bounded, read-only feature component
observations used by About, System, OTA status, and diagnostic export. The
`components` array follows the Platform feature manifest and
transaction journal contract; the UI does not derive a release from the OS
version, filenames, mutable installed manifests, or a legacy manifest that lacks
release identity. Missing or malformed values are reported as `"unavailable"`;
`effective` is `present` only when the bounded hash of the canonical
`payload.squashfs` (and, for a runtime manifest, `runtime.squashfs`) matches its
expected metadata. Hashing is performed incrementally by the daemon's existing
event loop, in bounded chunks under a per-tick time budget so requests are still
served; while an actual artifact is being verified, its observation is
`pending`, and no manifest hash is reported as verified. `present` is emitted
only after the actual bytes match metadata. Digests of payloads inside an
immutable OTA v3 generation are recorded in `update/feature-hash-cache` (mode
0600, atomic replace) keyed by the file's device, inode, size, mtime and ctime,
so each generation is hashed once rather than on every boot; any identity change
forces a re-hash, and an unreadable, linked or group/world-writable cache is
ignored. Reuse after deletion would need a recreated file with the same inode,
size and nanosecond mtime and ctime at the same generation path; generations are
never rewritten in place, so this is accepted. Each artifact is limited to 512 MiB
(536870912 bytes): an oversized artifact, read error, growth or other
identity/stat instability is `unavailable`. Feature metadata is bounded to 256
KiB (262144 bytes) inclusive; signed OTA control input is bounded to 64 KiB
(65536 bytes) inclusive, and transaction records to 8192 bytes inclusive. A
missing artifact remains `missing`, while a readable same-identity artifact
whose bytes do not match remains `mismatch`.
The settled `effective` value is `missing`, `mismatch`, or `unavailable` for
the distinct observations above. The
`candidate_kind`, `candidate_payload_sha256`, and `candidate_status` fields are
independent staged-asset observations: candidate kind is `runtime` only for a
`.runtime.squashfs` asset and `replacement` only for a `.payload.squashfs`
asset, so a full replacement cannot be presented as a runtime capsule. `candidate_status` is `missing` only when no feature candidate is declared; an unreadable or malformed declaration remains `unavailable`.
`runtime_capsule_sha256` is `null` when no matching runtime capsule hash was
observed. The array is limited to the five allow-listed feature IDs and the
encoded component data is bounded to 8192 bytes.

`authority_provenance` is a separate read-only signed-authority observation, also
included in diagnostic export. The UI asynchronously runs Platform's existing
`libreecho-feature-transaction provenance` command; it does not introduce a second
signature verifier or verify signatures in the HTTP request handler. The helper
verifies committed system authority, retained runtime authority, the installed
transaction identity, and current canonical bytes before emitting identity.

On success it has `available: true`, schema `libreecho-feature-provenance-v1`,
`transaction_id`, `installed_sha256`, `manifest_sha256`, `manifest_sig_sha256`, and
five `features`. Each feature has `feature_id`, `action` (`preserve`, `runtime`, or
`replace`), `kind` (`base` or `runtime`), signed authorizing `release` and
`source_commit`, `payload_sha256`, `manifest_sha256`, nullable `runtime_sha256` and
`runtime_manifest_sha256`, and `daemon_sha256`. The latter measures the mounted
executable, **not a running process**. A preserved runtime capsule retains its own
older signed authority. These are authorizing identities, not a claim of the
original feature build's source; they do not replace the legacy `components`
identity fields.

On OTA v3 devices the helper hands off to Platform's generation engine, which
verifies the signed `target.manifest`, the active immutable generation named by
`/data/libreecho/update/current`, and every feature payload and manifest hash
before printing schema `libreecho-feature-provenance-v3`. The UI accepts that
output only when every observed hash equals its signed target hash and the
generation equals `update/current`, then reports `available: true`, schema
`libreecho-feature-provenance-v3`, `generation`, `release` and `version` (read
from the verified signed target manifest), `target_manifest_sha256`, and five
`features` with `feature_id`, `payload_sha256` and `manifest_sha256`.

Because the helper re-hashes every payload, a verified v3 observation is stored
in `/data/libreecho/update/authority-provenance-cache` (owner-only `0600`,
atomic temp + `fsync` + rename) together with the device/inode/mode/size/mtime/
ctime identity of `update/current`, `update/pending` and every generation file.
The helper, verifier, generation tools, target-manifest checker, target file and
public key live on the boot-time ramfs rootfs, which is recreated (new inodes
and times) on every boot, so they are recorded by file type/permissions, size
and SHA-256 of their bytes instead. Later boots reuse the observation without
running the helper only while every one of those identities is unchanged; a
symlinked, group/world-accessible, malformed, or other-generation cache is
ignored and the helper runs again. Each OTA creates a new generation, so it is
verified once after the update. Once loaded, an unchanged rootfs file keeps its
recorded hash while its full stat identity is unchanged; any stat change causes
the bytes to be re-hashed (at most a few hundred KiB in total).

Missing, stale, partial, tampered, timed-out, or otherwise unverifiable evidence
produces `available: false`, the same schema, `reason: "unavailable"`,
`transaction_id: null`, and `features: []`, with no release/source claims. Relevant
canonical payload, manifest, mounted daemon, authority/signature, transaction,
public-key and verifier changes invalidate the observation. Failed verification
is retried up to three times at 5-second intervals and then every 5 minutes, so a
persistently unverifiable state cannot keep re-hashing payloads; the helper is
given up to 120 seconds; the HTTP loop remains serviceable. No OTA state,
confirmation, settings, or feature data is changed by this read-only path. About
and System display signed authorizing identity in native expandable details,
separate from measured component status and running-process hashes.

Host verification after `make`:

```sh
LIBREECHO_PLATFORM_SRC=/path/to/companion-platform python3 tests/test_authority_provenance_integration.py
```

The dedicated `Signed provenance integration` workflow pins the companion
Platform commit and uses fresh ephemeral test keys, not release signing keys.
Host passes do not claim hardware acceptance or establish target verifier timing.

```json
{
  "ok": true,
  "data": {
    "os_version": "LibreEcho OS 0.13.11",
    "source_commit": "public-build-identity",
    "source_dirty": false,
    "source_digest": "public-build-digest",
    "transaction_state": "none",
    "last_transaction_result": "idle",
    "authority_provenance": {"available": false, "schema": "libreecho-feature-provenance-v1", "reason": "unavailable", "transaction_id": null, "features": []},
    "components": [
      {
        "feature_id": "tts",
        "release": "unavailable",
        "source_commit": "unavailable",
        "effective_payload_sha256": "unavailable",
        "runtime_capsule_sha256": null,
        "candidate_kind": "unavailable",
        "candidate_payload_sha256": "unavailable",
        "candidate_status": "unavailable",
        "running_daemon_sha256": "unavailable",
        "running_daemon_status": "unavailable",
        "effective": "missing",
        "activation": "unavailable",
        "last_transaction_result": "idle"
      }
    ]
  },
  "error": null
}
```

The same `components`, `transaction_state`, and `last_transaction_result` fields are additive in
`GET /api/v1/system/update` and in `POST /api/v1/diagnostics/export`. The
Platform-side mapping is read-only: mutable feature manifests supply only the
expected artifact hashes and canonical filenames for byte observations. Release
and source identity are emitted only when a verified committed authority is
available (`committed-manifest`/`.sig` or the corresponding committed runtime
authority); this UI does not verify signatures and therefore reports those
identity fields as `"unavailable"` rather than treating mutable installed
records as provenance. The UI hashes the canonical filenames `payload.squashfs`
and (for runtime actions) `runtime.squashfs` directly with bounded reads and a
keyed stat cache. Candidate metadata comes from `/data/libreecho/update/staging/manifest`;
its actual bytes are read only from the corresponding safe staged feature path
and are reported separately as runtime or replacement. The staging manifest also
supplies reboot activation and signed transaction identity; the feature
transaction journal supplies the observed result. No Platform fields are
invented by the UI.

### Wake Word

### Deterministic local voice stop (0.14 candidate)

Imperative stop/quiet commands bypass model access and sign-in. A ringing timer
has priority; otherwise device-owned radio and queued speech stop together. Idle/repeated stop is silent and never opens a follow-up turn.
Negations and unrelated text are not treated as stop commands. Adapter failure
is reported rather than claiming success. Phone-owned AirPlay/Bluetooth transport
is not stopped remotely: a deterministic response explains that the sender owns
it. The assistant feature payload must be rebuilt to deploy this change.

Wake interruption during active playback permits one above-threshold supporting
frame only when the peak itself has playback activity and VAD. Quiet-room
corroboration, acceptance threshold, sample attribution and lockout remain in
force. This policy needs final-image false-activation and interruption acceptance
on hardware; host decoding tests do not establish acoustic performance.
