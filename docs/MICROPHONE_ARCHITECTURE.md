# LibreEcho microphone architecture

## Current contract

`libreecho-micd` is the sole owner of microphone capture. It starts at boot but
does not open ALSA until a client explicitly requests a stream.

The confirmed hardware endpoint is:

```text
ALSA card 0, device 24
9 channels
S24_3LE
16 kHz
```

Each capture word is left-justified: the 16 valid bits sit in the top two
bytes and the low byte is padding. The decoder reads the top 16 bits and
ignores the low byte. (Treating the word as a 24-bit integer makes every
sample 256 times too large, so the stream clips at any gain and a quiet room
measures around 2400 RMS instead of the array's real 12-17.)

Raw lanes 0 through 6 carry the seven physical microphones. Lanes 7 and 8 are
inactive or reserved transport lanes and are not offered to consumers. The
stock Radar `audio_device.xml` profile must be applied before capture: all four
TLV320AIC3101 ADCs use their DIF1 left/right inputs, 20 dB analog PGA gain, and
FPGA timestamps disabled.

The daemon exposes `/run/libreecho/mic.sock` using the normal LibreEcho JSON
line protocol:

- `status` returns capture availability, activity, raw format, per-device
  `miccal.0` through `miccal.6` metadata, the measured geometry and the
  fixed-beam pipeline settings. It never starts capture.
- `stream_raw` returns one JSON response line and then switches that connection
  to the interleaved raw PCM byte stream.
- `stream_mono` does the same for the calibrated, beamformed, high-passed mono
  stream (`pcm_s16_le`, 16 kHz). `libreecho-waked` keeps one open. Its OK
  header is sent only once the capture has delivered audio; if the codec
  cannot be opened, the client gets `microphone capture unavailable` instead
  of an OK header followed by an empty stream.
- `beams` returns a snapshot of the beamformer while a `stream_mono` is
  running (see below), or `running:false` when none is.
- `stream_logical` fails closed: no consumer needs per-microphone logical
  streams yet.

Only one capture stream is admitted at a time.

## Geometry

Measured on a Radar by scratching each port in turn (each port lit exactly one
lane, 23-30 dB above the next loudest). Angles are clockwise viewed from above,
with 0 degrees at the front (the volume-down button):

```text
lane 0 rear-left    150      lane 3 front-right  330
lane 1 rear-right   210      lane 4 front-left    30
lane 2 action       270      lane 5 mute          90
lane 6 centre
```

Lanes 0-5 run round the ring in order (lane n at 150 + 60n degrees); opposite
pairs are 0/3, 1/4 and 2/5. A chirp from the device's own speaker reached all
six ring lanes within +/-0.4 samples, so the capture path adds no lane-to-lane
offset: any inter-lane delay in a recording is acoustic. The source of truth is
`src/adapter/mic_array_geometry.h`.

## Calibration

The seven IDME values (`/proc/idme/miccal.N`) are Q14 gains with `16384` as
unity, one per ALSA lane: the stock `libasp.so` applies `miccal.N` to lane N.
`micd` applies them the same way (direct Q14 multiply) before beamforming.

## Processing

```text
9 raw ALSA lanes
  -> 7 microphone lanes (top 16 bits of each word)
  -> per-lane miccal gain
  -> per-lane 80 Hz high-pass
  -> fixed-beam beamformer (lanes 0, 1, 3, 4 by default)
  -> second-order 80 Hz high-pass
  -> mono S16_LE at 16 kHz
  -> consumers: wake word, voice assistant
```

The high-pass runs on each lane before the array processing, as the stock
`MicPreProcess` stage does with its `micsHpf_` state. Filtering only the mixed
output left correlated low-frequency energy -- fan rumble, traffic, handling
and DC -- inside the beam covariance and in the average and single mixes.
Because the same filter runs on every lane, the lanes keep their relative
phase, so steering, averaging and the beam design are unchanged.

The beamformer (`src/adapter/mic_beamformer.c`) follows the shape of the stock
Radar speech front end: a 256-point STFT with a 128-sample (8 ms) hop and 12
fixed beams spaced 30 degrees apart. The beams are superdirective (minimum
variance against diffuse noise) and designed at start-up from the geometry,
with per-frequency diagonal loading that keeps white-noise gain at or above
-3 dB. Each beam passes a talker on its axis at unity gain. Output is delayed
by 16 ms.

Beam selection scores each beam by its speech-band (312 Hz-4 kHz) power over
its own running noise floor. That floor falls at once and rises 3 dB per
second, so steady sources such as fans or music raise their beam's floor along
with its power and do not take the beam. A rival must be 3 dB above its floor
and beat the selected beam by 1.5 dB for 96 ms to take over. Between
utterances the selection stays on the last talker.

The Beam microphones setting (below) picks 4, 6 or 7 microphones;
`LE_MIC_BEAM_MICS` (for example `0,1,2,3,4,5`) overrides it with any subset
for experiments. The default is the stock speech front end's four.

The earlier fixed 4-sample delay-and-sum on lanes 0 and 3 was removed in
0.14.4: the lanes arrive in step, so a fixed delay suited one source direction
only and comb-filtered speech from every other direction.

### High-pass

The mono stream runs through a second-order (24 dB/octave) 80 Hz high-pass
built from two identical non-resonant sections, so the passband has no peaking.
The first trainable stage of the pipeline is the VAD, and a single section
still passed roughly 41% of a 40 Hz tone into it; two sections cut that to
about 17% and take a 20 Hz thump down from about -13 dB to about -26 dB, while
300 Hz stays within 1 dB of where it was. This is what keeps fan rumble and
handling noise out of the energy baseline. `status` reports
`pipeline.highpass_order`.
### Wake detection gate

`waked` runs the VAD in `src/adapter/voice_dsp.c` over the beamformed mono
stream and reports its `vad_score` with every observation, so a click or a
playback burst with a high model score can be rejected.

The stock front end tracks the same floor with minimum statistics; the
`subDuplexVadFlrMstatLength`, `subDuplexVadFlrMstatSubFrms`,
`subDuplexVadFlrAttack`, `subDuplexVadFlrDecay`, `subDuplexVadFlrFastAttack`,
`subDuplexVadFlrCountLim`, `subDuplexVadFlrMinDelta`,
`subDuplexVadInitialNoiseLevel` and `subDuplexVadMinNoiseLevel` keys are all in
`libasp.so`. This detector keeps a one-second window of the quietest inactive
frames, takes the second-quietest frame as the floor (so one digital-silence or
dropped-sample frame cannot set it), limits a drop to 12 dB per frame, and
starts at the configured floor rather than at the first captured frame. A
stream that starts mid-sentence or after a codec click recovers to the room's
own level within that window instead of staying desensitised.
### Lane watch

The stock front end carries a dedicated `MicOcclusionDetector` module and
reports `AFEDiagMicCompensationMaxGain` and `AFEDiagMicCompensationNumberofMics`
in its diagnostics: it watches what each microphone actually hears. LibreEcho
applied the IDME gains once and then trusted all seven lanes forever, so a
covered or failed microphone quietly biased every mix that included it.

`src/adapter/mic_watch.c` compares each lane with the median of the lanes in
use over one-second windows and flags a lane that is more than 12 dB down for
three windows in a row. It needs two good windows to clear, ignores windows
where the array is below the idle floor, and treats half or more of the set
being down as a level change rather than a hardware fault. Flagged lanes are
left out of the `average` mix and the automatic `single` pick, reported as
`pipeline.occluded_lanes` and in `/api/v1/microphones/beams`, and logged once
on each transition. The beamformer keeps the microphone set it was designed
for: the fixed weights and the noise-covariance estimate are geometry, and
dropping a lane there would need the whole design rebuilt.

## Mix mode

The owner picks how the speech microphones become the mono stream with
`microphone_mix` on `PUT /api/v1/audio` (see `docs/API.md`):

- `beamformer` (default): the fixed-beam output described above.
- `average`: the mean of the lanes in the speech set, rounded to nearest.
- `single`: one array microphone. `microphone_lane` picks lane 0-6 (array
  microphone 1-7); `-1`, the default, uses the lowest-numbered lane in the
  speech set (lane 0 by default). The lane is set live with `set_lane` (`{"lane":N}`),
  reported as `pipeline.microphone_lane`, and saved in the web configuration.
  It is only used in `single` mode.

The beamformer runs in every mode, so its selection and the beam view stay
current, and switching modes does not restart the stream. The mode is held in
the shared slot that the stream worker reads each frame. `set_mix` changes it
live, and `status` reports it as `pipeline.microphone_mix`. At start-up micd
reads the saved value from the web configuration named by `LE_MIC_CONFIG`.
Average and single output are not delayed by the 16 ms beamformer latency, so
a switch causes a one-time step of about 16 ms in the stream.

### External microphones

Only the on-board array is selectable. A USB audio input is not possible on
the radar image: the running MT8163 kernel is built without
`CONFIG_SND_USB_AUDIO` (checked in `/proc/config.gz` on radar, 2026-11-01).
Bluetooth audio input is not part of this contract. Adding an external source
needs the USB audio driver in the kernel, and any new source must stay behind
micd, the sole capture owner.

The dot has no seven-microphone array: its capture is a single TLV320AIC3101
codec, and the array stream returns no samples there, so `single` with a lane
choice is radar-only.

## Beam view and direction of arrival

`GET /api/v1/microphones/beams` (see `docs/API.md`) exposes the `beams`
snapshot: per-beam power and power over the noise floor, a rough direction of
arrival, how directional the sound field is, and the selected beam. The stream
worker publishes it every hop through a seqlocked shared mapping; no audio
leaves `micd` through this path. The web UI draws it as the *Direction of
arrival* preview on **Audio > Microphones**.

The direction is the loudest beam, refined by a parabola through its
neighbours. It shows where the most sound comes from, including steady noise,
while the selected beam follows talkers. The two can therefore differ.

## Developer settings

Three settings on the Audio page, kept by micd (`set_lane_aec`,
`set_ring_follow`, `set_beam_mics`; saved as `microphone_lane_aec`,
`ring_follow_voice` and `microphone_beam_mics`):

- **Cancel echo on each microphone** (on by default: on the dev Echo, wakes
  over music scored ~0.91 median against ~0.79 with one canceller after the
  beam, for ~66% of one core in waked against ~38%). A client that asks `stream_mono` for
  `"lanes":true` (waked, when it is built with AEC3) gets the beamformer's
  microphone lanes, interleaved, instead of the beam (header `"lanes":true`,
  `"channels"`, `"mic_mask"`). waked runs one multi-channel AEC3 over the
  lanes (one linear filter per lane, one shared suppression gain, no noise
  suppression), then the same beamformer micd would run, with the playback
  hold and the wake lock applied there, then its usual canceller and noise
  suppressor on the beam. It sends its beam view back to micd every ~96 ms
  (`beam_report`), so `beams` keeps answering (`"source":"per-microphone-aec"`).
  Changing the setting ends the stream; waked reconnects for the other format.
  See `src/adapter/mic_lanes.h`. waked status: `per_microphone_aec`.
- **Light follows voice** (off by default). ledd asks micd for `beams` (every 80 ms while on,
  every 2 s otherwise) and, while the ring is otherwise idle, shows a dim
  lobe at the direction of arrival whenever a beam stands 3 dB above the
  average beam and 6 dB above its own noise floor. ledd status:
  `ring_follow`, `follow_level`.
- **Beam microphones**: 4 (default, lanes 0, 1, 3 and 4), 6 (the ring,
  lanes 0-5) or 7 (ring and centre). It picks the beamformer's microphones
  and so, with per-microphone cancelling, the lanes waked cancels. Each lane
  adds roughly 7% of one core in waked while music plays. Changing it ends
  every mono stream so clients reconnect with the new set.
  `LE_MIC_BEAM_MICS` still overrides it.

## Safety and privacy properties

- No capture starts merely because the device boots.
- Only one capture session is admitted at a time, avoiding ALSA ownership
  races.
- Status and beam inspection never start capture, and neither carries audio.
- Raw capture is not retained by `micd`.
- The UI/API authentication and privacy policy remain in front of browser
  streaming and the beam view.

## Knock detection (off by default)

`libreecho-waked` can screen its cleaned mono frames for knocks: a knuckle on
the table the device stands on, or a tap on its top. Both reach the microphones
mostly through the body of the device, so a knock is a sudden, impulsive,
short thump whose energy sits mostly under ~600 Hz. The detector
(`src/adapter/knock_detector.c`) is off at start-up; buttond switches it on
when the owner turns on knock commands (`knock_commands`, see the Buttons
section of the API):

```text
{"v":1,"id":1,"cmd":"set_knock","args":{"enabled":true}}
```

The same command takes optional integer tuning fields, for setting the
thresholds on a real device without a rebuild: `onset_ratio` (frame energy over
the noise floor, default 12), `min_energy` (mean square, default 10000),
`crest_tenths` (peak over RMS in tenths, default 20), `low_ratio_tenths` (power
in the 100-500 Hz bands over the 1.5-6 kHz bands, in tenths, default 40),
`decay_percent` (the energy must fall to this share of its peak, default 25),
`watch_frames` (within this many 10 ms frames, default 6), and `gap_min_ms` /
`gap_max_ms` (spacing between knocks, default 120 / 600). A request with any
malformed or out-of-range value changes nothing. Tuning lasts until waked
restarts. The reply echoes the values in effect.

`status` reports `knock_enabled`, `knock_count` and `knock_held_frames`. Knocks are counted in a
sequence; once no knock follows within `gap_max_ms`, a sequence of two or more
is reported on the wake subscriber stream as `knock_detected` with
`{"detection_sample":N,"knocks":2}` (or `3` for three or more). A single knock
is never reported: a dropped object, a door or a footstep is one thump. A clap
is broadband, so it fails the low-band test; speech and music are sustained, so
they fail the decay test, and a sound that stays loud raises the noise floor to
its own level. While the device itself plays (the echo canceller's reference
stream is active), knocks are not screened at all and a half-counted sequence
is dropped, because a bass note or a chime reaches the microphones through the
same body a knuckle does; `status` counts those frames as `knock_held_frames`.
A knock never starts a voice turn. The defaults are
bench guesses from synthetic signals and need a real device.

## Smoke alarm detection (experimental, off by default)

`libreecho-waked` can also screen its cleaned mono frames for the T3 temporal
pattern of a smoke alarm: three pulses of a steady tone near 3 kHz, each about
0.5 s long, separated by gaps of about 0.5 s. The detector
(`src/adapter/smoke_alarm_detector.c`) is off at start-up and is switched on
only by the adapter control socket:

```text
{"v":1,"id":1,"cmd":"set_smoke_alarm","args":{"enabled":true}}
```

`status` reports `smoke_alarm_enabled` and `smoke_alarm_count`. While enabled,
each 10 ms frame must pass an energy gate. Frames that pass it are checked for
tonality: one of three Goertzel filters (2.9, 3.1, 3.3 kHz) must hold most of
the frame energy. A run of tonal frames of 0.3-0.9 s, followed by a gap of
0.3-0.9 s and then the next run, counts as a pulse. Three pulses in sequence
report one event, and a further 10 s cooldown applies. Noise, speech, music at
other frequencies and pulses with the wrong length or gap break the sequence.
The detector costs three 160-sample Goertzel passes per frame that passes the
energy gate.

Results go to the wake subscriber stream as `smoke_alarm_detected` with
`{"detection_sample":N,"pulses":3}`. Like a knock, it never starts a voice turn.
`libreecho-buttond` switches it on while the Sound events setting is on and
relays each detection to Home Assistant through the Sound event entity as
`smoke_alarm`.
The timing windows, the tonal threshold and the energy gate are tuned
constants, not a measured standard: they must be checked against the alarm
standard and a real alarm before any conformance claim. Only the T3 pattern is
covered; the CO (T4) pattern has short pulses that do not fit these windows.
The setting is not persisted, not exposed in the HTTP API and not forwarded to
Home Assistant yet.

### Stop word

With the microWakeWord engine, an optional `stop` model folder beside `vad`
gives a bare "stop". It runs only while an owner holds it:

```text
{"v":1,"id":1,"cmd":"set_stop","args":{"owner":"esphome","active":true}}
```

The owners are `esphome` (a reply or announcement is playing) and `timer` (a
timer or alarm is ringing); either one arms the model, and both must release it
to disarm. A hold lapses after 60 s unless renewed, so an owner that dies cannot
leave the model running; `esphomed` and `timerd` renew every 20 s. Arming
starts a fresh score window. The model uses its manifest cutoff (the owner's
wake sensitivity does not move it), the same vad veto and one-second refractory
as a wake word, and never produces a wake, a near miss or a training clip.

A detection goes to the wake subscriber stream as `stop_detected` with
`{"detection_sample":N,"score":S,"cutoff":C}`, without nearest-device
arbitration (only the device that is sounding holds it). `esphomed` ends the
reply quietly and sends `dismiss_all` to `timerd`. `status` reports
`stop_word` (`available` or `missing`), `stop_armed` and `stop_count`.
