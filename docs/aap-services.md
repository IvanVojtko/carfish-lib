# AAP services

Per-channel behaviour of every service the library implements. Message ids are
the `u16` at the start of each payload; the same numbers mean different things
on different channel types.

## Media sinks: video and audio (phone → car)

| id | name | dir | body |
|---|---|---|---|
| 0x0000 | DATA | ph→HU (sinks), HU→ph (mic) | `[u64 timestamp_us][payload]` |
| 0x0001 | CODEC_CONFIG | ph→HU | SPS+PPS (H.264), AudioSpecificConfig (AAC) |
| 0x8000 | SETUP | ph→HU | `{1 codec}` |
| 0x8001 | START | ph→HU | `{1 session_id, 2 config index, 3 mode, 4 options}` |
| 0x8002 | STOP | ph→HU | `{}` |
| 0x8003 | CONFIG | HU→ph | `{1 status, 2 max_unacked, 3 config indices[] (preference order)}` |
| 0x8004 | ACK | HU→ph (ph→HU for mic) | `{1 session_id, 2 count}` |
| 0x8005 / 0x8006 | MICROPHONE_REQUEST / RESPONSE | | `{1 open, 2 anc, 3 ec, 4 max_unacked}` / `{1 status, 2 session}` |
| 0x8007 | VIDEO_FOCUS_REQUEST | ph→HU | `{2 mode, 3 reason}` |
| 0x8008 | VIDEO_FOCUS_NOTIFICATION | HU→ph | `{1 mode, 2 unsolicited}` |

Codecs: 1 PCM, 2 AAC_LC, 3 H264_BP, 4 AAC_LC_ADTS, 5 VP9, 6 AV1, 7 H265. The
library uses H264_BP for video and PCM for audio.

### Video

```
ph ── CHANNEL_OPEN ─► HU ─► OK
ph ── SETUP{codec=H264_BP} ─────────────────► HU
ph ◄──────── CONFIG{status, max_unacked, [preferred indices]} ─── HU
ph ── VIDEO_FOCUS_REQUEST{mode=PROJECTED} ──► HU
ph ◄──────── VIDEO_FOCUS_NOTIFICATION{mode=PROJECTED} ─────────── HU
ph ── START{session_id, config_index} ──────► HU      → VideoStream::start()
ph ── CODEC_CONFIG [SPS+PPS, Annex-B] ──────► HU
ph ── DATA [ts][access unit] … ─────────────► HU
ph ◄──────── ACK{session_id, n} ──────────────────────────────── HU
```

* **Configuration**: the first index in CONFIG that the encoder can do; H.264
  is limited to 1920 px on both axes (larger needs H.265). The session caps the
  frame rate at 30.
* **Bitrate** (the stock phone's heuristic): `max(visible_pixels × 2.75 + 1.5 Mbit/s, 2 Mbit/s)`,
  doubled at 60 fps. Passed as `VideoFormat::bitrateKbps`.
* **Timestamps**: a monotonic clock in µs.
* **Flow control** (HU < 6.0): at most `max_unacked` frames in flight; each ACK
  returns `count`. When the window is full the frame waits and goes out, in
  order, as ACKs come (the stock phone waits up to 300 ms before it drops);
  meanwhile the stream is told to make no new frames
  (`VideoStream::setHeadUnitBusy`). A queue past 8 frames is dropped: the
  session asks the encoder for an IDR and skips frames until it arrives. Older
  head units take 2 frames and can need over 100 ms to ack a key frame
  (Skoda MIB Einstieg over WiFi); dropping at once there sent nothing but key
  frames, 2 to 6 a second. HU ≥ 6.0 is ackless.
* **Focus modes**: 1 PROJECTED, 2 NATIVE (the car shows its own UI — stop
  encoding), 3 NATIVE_TRANSIENT, 4 PROJECTED_NO_INPUT_FOCUS.

### Media audio

Audio sinks carry `audio_type` 1 GUIDANCE, 2 SYSTEM, 3 MEDIA (4 TELEPHONY
exists in the enum, but never advertise or expect it: call audio stays on
Bluetooth HFP). The library opens MEDIA (48 kHz stereo S16LE) when the
application supplies an `AudioStream`:

1. channel open → SETUP{PCM} → CONFIG;
2. AUDIO_FOCUS_REQUEST{GAIN} on the control channel, `AudioStream::prepare()`
   (`stop()` if the answer is no);
3. when the focus state allows media (below): START, `AudioStream::start()`,
   DATA chunks (2048 frames = 8192 bytes ≈ 42.7 ms at 48 kHz stereo). Ahead of
   the first PCM chunk go up to 3 of silence, at most a third of the ACK
   window: a car that plays from the first chunk on would run dry, with a pop,
   the first time a chunk is late;
4. when it no longer does: `AudioStream::stop()`, STOP;
5. at `shutdown()`: AUDIO_FOCUS_REQUEST{RELEASE} before BYEBYE_REQUEST.

ACK windowing applies below HU 5.0. SYSTEM audio is not implemented.

### Navigation voice (GUIDANCE sink)

Opened when the head unit advertises a GUIDANCE sink and the application set
a guidance `AudioStream` (`Session::setGuidanceStream()`). Format: the
configuration index the HU names in CONFIG, else 48 kHz mono on HU ≥ 1.6 when
offered, else 16 kHz mono (in practice 16 kHz mono). The stream is started at
CONFIG and runs all session; the library gates it (ported from Autosail's
`AudioOut`):

1. a chunk with a sample beyond ±8 opens a prompt:
   AUDIO_FOCUS_REQUEST{GAIN_TRANSIENT_MAY_DUCK};
2. until focus is granted, up to 1 s of the newest audio is held;
3. once granted: START, then DATA after a 200 ms lead (or 200 ms, for a chime
   shorter than that), the whole backlog in order (below HU 5.0: up to
   max_unacked + 4 in flight, the rest waits for ACKs);
4. media audio that was playing goes on, lowered to
   `Config::guidanceDuckGain` (0.2, Android's own ducking) until 1 s after the
   voice's last sound. The session scales PCM itself; a stream that emits AAC
   gets `AudioStream::setGain()`;
5. 3 s without sound: STOP, then hand the focus back: AUDIO_FOCUS_REQUEST{GAIN}
   if the music had it, {RELEASE} if the car plays a source of its own (a GAIN
   switches a VW MIB3 from the radio to the phone) or there is no media audio,
   nothing while a LOSS_TRANSIENT the car sent of its own accord lasts (it gives
   the focus back);
6. focus lost mid-prompt: STOP and drop the backlog; a new START follows if
   focus comes back while the prompt still sounds.

The session emits `guidanceChannelKnown(bool)`: true once the channel is set up
and the stream runs, false without a GUIDANCE sink or a guidance stream, when
the car refuses the channel or leaves its setup unanswered for 5 s, or when the
stream fails to start. On false the car hears the voice only if the application
mixes it into media.

### Audio focus

After Autosail's `CarAudioFocus`. AUDIO_FOCUS_NOTIFICATION is `{1 state,
2 unsolicited}`. One that isn't unsolicited answers the oldest request still
open; a request unanswered for 2 s is skipped when a newer one waits (cars leave
some without an answer).

The answer to a prompt's request is about the voice alone: it neither stops
nor starts the music. The same goes for states 2 and 7 while a prompt sounds.

| State | Media plays | Voice plays |
|---|---|---|
| 1 GAIN, 6 GAIN_MEDIA_ONLY | yes; as a prompt's answer: as before | yes |
| 2 GAIN_TRANSIENT | yes; during a prompt: as before | yes |
| 4 LOSS_TRANSIENT_CAN_DUCK | yes (the car ducks it); as a prompt's answer: as before | yes |
| 7 GAIN_TRANSIENT_GUIDANCE_ONLY | no; during a prompt: as before | yes, during a prompt |
| 3 LOSS | no; as a prompt's answer: as before | only as the prompt's answer (Ford SYNC 4) |
| 5 LOSS_TRANSIENT | no | no |

After a prompt answered with LOSS, the media channel gets a STOP and a new START
once GAIN is back, in case the car closed the stream; the `AudioStream` is not
stopped for it.

Requests: GAIN 1, GAIN_TRANSIENT 2, GAIN_TRANSIENT_MAY_DUCK 3, RELEASE 4.
The library does not re-ask when a car leaves a GAIN unanswered (Autosail
asks twice more at 500 ms intervals).

### Microphone (MediaSource, car → phone)

Opened on demand — the library toggles it with the voice button (keycodes 231
VOICE_ASSIST and 84 SEARCH):

1. phone: MICROPHONE_REQUEST `{open=true, anc=false, ec=false, max_unacked=2}` (no SETUP);
2. HU: MICROPHONE_RESPONSE `{status, session}` → `microphoneStarted(rate, channels)`;
3. HU: DATA `[ts][PCM]`, typically 16 kHz mono → `microphoneData()`; the phone ACKs each `{session, 1}`;
4. phone: MICROPHONE_REQUEST `{open=false}` → `microphoneStopped()`: on the next
   press of the voice button, or after `Config::microphoneMaxMs` (30 s).

An application that makes no use of the sound should set
`Config::voiceKeyOpensMicrophone = false`: the voice button then only gives
`voiceRequested(true)` and the car's microphone stays closed.

## Input (car → phone)

| id | name | dir |
|---|---|---|
| 0x8001 | INPUT_REPORT | HU→ph |
| 0x8002 | KEY_BINDING_REQUEST `{1 keycodes}` | ph→HU |
| 0x8003 | KEY_BINDING_RESPONSE `{1 status}` | HU→ph |

`InputReport {1 timestamp, 3 touch, 4 keys, 5 absolute, 6 relative, 7 touchpad}`.

**Key binding.** The head unit forwards only keys the phone binds. Bind
**exactly** the keycodes it advertises in `InputSourceService.keycodes_supported`:
some head units reject a request containing an unsupported code and then
forward nothing (status −18 KEYCODE_NOT_BOUND, −20 INVALID_INPUT). Only if
nothing is advertised does the library bind a known default set.

**Keys** `{1 keycode (Android KEYCODE_*), 2 down, 3 metastate, 4 longpress}` —
mapped on press:

| keycode | signal |
|---|---|
| 85 / 79 PLAY_PAUSE / HEADSETHOOK, 126 PLAY, 127 PAUSE, 86 STOP, 87 NEXT, 88 PREVIOUS, 90 FAST_FORWARD, 89 REWIND | `mediaKey("play-pause" / "play" / "pause" / "stop" / "next" / "prev" / "ff" / "rew")`, `-long` appended for long presses |
| 4 BACK, 3 HOME, 82 MENU, 19–22 DPAD, 23 DPAD_CENTER | `navKey("back" / "home" / "menu" / "up" / "down" / "left" / "right" / "select")` |
| 5 CALL, 6 ENDCALL | `phoneAnswer()`, `phoneReject()` |
| 231 VOICE_ASSIST, 84 SEARCH | microphone toggle, `voiceRequested(bool)` |
| 65536 rotary | `navKey("rotary")` |

**Relative events (field 6)** — rotary knobs, scroll wheels and some
steering-wheel track buttons arrive here, not as keys (a field-tested car's
"next track" button did, and was dead until field 6 was parsed). The library maps each event to one track skip:
`delta > 0` → `mediaKey("next")`, `< 0` → `"prev"`.

**Touch** `{1 pointers[{1 x, 2 y, 3 id}], 2 action_index, 3 action}`; actions
0 DOWN, 1 UP, 2 MOVE (5/6 pointer down/up, multi-touch is not mapped yet).
The car reports coordinates in some source resolution that covers the
**visible** area (frame minus margins). The rule, ported from F-Auto's
`TouchMapper`, per axis:

* no declared touch panel → the visible area;
* a declared panel larger than the visible area on **both** axes and with the
  same aspect ratio (±1 %) → the car really reports visible-area pixels, map
  1:1 (Ford SYNC 4: declares 1200×1244, visible area 1042×1080 — scaling by the
  panel lands every tap short of the far edge);
* a declared panel exactly the frame size, on an axis where the frame has a
  margin → the car copied its video config into the panel and reports
  visible-area pixels, map 1:1 (SmartScreen Tcar: 1280×720 panel and frame,
  245 px height margin, touches stop at y 475 — scaling 720 onto 475 put taps
  up to 160 px above the finger). If a touch on that axis lands past the
  visible area, the axis switches to the declared panel for the session;
* a declared panel exactly the frame size of **another** video config the car
  offers, and not of the visible area's shape (aspect ratio more than 10 % off)
  → the same copy, taken from a config that is not the one in use; visible-area
  pixels, map 1:1 (Jeep Uconnect 5, Marelli IVI2020: an 800×480 panel, its
  smallest config, on a 1920×1080 frame of which 1920×640 shows — scaled by the
  panel, taps near the left edge landed 56 px right and 74 px low, and worse
  further out, until a far tap proved the panel too small). A larger such
  panel is switched to like the frame-sized one;
* otherwise the declared panel, scaled onto the visible area;
* a declared panel that is the frame turned on its side counts as the frame in
  all of this: the car swapped width and height (Suzuki, Bosch unit: a 480×800
  panel on an 800×480 frame, touches up to x 790 and y 466);
* if a coordinate ever exceeds the declared panel, that axis switches to the
  visible area for the rest of the session.

`position = raw × visible / source + margin`, clamped to the visible area, and
emitted as `touch(action, pos)` in video-frame pixels.
Every pointer of a report is checked against these rules before the action's
pointer is mapped. The rules live in `include/carfish/touchmapper.h`;
`tests/test_touchmapper.cpp` covers each logged head unit and every case of
F-Auto's `TouchMapperTest`.

For a head unit these rules get wrong, `Session::setScreenAdjust()` takes the
user's own margins (per side, replacing the car's) and a forced touch source
(`TouchMapper::Source`: visible area, declared panel or video frame). It
applies to a running stream at once. `carIdentified()` names the car and
`screenReported()` gives what the car said, so an application can keep the
adjustment per car and show the car's own values next to it.

## Sensors (car → phone)

| id | name |
|---|---|
| 0x8001 | REQUEST `{1 type, 2 min period}` (ph→HU) |
| 0x8002 | RESPONSE `{1 status}` |
| 0x8003 | BATCH (field number = sensor type) |
| 0x8004 | ERROR |

Types: 1 location, 2 compass, 3 speed, 4 rpm, 5 odometer, 6 **fuel**,
7 parking brake, 8 gear, 10 **night mode**, 13 **driving status**, 19 accel,
20 gyro, 21 GPS satellites. The library requests driving status and night mode,
and fuel, speed and location when the car advertises them.

**Location.** `LocationData {2 latitude e7, 3 longitude e7, 4 accuracy mm,
5 altitude cm, 6 speed mm/s, 7 bearing e6}`. WGS84 like the phone's GPS (1 to 3 m
apart on the road, in a user's test), but the altitude is above sea level and
the phone's above the ellipsoid (some 50 m apart there). No usable timestamp.

**Speed.** `SpeedData {1 speed in mm/s (int32), 2 cruise engaged, 4 cruise set
speed}`, the car's own, independent of GPS. Nearly every head unit in our logs offers it (not the SmartScreen Tcar).

**Fuel / EV.** `FuelData {fuel_level %, range km, low_fuel_warning}`. The car is
treated as electric only when `supported_fuel_types` lists ELECTRIC (10) and no
burnable fuel (1–9, 11): a plug-in hybrid lists both and would otherwise get
"arriving with 0 %" warnings. AAP carries **no** battery capacity or
consumption; the car's own range embeds its consumption model. Many head units
keep vehicle sensors to themselves; the "head unit sensors: …" log line shows
what a car offers.

## Instrument cluster navigation (NavigationStatusService, field 8)

Turn-by-turn on the car's own cluster, drawn by the car from these messages
alone (cluster video is a separate, optional second video sink).

**Advertisement**: `minimum_interval_ms` (1, a rate floor the phone must
honour), `type` (2: 1 IMAGE, 2 ENUM), `image_options` (3: height, width, colour
depth) for IMAGE clusters.

| id | name | dir |
|---|---|---|
| 0x8001 / 0x8002 | START / STOP (the cluster wants / releases guidance) | HU→ph |
| 0x8003 | STATUS `{1 status}`: 0 UNAVAILABLE, 1 ACTIVE, 2 INACTIVE, 3 REROUTING | ph→HU |
| 0x8004 | TURN_EVENT (legacy) `{1 road, 2 turn_side, 3 event, 4 image PNG, 5 turn_number, 6 turn_angle}` | ph→HU |
| 0x8005 | DISTANCE_EVENT (legacy) `{1 meters, 2 time_to_turn_s, 3 display_distance_e3, 4 display unit}` | ph→HU |
| 0x8006 | STATE `{1 steps[] (≤ 3), 2 destinations[]}` | ph→HU |
| 0x8007 | CURRENT_POSITION `{1 step_distance, 2 destination_distances[], 3 current_road}` | ph→HU |
| 0x8008 | ENERGY_FORECAST `{1 bytes: VehicleEnergyForecast}` | ph→HU |

`NavigationStep {1 maneuver{1 type, 2 roundabout_exit_number, 3 angle}, 2 road{1 name},
3 lanes[{1 lane_directions[{1 shape, 2 is_highlighted}]}], 4 cue{1 alternate_text[]}}`.
Maneuver types are the Car App Library's `Maneuver.TYPE_*` (see `navigation.h`).
`NavigationDistance {1 meters, 2 display_value, 3 display_units}` with units
1 METERS, 2 KILOMETERS, 3 KILOMETERS_P1 (one decimal), 4 MILES, 5 MILES_P1,
6 FEET, 7 YARDS.

Rules the library follows (from the decompiled Gearhead relay and car tests):

* HU ≥ 1.6 gets **only** STATE + CURRENT_POSITION; HU < 1.6 **only** the legacy
  TURN + DISTANCE pair. Sending both confused clusters (stale turns).
* REROUTING only to HU ≥ 1.6; the next guidance update switches back to ACTIVE.
* Send when guidance exists even without START (some head units never send
  it); respect `minimum_interval_ms` but never drop the newest update (it is
  sent when the window ends).
* **Ending guidance**: STATUS(INACTIVE) alone left the last turn on a Ford SYNC
  4 cluster. The library first overwrites it with an empty STATE and an empty
  CURRENT_POSITION, then sends INACTIVE.
* IMAGE clusters get a white-on-transparent arrow PNG in the legacy TURN_EVENT.
* **EV forecast** (HU ≥ 5.1, electric cars): `VehicleEnergyForecast {1 energy_at_next_stop,
  2 distance_to_empty}`, each `EnergyAtDistance {1 distance_meters, 2 arrival_battery_energy_wh,
  3 time_to_arrival_seconds}`. The energy is in Wh, so it needs the pack
  capacity the user enters (`setBatteryCapacityKwh()`):
  `arrival = capacity × SoC × (range − distance) / range`.

## Phone status (field 10)

The in-Android-Auto call screen, so the car does not switch to its native phone
UI. **Call audio always stays on Bluetooth HFP**; AAP never carries call voice.

| id | name | dir |
|---|---|---|
| 0x8001 | PHONE_STATUS `{1 calls[{1 state, 2 duration_s, 3 number, 4 caller_id, 5 number_type, 6 thumbnail}], 2 signal_strength}` | ph→HU |
| 0x8002 | PHONE_STATUS_INPUT `{1 {action}, 2 number, 3 caller_id}` | HU→ph |

Call states: 1 IN_CALL, 2 ON_HOLD, 3 INACTIVE, 4 INCOMING, 5 CONFERENCED,
6 MUTED; an empty list clears the call UI. Input actions: 7 CALL → answer,
6 BACK → reject. Some head units send KEYCODE_CALL / ENDCALL on the input
channel instead.

## Bluetooth (field 6)

The car's Bluetooth side (HFP / A2DP). The descriptor is
`BluetoothService {1 car_address, 2 supported_pairing_methods (packed)}`, methods
1 OOB, 2 NUMERIC_COMPARISON, 3 PASSKEY_ENTRY, 4 PIN. This is how a phone says
which phone it is: some factory head units (Mazda Connect) keep their own screen,
never granting video focus, until they have the phone's address.

| id | name | dir |
|---|---|---|
| 0x8001 | PAIRING_REQUEST `{1 phone_address, 2 pairing_method}` | ph→HU |
| 0x8002 | PAIRING_RESPONSE `{1 status, 2 already_paired}` | HU→ph |
| 0x8003 | AUTHENTICATION_DATA `{1 auth_data, 2 pairing_method}` | HU→ph |
| 0x8004 | AUTHENTICATION_RESULT `{1 status}`: 0, or -15 AUTH_DATA_MISMATCH | ph→HU |

* When the channel opens the session sends PAIRING_REQUEST with the phone's
  address as text, upper case with colons (`Config::bluetoothAddress`, else
  BlueZ's `Adapter1.Address` of the first of hci0..hci3), asking for numeric
  comparison when the car offers it (or lists nothing), else PIN, else the first
  method listed. Without an address nothing is sent. `Config::bluetoothPairing =
  false` leaves the channel closed.
* The car answers with PAIRING_RESPONSE (`bluetoothPairingResponse(ok,
  alreadyPaired, carAddress)`). The phone then connects when it has a pairing
  with the car, else discovers and pairs with it — what `BluetoothPairer` does
  through BlueZ. It forgets a pairing only when connecting fails for a missing
  key, never because the response lacks `already_paired`: a Honda (protocol
  1.0) answers twice, without the flag and a second later with it, about a
  phone that is paired and connected. A repeated response for the same car
  does not restart what the first one began.
* While pairing, the car sends the passkey or PIN it shows (six digits,
  `%06u`) in AUTHENTICATION_DATA (`bluetoothAuthenticationData()`) and waits:
  the phone compares it with its own pairing's and answers AUTHENTICATION_RESULT
  (`sendBluetoothAuthenticationResult(match)`) — once per authentication data,
  never unasked, and only to head units of protocol 1.5 or newer.

## Media playback status (field 9)

Now playing on the car's own screens (cluster, native media display).

| id | name | dir |
|---|---|---|
| 0x8001 | STATUS `{1 state (1 STOPPED, 2 PLAYING, 3 PAUSED), 2 media_source, 3 playback_seconds, 4 shuffle, 5 repeat, 6 repeat_one}` | ph→HU |
| 0x8002 | INPUT `{1 action}`: 3 LEFT → prev, 4 RIGHT → next, 5 ENTER → play-pause | HU→ph |
| 0x8003 | METADATA `{1 song, 2 artist, 3 album, 4 album_art, 5 playlist, 6 duration_seconds, 7 rating}` | ph→HU |

Album art must be a PNG of at most 256×256 (Gearhead rejects anything else).
