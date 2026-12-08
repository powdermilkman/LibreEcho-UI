# Home Assistant ESPHome voice mode (0.14)

Home Assistant mode keeps LibreEcho's local audio front end and wake detector.
Home Assistant owns the STT, conversation/intent and TTS pipeline after wake:

```text
Echo microphones -> calibration / AEC / beam selection
                 -> local microWakeWord
                 -> ESPHome native API (Noise, TCP 6053)
                 -> Home Assistant Assist
                    -> selected STT / conversation agent / TTS
                 -> local audiod speaker bus
```

The satellite is `libreecho-esphomed`, implemented in C99 for ARM32; it does not
require the Python Linux Voice Assistant runtime. The Wyoming satellite daemon
is removed for 0.14, and the on-device Local and Custom pipelines (speech
recognition, the assistant, and the Wyoming Whisper and Piper clients) are
removed too: Home Assistant is the only voice pipeline.

## Home Assistant setup

Voice with Home Assistant is on from first setup (the setup wizard's **Use
voice with Home Assistant** switch, on by default; it can be changed later on
the Integrations page). Add the device through Home Assistant's **ESPHome**
integration: it is normally discovered, otherwise use the device's hostname or
LAN address and TCP port `6053`. Until Home Assistant connects, the control
centre's overview shows these steps, and its status panel shows whether Home
Assistant is connected. Select an Assist pipeline in Home Assistant.
Local STT, local assistant dispatch and local TTS stay stopped while HA owns
voice. `waked`, `micd`, `audiod`, calibration and AEC remain device-side owners.
Only final post-AEC mono 16-bit PCM at 16 kHz is sent upstream; raw microphone
lanes are not exposed.

If a room is set on the Device page, it is sent as the ESPHome
`suggested_area`, so Home Assistant places the device in that area when it is
first added, and Assist can then target "the lights" in that area. Home
Assistant only applies a suggested area when the device is added; for a device
that is already set up, change its area in Home Assistant.

Besides the Assist satellite, the device offers Home Assistant a media player,
a **Microphone mute** switch and, on boards with the TSL2540 ambient light
sensor, an **Illuminance** sensor (unit `lx`, device class `illuminance`, state
class `measurement`). `libreecho-esphomed` reads the sensor's `als_lux` node at
most once a second and publishes a new value only when it changes by 5% (or
1 lx in the dark), or after a minute for smaller drift, so HA sees no more than
one update a second. A board without the sensor lists no illuminance entity;
if the sensor stops reading, HA shows the entity as unknown. Tests and other
boards can point the daemon at a different file with `--light-sensor PATH`.
The sensor is found when HA lists entities, so a sensor that appears late in
boot shows up at HA's next reconnect.

The media player shows **playing** whenever the device is playing music, whatever
started it: the radio, Sendspin (Music Assistant), AirPlay, Bluetooth or a sleep
sound. `libreecho-esphomed` reads the audio engine's media bus flag (`media` in
`/run/libreecho-audio/status.json`, at most four times a second; `--media-status
PATH` points it elsewhere for tests). Alarms, timers, system sounds and
announcements other than the satellite's own do not count. A paused radio stays
**paused**. Pause, play and stop from Home Assistant still act only on the radio:
music from another sender is controlled from where it was started (for Sendspin,
Music Assistant's own player entity).
A **Stop alarms and timers** button (`stop_ringing`) dismisses every alarm and
timer that is ringing on the device, for dashboards and automations (it sends
timerd the same `dismiss_all` as the on-device stop word). A **Wi-Fi signal**
diagnostic sensor (dBm, device class `signal_strength`) reports the level of
the first interface in `/proc/net/wireless`; it is read every 10 s and sent on
a change of 2 dB or more, or after a minute for smaller drift. It is listed
only while a wireless interface is up when Home Assistant lists entities.

A **Firmware** update entity shows the installed LibreEcho version and, once a
check has found one, the newer signed release on
[powdermilkman/LibreEcho releases](https://github.com/powdermilkman/LibreEcho/releases).
Home Assistant's check button runs `libreecho-update-fetch check` and Install
runs `libreecho-update-fetch install`, the same signed A/B updater the control
centre's System page uses, so the signature, checksum and rollback rules are
unchanged. Install does nothing unless the last check reported an update. While
it installs, the entity shows progress; when it finishes it reads "Restart the
device to finish the update" (it does not restart on its own). The entity is
listed only on builds that ship the updater, and the records are read every 2 s.

The last turn is offered as text sensors. **Last wake word** (the wake model
waked reports, on by default) updates when a wake word is heard. **Last
transcript** and **Last reply** carry speech text, so they are listed only when
the owner turns on **Transcript sensors** in the control centre's Home Assistant
panel (`"esphome_speech_text_sensors": true` in the web configuration); they are
off by default and nothing else is published about speech. The
sensors clear to empty when the voice history is cleared. Values are kept in
memory only, and a change reaches HA only while HA is subscribed.

The media player's **play**, **pause**, **stop** and play/pause toggle go to the
radio the device plays itself while that is playing (or, for play and stop,
paused). Otherwise, when a Music Assistant server is connected over Sendspin,
they are sent to that server through the Sendspin companion
(`/run/libreecho/sendspin.sock`, `--sendspin-socket PATH` for tests), which
pauses, stops or starts the whole queue; pause and stop are only sent while
the queue is playing. `libreecho-esphomed` asks the companion once a second
whether a server is connected and playing. **Volume up** and **volume down**
step by 5, like the volume buttons. A burst of volume changes (a slider drag)
is coalesced: the newest value waits for a free slot instead of failing.
Commands with no meaning on this speaker (enqueue, repeat, clear playlist,
turn on/off) are ignored and keep the connection. The ESPHome media player has
no next or previous command, so skipping tracks from Home Assistant uses Music
Assistant's own player entity. Mute is volume 0: when the volume is raised
again from the buttons, the control centre or Music Assistant, the player
stops showing as muted.
**Room** is a text entity (configuration category, up to 48 bytes) holding the
room set in the web UI's Device settings. Home Assistant can change it too: a
value the web API would refuse (quotes, backslashes, control characters or more
than 48 bytes) is not saved and the current room is sent back. A room set in the
web UI reaches HA within about two seconds. The
[ha-libreecho](https://github.com/powdermilkman/ha-libreecho) companion
integration keeps this entity and the device's HA area in step.

**Room level** is a dBFS sensor (one decimal, not calibrated to dB SPL) of the
room's sound level, averaged over one-second windows. It is off by default and
listed only when the owner turns on **Room level sensor** in the control
centre's Home Assistant panel (`"esphome_room_level_sensor": true` in the web
configuration). It reuses the audio stream the satellite already reads for its
ring, so it opens no second capture. No audio leaves the device for it. It is
published at most every 5 s, and only when the level moves by 2 dB or more, or
once a minute. It reads missing while the microphone is muted or the stream is
stale. It also reads missing while the device itself is playing sound (a
reply, an announcement, music or a sleep sound): the echo canceller does not
remove enough of the device's own output (on bench tests a 2 s test tone at
volume 30 raised the reading by about 25 dB), so only audio captured while the
device was quiet counts. waked marks those frames with the stream's `PLAYBACK`
flag (bit 0), and a level window is one second of unmarked audio.

**Sound activity** is a binary sensor (device class `sound`) that turns on when
someone nearby moves or makes noise: footsteps, rustling, a door, voices. It is
built for presence and sleep automations. **Restlessness** is a companion
sensor: the share of each minute, in percent, that had such sound, published
once a minute. Watched over a night it shows restless and settled stretches,
much like the microphone mode of phone sleep trackers. Both are off by default
and listed only when the owner turns on **Sound activity** under Sensors for
Home Assistant in the control centre's Home Assistant panel
(`"esphome_sound_activity_sensor": true` in
the web configuration. They read the same stream as Room level, so they open no
second capture, and no audio leaves the device.

The audio is cut into 100 ms blocks. A block counts as activity when it is at
least 8 dB above the room's tracked noise floor (and above -80 dBFS, so a
silent room's self-noise does not trigger). The floor drops at once to a
quieter block and rises by 0.5 dB a second, so a fan or fridge that starts up
is absorbed within about half a minute. Sound activity stays on for 60 s after
the last active block. Frames captured while the device plays its own sound
are skipped, as for Room level: Sound activity keeps its last "on" through the
hold time, and otherwise reads missing (unknown in HA) once there have been 3 s
without quiet audio. Sound activity reads missing at once while the
microphone is muted. Restlessness reads missing for a minute in which less than
half the audio was usable (own playback or mute).

This is passive listening, so it only notices someone who makes some sound; a
person sitting or sleeping perfectly still reads as no activity. The
thresholds are not yet tuned on a device.
**Voice heard** is a binary sensor (device class `sound`) that turns on when
the device hears someone, so Home Assistant can send an announcement to the
Echo where a person was last heard. It turns on for sustained voice activity
(at least `esphome_voice_heard_min_ms` of voice, default 400 ms, within a
one-second window), or when this device wins a wake word. It stays on for
`esphome_voice_heard_hold_seconds` (default 60, 10-600) after the last one,
then turns off. It is off by default and listed only when the owner turns on
**Voice heard** under Sensors for Home Assistant (`"esphome_voice_heard_sensor":
true` in the web configuration). Like Room level
it reads the ring's stream and only the on/off state leaves the device. waked
marks frames its voice activity detector judged active with the stream's
`VOICE` flag (bit 1); frames captured while the device plays (`PLAYBACK`) and
muted audio never count. When several Echos hear the same wake word, the one
that wins the wake arbitration ("only the nearest device answers") turns its
sensor on; the others turn theirs off at once and ignore speech for 15
seconds, so the talker shows up in one room, the same one that answered.
The detector is energy-based, so a TV or radio with
people talking counts as voice too. The minimum and hold time are first
guesses and need checking on hardware.

The script blueprint `docs/blueprints/libreecho_announce_nearby.yaml` uses it:
given each Echo's Voice heard sensor, it announces through
`assist_satellite.announce` on the Echo whose sensor is on and turned on most
recently, or, if none is on, the one that turned off most recently within a
time limit (15 minutes by default). If nobody was heard within that time, it
announces on a fallback list, or on every listed Echo.
**Sound** is an event entity for household sounds: `smoke_alarm` (smoke and
fire alarms, which also covers the beeping of most CO alarms), `doorbell`,
`dog_bark`, `baby_crying`, `glass_breaking` and `siren`. It is off by default
and listed only when the owner turns on **Sound events** under Sensors for Home
Assistant (`"sound_events": true` in the web
configuration. A separate service, `libreecho-soundd`, does the listening. It
reads the same shared audio stream and runs Google's YAMNet AudioSet
classifier (Apache 2.0; 521 classes, 0.975 s windows) on ONNX Runtime, at a
lower CPU priority than the wake word. While sound events are off it holds no
stream and no model. While on, it only classifies when the room is clearly
louder than its own recent level: a 100 ms block at least
`sound_events_gate_db` (default 10) above a slow baseline of the room, and
above -55 dBFS. It keeps classifying, two windows a second, for 3 s after the
last loud block. A sound that never stops (a vacuum, a running tap) raises the
baseline within a minute or two, so the classifier does not run for ever. The
device's own playback and muted audio are never classified, so a smoke alarm
can be missed while the Echo plays music loudly. An event needs
`sound_events_hits` (default 2) windows in a row over its threshold. It then
waits `sound_events_cooldown_seconds` (default 30) before that event can be
reported again. Thresholds are per event, as percentages in
`sound_threshold_<event>`. The defaults are smoke alarm 25, doorbell 30, dog
40, baby 40, glass 30 and siren 40. Glass breaking listens for AudioSet's
"Shatter" class only, since "Glass" also fires on clinking dishes. All of
these are first guesses that still need checking on a real Echo. Only the
event name leaves the device.

Measured off the device: with the real model, a synthetic T3 smoke alarm is
reported, while a quiet room and a loud broadband noise burst are not. One
window takes about 2-3 ms on a desktop CPU. On the Echo, expect roughly 10-20%
of one core while the gate is open and about 20-35 MB of memory while sound
events are on. That is scaled from host measurements, not measured on an Echo.

The four hardware buttons are offered as event entities, one each: **Volume up
button**, **Volume down button**, **Microphone mute button** and **Action
button**. Each event's type is the gesture: `press`, `long_press` (reported
once the button has been held for 0.8 s) or `double_press` (two presses starting
within 0.35 s of each other). A short press is reported after that 0.35 s
window, so it can arrive a fraction of a second after the press. The buttons
keep working locally as before; the events only report what the buttons did.
An entity only sees presses from a button the board has.

With knock commands on (`knock_commands`, off by default, in the Buttons
settings), a **Knock** event entity is listed too. Its types are `double_knock`
and `triple_knock` (three or more knocks). Two knocks also act on the device:
a ringing timer or alarm stops, else a reply that is playing ends, else music
pauses or resumes like the Action button's Play / pause. Three knocks only reach
Home Assistant, for your own automations.

Device activity is offered the same way, as three more event entities. None of
them carries transcript text, TTS or media URLs, or timer names; each event is
only its type:

- **Voice assistant** (`wake_word`, `listening`, `thinking`, `replying`,
  `finished`, `stopped`): `wake_word` when the wake word is heard on the
  device, `listening` when the request opens, `thinking` when capture ends,
  `replying` when the reply is about to play, and one closing event per turn:
  `finished` when it completed, or `stopped` when it was cancelled or failed.
  Announcements and follow-up turns open and close their own turn the same way.
- **Playback** (`started`, `stopped`): a finite reply or announcement URL starts
  or stops playing on the device. Plain media-player URLs (radio streams) and
  Bluetooth/AirPlay audio are not reported.
- **Timer** (`started`, `updated`, `cancelled`, `finished`): the timer events
  Home Assistant sends for its voice timers. A timer ringing on the device is
  not reported yet.

### Timers on the light ring

Home Assistant's voice timers ("set a timer for ten minutes") ring on the
device through `timerd`, like timers set in the control centre. While any
timer runs, the ring shows the one that ends soonest as a warm amber arc that
starts full and shrinks around the ring as the time runs out; the last
ten seconds breathe. A timer Home Assistant has paused is shown frozen at half
strength, but only when no other timer is running. When a timer goes off the
whole ring pulses amber until it is dismissed (Action button, "stop" or the
control centre). Alarms do not show an arc.

The ring has one order of priority, highest first: a voice turn, a ringing
timer, Home Assistant's own light or `set_ring` overlay and the volume meter,
the timer countdown, music's light show, an ambient glance, and the idle ring.
Do not disturb is not a layer: it caps whatever is showing at its quiet
brightness, and its ring setting (dim, off or night light) only changes the
idle ring. So a countdown still shows, dimmed, when do not disturb has the ring
off. The arc is drawn at a fixed level so it stays visible when the idle ring
is dimmed or off.
`timerd` sends ledd a `timer` command (`{"remaining_ms","total_ms","paused"}`,
`{"ringing":true}` or `{"active":false}`) only when the soonest timer changes,
and again every 30 seconds so a restarted ledd picks it up. ledd animates
between updates.

These entities are event-only: they carry no state, and HA receives them only
while it is subscribed to the device's states, as with the buttons.

The LED ring is offered as an **LED ring** light: on/off, RGB colour, brightness
and three effects, **Solid**, **Pulse** and **Flash** (the ring's own overlay
patterns). HA's setting is shown on the ring only while the device is not
showing its own voice indicator. The voice steps above take the ring while a
turn is open, and HA's state is applied again when the turn ends, so a change
made during a turn waits for it. Turning the light off releases only HA's
overlay; the ring returns to the saved ring settings. The light's state is kept
in the daemon, so a restart of the satellite turns the light off and returns
the ring to its saved settings.

**Do not disturb** is offered as a switch, with its settings beside it in the
device's configuration section: **Do not disturb schedule** (switch), **Do not
disturb start** and **Do not disturb end** (times, local to the device), **Do
not disturb ring** (select: `Dim`, `Off` or `Night light`) and **Do not
disturb brightness** (number, 0-100 %). They share one settings file with the
web page and the device, so a change made in either place shows in the other
within a couple of seconds. Turning the switch on or off while the schedule is
on holds until the next start or end; changing the schedule or its times
applies the schedule at once. While the mode is on, announcements are
acknowledged as finished without playing, unless they are allowed in the web
page (`PUT /api/v1/dnd` with `"announcements": true`). The ring look's pulse,
the indicator dot and the announcement setting are only in the web page.

The satellite also offers eight **device actions** for Home Assistant automations
(ESPHome user services, under the device's ESPHome services in HA, for example
`esphome.<device>_announce`). Each validates its arguments first; a malformed
call disconnects that Home Assistant client and changes nothing. A call that
arrives during a voice turn, playback or another LED write is ignored rather
than queued, so the device's own activity keeps priority.

- **announce**: `text` (string, 1-500 bytes, no control characters). The text
  is spoken through the device's TTS (audiod `speak`, the same path as the
  voice replies). Not available as a URL. A refused text is named in the
  satellite's log; for longer announcements use Home Assistant's
  `assist_satellite.announce`.
- **play_sound**: `name` (string, lowercase letters, digits, `-` or `_`, up to 48
  characters). Plays one of the bundled sounds by name (currently `action-1`,
  `action-2`, `action-3`); a name with no bundled file plays nothing.
- **set_ring**: `colour` (string `#RRGGBB`), `effect` (string `Solid`, `Pulse` or
  `Flash`) and `duration` (integer, 1-300 seconds). Shows the colour on the ring
  for the duration, then releases only that overlay; the ring returns to what it
  was showing before.
- **set_room_eq**: `filters` (string, the room EQ compact list from
  `src/room_eq.h`, such as `63.0,4.50,-6.5;118.5,2.00,-3.0`, up to 8 filters;
  `""` clears them) and `enabled` (integer 0 or 1). Saved and applied by audiod
  exactly as `PUT /api/v1/audio/room` does.
- **room_eq_sweep**: `repeats` (integer 1-16 plays the room calibration sweep,
  0 stops it). Ignored while a voice turn or playback is running.
- **room_ident**: `slot` and `slots` (integers, slots 1-8, slot 0 to slots-1).
  Plays this Echo's identifying chord so the Room EQ page can tell which Echo
  the phone is nearest; each Echo asked at once gets its own slot. Ignored
  while a voice turn or playback is running; audiod refuses it during a sweep.

The ha-libreecho companion integration's **Room EQ** page uses the last two to
measure the room with a phone over Home Assistant's own HTTPS address, and
`room_ident` to find which Echo the phone is next to. The
**Room EQ** switch (configuration category) turns the measured filters on and
off without losing them, and the diagnostic **Room EQ filters** text sensor
shows the list audiod is running. Both follow audiod's status, so a change made
in the web UI shows in HA within a second; an audiod without room EQ reports no
state for them.
- **set_ambient**: `name` (string, 1-15 of `a-z`, `0-9`, `_`, `-`; not `all`),
  `colour` (`#RRGGBB`), `effect` (`Solid` or `Breathe`), `brightness` (integer
  1-100) and `minutes` (integer 0-1440; 0 keeps it until cleared). Shows an
  **ambient glance**, see below. Setting a name again updates it in place.
  Unlike the other actions it is not ignored while the device is busy: the
  glance simply waits under whatever is showing.
- **clear_ambient**: `name` (a glance name, or `all`).

### Ambient ring

Ambient glances are quiet colours for Home Assistant states you want to see
at a glance: rain in the next hour, a door left unlocked, trash day. They are
the resting ring, so anything else the ring has to say comes first: a voice
turn, a timer countdown or ringing, the volume meter, `set_ring` and the LED
ring light, the music visualizer, a sunrise alarm and Do not disturb all hide
them, and they come back afterwards. Idle auto-off does not hide them, since
they were asked for. Up to four glances share the ring in equal arcs (three
pixels each with four), starting at the front, in the order they were first
set; a fifth is refused until one is cleared. `Breathe` slowly pulses its arc
(about 4 s). Brightness is relative between glances: the brightest sets the
ring's level and the others are drawn dimmer beside it, all under the ring's
own brightness limits and the Do not disturb cap.

Glances live in memory, so a reboot clears them: have your automation set
them again when the device reconnects, or use the blueprint in
`docs/blueprints/libreecho_ambient_glance.yaml`, which shows a colour while
an entity is in a chosen state and re-applies it when Home Assistant starts
and every 10 minutes.
For example:

```yaml
triggers:
  - trigger: state
    entity_id: lock.front_door
actions:
  - if: "{{ is_state('lock.front_door', 'unlocked') }}"
    then:
      - action: esphome.kitchen_echo_set_ambient
        data: {name: door, colour: "#ff3000", effect: Breathe, brightness: 30, minutes: 0}
    else:
      - action: esphome.kitchen_echo_clear_ambient
        data: {name: door}
```

Disabling HA restores the previously selected **Local** or **Custom** mode and
its settings. Custom Whisper/Piper addresses, model/voice choices and assistant
configuration are not erased. There is no protocol selector, legacy satellite
banner, or staged compatibility state. Integration bit 1 remains HA-enabled;
missing/old `ha_protocol` values normalize to `esphome`.

### Voice sounds and follow-up questions

The satellite plays short tones of its own, generated on the device: two
rising notes when the wake word is heard (or, with server-side wake, when Home
Assistant hears it), one short lifted note when a reply asks a question and the
microphone opens again, and two low notes when a request fails. Two falling
notes when the microphone closes are available but off by default. Cancelling
a request plays nothing. Do not disturb silences all of them. They can be
switched off together with the **Voice sounds** switch entity
(`switch.<device>_voice_sounds`, config category) or one by one in the control
centre (Audio, Voice sounds); see `GET/PUT /api/v1/voice-sounds` in API.md.

Follow-up questions use Home Assistant's `continue_conversation` (and an
announcement or `assist_satellite.start_conversation` / `ask_question` that
expects an answer): after the reply the device reopens the microphone with the
same conversation. While it waits for an answer the ring shows the Listening
colour steadily instead of pulsing. If no speech starts within
`voice_followup_seconds` (default 6, 2-15), or Home Assistant reports that it
heard nothing (`stt-no-text-recognized`), the follow-up ends quietly: no error
flash and no error sound. Once speech starts, Home Assistant decides when it
ends as usual.

### Whisper replies

Whisper a request and the reply comes back quietly. While the request is sent
to Home Assistant the satellite keeps up to 1.28 s of it (after the wake
word) and classifies it when the reply starts (`src/adapter/voice_whisper.c`):
a whisper has no pitch, so most speech frames show only weak periodicity.
A whispered request's spoken reply plays at `voice_whisper_volume` percent of
its normal level (default 25); music and announcements are unchanged. A
follow-up too short to judge keeps the previous turn's choice. The
**Whisper replies** switch (`switch.<device>_whisper_replies`, config
category, key 180) turns it off; the level is set in the control centre
(Audio, Voice sounds). The thresholds are a first guess and still need tuning
on hardware. A whispered wake word may not trigger; the Action button starts a
turn too.

### Intercom calls

"Call the kitchen" opens a live two-way call to the Echo in that room. The
[ha-libreecho](https://github.com/powdermilkman/ha-libreecho) integration
handles the request: it picks the Echo in the room, checks it is online, not
on a call and not in Do not disturb, and calls the ESPHome action
`intercom_start` (key 182: `peer` IPv4 address, `token` 32 hex digits,
`caller`, `peer_room`) on both Echos. From then on the audio goes straight
between the two Echos over UDP port 6055 (`src/adapter/intercom.h`); Home
Assistant is not in the audio path.

- The caller's own reply ("Calling the kitchen") plays first; the call opens
  when that turn is over (or gives up after 30 s).
- Calls connect straight away, like a drop-in. Both Echos play two rising
  notes and turn the ring green while the call is open, whatever the voice
  sound settings say, so a microphone is never opened silently. Two falling
  notes play when it ends.
- Each Echo sends the same echo-cancelled 16 kHz speech it would send to Home
  Assistant and plays the other side's audio on the system bus, the echo
  canceller's reference. Music is ducked during the call. With the
  microphone muted, silence is sent.
- "Stop", the Action button, or the `intercom_end` action (key 183) hangs
  up. A call also ends after 60 s with nobody talking, after 15 minutes, or
  when the other Echo goes quiet on the network for 5 s (20 s before it has
  been heard at all, while its own reply finishes).
- The wake word is ignored during a call, and no reply or announcement plays
  over it.
- The **Intercom** text sensor (`sensor.<device>_intercom`, key 184) reads
  `idle`, `calling` (set up, nothing heard from the other Echo yet) or
  `connected`.

Security follows the wake arbiter's LAN trust: packets are accepted only from
the other Echo's address with the call's random token.

### Sleep timer

"Stop the audiobook in 30 minutes" ends playback quietly. The
[ha-libreecho](https://github.com/powdermilkman/ha-libreecho) integration
turns the phrase into the ESPHome action `sleep_timer` (key 185: `minutes`
1-720, `fade_seconds` 0-600); calling it again changes the timer, and
`sleep_timer_cancel` (key 186) stops it. The timing lives in
`src/adapter/sleep_timer.c`.

- Nothing changes during the countdown. The last `fade_seconds` (the
  integration sends 120) step the master volume down on a gentle curve
  (start x (1 - x)^2), and the ring shows a dim warm glow (the `sleep`
  ambient glance) that dims with it. The ring is not lit before the fade.
- At the end the Echo pauses what plays: Music Assistant through Sendspin,
  so it keeps the position in the book, or this Echo's own radio.
  Bluetooth cannot be paused from the Echo. The volume stays at 0 until
  playback has stopped (at most 20 s), then the volume from before the fade
  comes back, so the next play starts at the old level.
- A short Action press during the fade cancels the timer and puts the
  volume back.
- The **Sleep timer** sensor (`sensor.<device>_sleep_timer`, key 187) reads
  the whole minutes left, 0 when off. The **Sleep timer ended** event
  (`event.<device>_sleep_timer_ended`, key 188) fires `finished` or
  `cancelled`.
- The timer does not survive a restart of the ESPHome service; a restart
  during the fade puts the volume back first.

### Inbox (notifications on the Action button)

ha-libreecho keeps an inbox of notifications for the household and glows the
ring (the `inbox` ambient glance) while any wait. It tells the Echo how many
wait with the ESPHome action `set_inbox` (key 189: `count` 0-99). While the
count is above 0, a short Action press reads them instead of doing its usual
job: buttond sees `"inbox"` in esphomed's `status.json`, sends one `inbox`
datagram to esphomed's control socket, and the **Inbox** event
(`event.<device>_inbox`, key 190) fires `read`; Home Assistant then speaks the
notifications on this Echo. A long press keeps its own action (usually
listen), a press during a voice request still cancels it, and a ringing alarm
is still snoozed first. The count is forgotten when Home Assistant
disconnects, so a stale inbox never takes over the button.

### No music visuals for audiobooks

The light ring's music visualiser is meant for music. When this Echo's Music
Assistant player is reading an audiobook or a podcast, ha-libreecho calls the
ESPHome action `set_spoken_audio` (key 191: `active` true or false), and the
ring stays on its resting look instead of dancing to the narrator. ledd holds
the visualiser off (`set_visualizer_hold`) without touching the saved **Music
visualizer** setting, so music brings it straight back. The hold is released
when Home Assistant disconnects. In Home Assistant the per-Echo switch **Music
visuals off for audiobooks** (on by default) turns this off.

### Household settings

Settings that used to be reachable only in the control centre are also
Home Assistant entities, all in the config category, so the ha-libreecho
**Settings** tab can keep every Echo in the house on one household value while
any Echo keeps its own. They are read back from where the device keeps them and
written through the same command or file the web API uses, so the control
centre and Home Assistant always agree, and a change made on the Echo is
reported to Home Assistant (the integration then marks it as that Echo's own
value).

| Key | Entity | Type | Kept by |
| --- | --- | --- | --- |
| 200 | Stop word sensitivity | number 0-100 | waked (`set_stop_sensitivity`) |
| 202 | Noise suppression | switch | web config `voice_noise_suppression` |
| 203 | Whisper volume | number 10-100 % | web config `voice_whisper_volume` |
| 204 | Follow-up listen time | number 2-15 s | web config `voice_followup_seconds` |
| 205-208 | Listen, follow-up, end and error tones | switches | web config `voice_sound_*` |
| 209 | Button tones | switch | web config `button_tones` |
| 210 | Ducking level | number 0-100 % | audiod (`set_duck_percent`) |
| 211 | Volume leveling | switch | audiod (`set_volume_leveling`) |
| 212-216 | Equalizer preset, bass, low mid, high mid, treble | select, numbers -6 to +6 dB in 0.5 dB steps | audiod (`set_tone`) |
| 217 | Speaker boost | select Off, +3 dB, +6 dB | audiod (`set_boost`) |
| 218-219 | Idle light, idle light auto-off | selects | ledd (`set_idle_mode`) |
| 220-223 | Music visualizer, speech-reactive ring, speech style, ring points at talker | switches, select | ledd |
| 140 | Auto ring brightness (follows the room light, off by default) | switch | ledd (`set_auto_brightness`) |
| 224-225 | Do not disturb indicator, announcements during Do not disturb | switches | dnd.json |
| 226-227 | Action button press and long press | selects | web config `button_action`, `button_action_long` |
| 228 | Knock commands | switch | web config `knock_commands` |
| 229-234 | Sound events, voice heard, room level, sound activity, speech text sensors, Bluetooth proxy | switches | web config (the Home Assistant options) |
| 237 | Sunrise alarm lead | number 0-30 min (0 off, else 5-30; 15 by default) | timerd (`sunrise_set`) |
| 256-258 | Alarm volume, alarm volume ramp, snooze length | numbers 0-100 % (50; 0 keeps the volume), 0-300 s (60), 1-30 min (9) | timerd (`alarm_settings_set`) |
| 238-240 | Auto restart for updates, auto restart when, auto restart idle time | switch (on), select When idle / During Do not disturb (Do not disturb), number 5-240 min (30) | web config `auto_restart_updates`, `auto_restart_window`, `auto_restart_idle_minutes` |
| 241 | Music style | select Lively / Tide / Breathe / Drift (Lively) | ledd `set_music_style` |

Keys 201, 235 and 236 are not used: Home Assistant's own wake word select
already covers the wake phrase, and update settings stay on the device. A
value the device refuses (out of range, an unknown option, a daemon that is
down) is answered with the current state, so Home Assistant's control snaps
back without dropping the connection. Switching knock commands or one of the
Home Assistant options changes which entities exist, so the connection
restarts once and Home Assistant lists the entities again. The web daemon
reads the button and noise suppression keys back from the file before each
request, so a change from Home Assistant is not undone by a later web save.

### Wake-up alarms

Alarms live on the Echo (timerd), so they ring without Home Assistant or the
network. Home Assistant sees and sets them through these entities (keys
250-259; 256-258 are the household settings above):

| Key | Entity | What it does |
| --- | --- | --- |
| 250 | Next alarm (text sensor, timestamp) | The next pending alarm, ISO 8601 UTC; unknown when none is set |
| 251 | Alarm (event) | `ringing`, `snoozed`, `stopped` (someone stopped it), `missed` (it rang out) |
| 252 | Snooze alarm (button) | Snoozes every ringing alarm for the snooze length |
| 255 | Alarms (diagnostic text sensor) | Every alarm as `id:HHMM:days:sound:state:tag`, `;` between them; days a hex mask (bit 0 Sunday, `00` once), sound `a`/`b`/`m` (auto, beep, music), state `p`/`r`/`z` (pending, ringing, snoozed); cut at an alarm to fit 255 bytes |
| 253 | `set_alarm(epoch, hour, minute, days, sound, tag, label)` | `epoch` > 0 rings once at that instant; else `hour:minute` on `days` (mask), or once at the next such time when `days` is 0. `sound` auto, beep or music; `tag` up to 23 of A-Z a-z 0-9 - _ for the integration's own copy |
| 254 | `cancel_alarm(id)` | Cancels that alarm (never a timer or reminder) |
| 259 | `alarm_music(playing)` | Home Assistant started (true) or could not start (false) the music for the music alarm ringing here |

While an alarm rings the volume ramps from a quarter of the alarm volume to it
and returns afterwards; the ring is the owner's own ring sound when one is set
(sound auto) or the two-tone beep (beep). A music alarm stays silent for 10
seconds while Home Assistant starts Music Assistant on this Echo and calls
`alarm_music(true)`; without that call, or after 3 minutes of music with
nobody stopping it, the Echo rings its own sound too. Music alarms ring for 10
minutes before they count as missed, others for 5. Stopping an alarm (stop
word, knock, the Stop alarms and timers button) ends a running Do not disturb
schedule early; a manual Do not disturb stays on.

### Restart to finish an update

An update installed from Home Assistant's firmware update entity (or the
control centre) is written to the other slot and waits for a restart. With
**Auto restart for updates** on (the default) esphomed restarts the Echo by
itself once it has been idle for **Auto restart idle time** (30 minutes by
default) without a break, and with **Auto restart when** set to *During Do not
disturb* (the default) only while Do not disturb is on. Idle means: the audio
engine is idle (no music, reply, announcement or ringing timer), no voice turn
or intercom call, no sleep timer, no update being written, and timerd (`next`)
reports no countdown, no Home Assistant timer and no alarm or reminder due in
the next 15 minutes. Anything that cannot be read counts as busy. It never
restarts in the first 10 minutes after boot.

The restart is the supervised request networkd also uses (`reboot` published
at `/tmp/reboot.request`). Each installed update gets one automatic restart:
the pending record's transaction id is saved to
`/data/libreecho/config/auto-restart-update` first, and an update that is
still pending after its automatic restart is left for a manual restart, so a
failed activation never loops.

### New wake word versions from a trainer

ha-libreecho can watch a microWakeWord trainer (such as Tater's, with its
auto-train mode) and install each new version of a word on the Echos. It calls
the ESPHome action `install_wake_model` (key 192) with `name` (the folder name,
for example `hey_subtlety_v4`), `manifest` (the microWakeWord v2 JSON, at most
4 KB, already naming `<name>.tflite`), `model_url` (http or https), `sha256`
(of the model) and `select`. esphomed downloads the model with curl in a child
process (at most 8 MB, 120 s), checks the SHA-256, and installs it through the
same staging and checks as an upload from the control centre's Wake word page.
With `select` on it then becomes the wake word, exactly as picking it in Home
Assistant's wake word list does. The diagnostic event **Wake model install**
(key 194) reports `installed` or `failed`; the reason is in the log. A name
that is already installed counts as installed and is not downloaded again.
`delete_wake_model` (key 193: `name`) removes an older version; the word in
use and the stock Alexa model are never removed. Clips still go straight from
the Echo to the trainer (Privacy, Upload server).

### Cancelling a request

A request can be cancelled at any stage, and the light ring then goes straight
back to idle (no error flash). Home Assistant is told to stop the run, and
nothing from that run is played afterwards:

- **Action button**: while a request is in progress (listening, thinking or
  replying), a press cancels it instead of doing its usual job. A button whose
  action is set to `disabled` stays inert.
- **Home Assistant**: the device exposes a **Cancel request** button entity
  (`button.<device>_cancel_request`), usable from dashboards and automations.
- **Wake word**: saying the wake word again while Home Assistant is thinking
  cancels the request. While listening and replying the wake word does not
  cancel (your own command, or the reply's echo, could contain it); use the
  button, Home Assistant or "stop" there.
- **"Stop"**: while a reply or announcement plays, or a timer or alarm rings,
  saying "stop" on its own (no wake word) ends it. The reply stops at once and
  no follow-up question opens; every ringing timer and alarm is dismissed, and
  music and pending timers are left alone. A "stop" heard while nothing plays
  only dismisses ringing timers. The word is recognised on the device by the
  microWakeWord "stop" model, which runs only while something is sounding;
  nothing is sent anywhere. It needs a build that ships the model (the
  `stop` folder beside `vad`); without it, `waked` status reports
  `"stop_word":"missing"` and the wake word is still needed.

For about 1.5 seconds after a cancel, a new wake word is ignored, so late events
from the stopped run can never attach to a new one. `buttond` reaches
`esphomed` through the root-only datagram socket
`/run/libreecho/esphome-control.sock` (`--control-socket`); the only command is
`cancel`, and it does nothing when no request is in progress.

## Server-side wake word (optional, off by default)

By default the wake word is detected on the device by `waked`, and that stays
the only path that starts a turn. The owner can instead let Home Assistant run
wake detection, as in ESPHome's "wake word on Home Assistant" mode, by setting
`"esphome_server_wake": true` in `web-config.json`, switched by **Wake word in
Home Assistant** in the control centre's Home Assistant panel. The option is
read when the daemon starts or on SIGHUP, which a save from the panel sends.

While it is on, Home Assistant owns voice, and the satellite is subscribed,
`esphomed` opens a run with `USE_VAD|USE_WAKE_WORD` and no wake phrase, then
streams the post-AEC mono 16 kHz microphone continuously. Home Assistant's
wake engine decides when a turn begins. On-device wake events are ignored while
the option is on. The ring pulses the listening colour while the stream is open.
`/run/libreecho/esphome-status.json` reports `server_wake` (configured) and
`server_wake_streaming` (audio is being sent now).

Mute, the privacy switch, or the unsubscribe of Home Assistant ends the stream
at once with a stop request. After a run ends or times out, streaming restarts
after one second, unless it is muted or privacy is on. Nothing streams while
the option is off or Home Assistant does not own voice. Saves from the web UI
keep the `esphome_server_wake` key.

## Bluetooth proxy (experimental, off by default)

The satellite can offer Home Assistant a passive Bluetooth proxy that forwards
raw LE advertisements from `btd`. It is not advertised unless the owner opts in
with `"esphome_bluetooth_proxy": true` in `web-config.json`, switched by
**Bluetooth proxy (experimental)** in the control centre's Home Assistant panel.
The option is read when the daemon starts or on SIGHUP, which a save from the
panel sends, and web saves keep the key.

While it is off (the default) the device info reports
`bluetooth_proxy_feature_flags = 0`, Home Assistant creates no Bluetooth
scanner for the device, a Bluetooth subscribe request is ignored, and
`esphomed` never asks `btd` to scan.

When it is on, the device reports feature flags 119 (passive scan, active
connections, remote caching, cache clearing, raw advertisements, and scanner
state and mode) and, once `btd` has published it, the controller address as
`bluetooth_mac_address`, so each Echo appears in Home Assistant as its own
Bluetooth scanner. While Home Assistant is subscribed:

- `btd` runs a **continuous passive scan** on the kernel's mesh receiver
  (`MGMT_OP_SET_MESH_RECEIVER`, behind the kernel's mesh experimental
  feature): 30 ms of listening every 320 ms, the ESPHome default, with the
  controller's duplicate filter off, so every advertisement from every device
  is reported. A kernel without that feature falls back to LE discovery,
  which is active, filters duplicates and runs in 10 s bursts.
- LE host support is switched on for the scan and off again when the last
  subscriber leaves. A web Bluetooth scan can run at the same time; the kernel
  pauses the passive scan for it.
- Advertisements of up to 62 bytes (advertisement plus scan response) are
  relayed. `esphomed` drains up to 32 of them from a 128-entry ring every
  100 ms.

### Connections

Home Assistant can also connect to BLE devices through the Echo (SwitchBot,
locks, sensors that need a connection to read). The device offers **3
connection slots** and reports them with `BluetoothConnectionsFreeResponse`.

- Each connection is an L2CAP socket on the LE ATT channel, opened by
  `esphomed` itself; the kernel creates the link from the scan that `btd`
  already runs. `esphomed` is the ATT client: MTU exchange (it offers 247),
  service, characteristic and descriptor discovery, read (with Read Blob for
  long values), write (prepared writes when the value does not fit one PDU),
  write without response, and notifications and indications, which are
  forwarded for every handle because Home Assistant writes the CCCD itself.
- Nothing is cached on the Echo (the REMOTE_CACHING contract: Home Assistant
  keeps the services it was sent), so a clear-cache request always succeeds.
- Pairing is not offered: there is no Bluetooth agent to store bonds. Devices
  that need an encrypted link should use another proxy.
- A connection closes when its Home Assistant client disconnects, the device
  drops the link, an ATT request goes unanswered for 20 s, or the proxy is
  switched off.

How many simultaneous LE connections the MT8163 controller accepts has not
been measured yet.

### Room presence with Bermuda

[Bermuda](https://github.com/agittins/bermuda) estimates which room a phone,
watch or tag is in from the signal strength each Bluetooth scanner reports.
It works with this proxy as with any ESPHome proxy:

1. Turn the proxy on on each Echo that should act as a room sensor, and set
   that Echo's area in Home Assistant (or its **Room** in LibreEcho, which is
   sent as the suggested area).
2. Install Bermuda (HACS) and add its integration. Every Echo shows up as a
   scanner; pick the devices to track in Bermuda's options.
3. Phones with randomised addresses need Bermuda's private BLE device support
   (an IRK) or the Home Assistant companion app's BLE transmitter.

Signal strength is noisy indoors. Place Echos away from large metal objects,
and expect the room to settle a few seconds after someone moves. Continuous
passive scanning matters here: with discovery bursts Home Assistant saw each
device about once every 10 s, which is too sparse for Bermuda.

## Protocol contract

The reviewed interoperability baseline is Home Assistant **2026.9.4**, which
pins **aioesphomeapi 46.2.0**, and ESPHome schema commit
`fb65096e`. Native API version is **1.14**. Voice-assistant feature flags are
**61**: the `SPEAKER` bit (2) is deliberately omitted because it selects streamed
TTS PCM instead of URL playback. The connection uses Noise; there is no legacy
AuthRequest gate. Conversation continuation metadata is handled at `INTENT_END`,
not `RUN_END`.

Replies stream. When the pipeline's TTS accepts streamed text, Home Assistant
sends `tts_start_streaming` once the conversation agent has written about 60
characters. The device then opens the reply URL and plays the WAV or MP3 while
it is still being generated. WAV starts once about 150 ms of audio is
buffered. If the stream runs dry mid-reply, because the TTS produces a sentence
slower than it plays, playback waits for 1.5 s of audio or the end of the reply
before it resumes, giving one pause instead of a stutter. If no data arrives for
3 s after the reply started, typically TCP backing off after the Wi-Fi dropped
frames, the device opens a new connection to the same URL. Home Assistant
serves the stream again from its cache, so the device skips the bytes it
already has. A replay that starts with different bytes, or ends before them, fails. From the start of a turn, the device feeds the speaker silence. This hides the
audio output's power-up behind STT and the agent, and keeps the output from
shutting down mid-reply. When music is playing, the same silence keeps the
engine's media duck engaged from the wake (on-device or Home Assistant's
server-side wake) through listening, the agent, the reply and any continued
listening, and it is released when the turn ends by any path. A reply fails if
no data arrives for 20 s, or if it runs past 180 s or 32 MiB.

These protocol contracts are host-verification targets, not a claim that this
image has been deployed or acoustically tested. Protocol/framing, audio and
media-event implementation are separate from the Web control-plane checks.

## Private key and status

The canonical configuration stores `esphome_noise_key` as a canonical base64
encoding of exactly 32 bytes (44 characters including one trailing `=`). Empty
is an explicit **unprovisioned** state: the daemon initially uses the all-zero
Noise PSK, and HA provisions the device. Restrict provisioning to a trusted LAN.
Config saves preserve an existing provisioned key. Config and its backups are
mode `0600`; ordinary config exports, voice status and diagnostics never reveal
the key. There is no web reveal/rotation endpoint in this change.

The daemon consumes `--config` through the normal `LE_CONFIG_PATH` and writes
bounded status to `/run/libreecho/esphome-status.json`. Its init script is
`/etc/init.d/libreecho-esphomed.init`, with pidfile
`/var/run/libreecho-esphomed.pid`. Stable factory/persisted device identity is
retained; this migration does not change network or kernel policy.

`GET /api/v1/voice-pipeline` reports `home_assistant.protocol: "esphome"`,
`port: 6053`, `ready`, and `connected`. Readiness binds the trusted daemon
executable, PID/start time/boot identity and its own listening-socket inode to
validated status. Connected additionally requires an actual native API session,
not simply a listening port. Missing/malformed/stale status, an unrelated PID or
an unrelated listener reports false. Audio/capture readiness remains separately
gated by adapter and privacy state; neither field probes dormant Custom
Whisper/Piper endpoints in HA mode.

Native wake selection is persisted independently and survives ordinary config
saves. `esphome_active_wake_word`
mirrors the selection file (`/data/libreecho/config/wake-model`): the stock
`alexa`, an owner-staged folder name, or empty for disabled. The Home
Assistant voice configuration lists the stock model plus every valid staged
model with a derived phrase ("Ok Nabu" for `ok_nabu`); selecting a listed id or
an empty list writes the same selection file the web UI uses and restarts the
wake service, which bounces `micd` as well because it holds waked's only stream
offer. Unknown ids close the session rather than silently keeping the old word.
A staged model that disappears falls back to the stock model. Host lifecycle
tests script only engine compute; trained-model quality and hardware capture
through reload remain separate acceptance gates.

## Transitions and failures

On Linux, a requested transition returns **202/pending** while a tracked worker
stops the old owner and starts the new one. Poll voice status; concurrent voice
changes return **409**, while ordinary APIs continue to operate. A failed
activation restores the prior persisted voice intent before restoring its
service graph, without reverting unrelated settings accepted in the meantime.
The completed failure is visible as `restart.state: "failed"`; a rollback
failure is called out explicitly. Missing ESPHome installation returns **501**
before any local services are stopped. A failed HA stop never activates a
competing local owner.

Focused host checks:

```sh
python3 tests/test_esphome_control.py
python3 tests/test_esphome_control_http.py
node tests/test_voice_assistant_ha_mode_ui.js
```

The HTTP test requires `build/libreecho-web`. Tests use injected private paths
or a private mock configuration, and clean up their fixture processes. They do
not contact hardware or prove speaker/microphone performance.
