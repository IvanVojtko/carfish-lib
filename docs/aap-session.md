# AAP session

The control channel (channel 0) runs the handshake and session-wide messages;
each service then gets its own channel. Implementation: `include/carfish/session.h`,
`src/aap/session.cpp`.

## Control messages

| id | name | dir | id | name | dir |
|---|---|---|---|---|---|
| 1 | VERSION_REQUEST | HU→ph | 14 | NAV_FOCUS_NOTIFICATION | HU→ph |
| 2 | VERSION_RESPONSE | ph→HU | 15 | BYEBYE_REQUEST | both |
| 3 | ENCAPSULATED_SSL | both | 16 | BYEBYE_RESPONSE | both |
| 4 | AUTH_COMPLETE | HU→ph | 17 | VOICE_SESSION_NOTIFICATION | ph→HU |
| 5 | SERVICE_DISCOVERY_REQUEST | ph→HU | 18 | AUDIO_FOCUS_REQUEST | ph→HU |
| 6 | SERVICE_DISCOVERY_RESPONSE | HU→ph | 19 | AUDIO_FOCUS_NOTIFICATION | HU→ph |
| 7 | CHANNEL_OPEN_REQUEST | ph→HU | 20/21 | CAR_CONNECTED_DEVICES req/resp | |
| 8 | CHANNEL_OPEN_RESPONSE | HU→ph | 22/25 | USER_SWITCH req/resp | |
| 9 | CHANNEL_CLOSE_NOTIFICATION | both | 23 | BATTERY_STATUS_NOTIFICATION | |
| 11 | PING_REQUEST | both | 24 | CALL_AVAILABILITY_STATUS | |
| 12 | PING_RESPONSE | both | 26 | SERVICE_DISCOVERY_UPDATE | |
| 13 | NAV_FOCUS_REQUEST | ph→HU | 0xFFFF | FRAMING_ERROR | |

## Handshake

```
HU ── VERSION_REQUEST  [u16 major][u16 minor]                    (plain) ──► phone
ph ── VERSION_RESPONSE [u16 major][u16 minor][u16 status=0]      (plain) ──► HU
HU ── ENCAPSULATED_SSL ClientHello                                (plain) ──► phone
ph ── ENCAPSULATED_SSL ServerHello, Certificate, … (+CertRequest for HU < 1.6)
      … until the TLS 1.2 handshake completes (phone = TLS server)
HU ── AUTH_COMPLETE {1 status=0}                                  (plain) ──► phone
      ═════ every frame from here on is ENCRYPTED ═════
ph ── SERVICE_DISCOVERY_REQUEST {label, device name, [icons]}           ──► HU
HU ── SERVICE_DISCOVERY_RESPONSE {services[], car / HU strings}         ──► phone
ph ── CHANNEL_OPEN_REQUEST {1 priority=0, 2 service id}   (on channel N, CONTROL) ► HU
HU ── CHANNEL_OPEN_RESPONSE {1 status}                    (on channel N, CONTROL) ► phone
      … per-service setup (aap-services.md)
```

The **head unit always speaks first**; the phone never initiates AAP.

### Version

The head unit sends its version as two raw shorts. The phone answers **1.7**
when the head unit is at or below 1.7, and **6.1** above that (the stock
phone's clamp), with status 0. The head unit's version gates behaviour:

| HU version | Effect |
|---|---|
| < 1.6 | "legacy" handshake (below); cluster navigation uses the old turn / distance events |
| ≥ 1.6 | modern cluster messages, REROUTING status |
| ≥ 5.0 | audio is ackless |
| ≥ 5.1 | EV energy forecast to the cluster |
| ≥ 6.0 | video is ackless (never block on ACKs) |

### Older head units (protocol < 1.6)

The Hyundai i30N (protocol 1.0) completed TLS and AUTH_COMPLETE but never
answered our service discovery request until it looked exactly like the stock
phone's. For these head units the session sends:

* label `"Android"` and device name `"Manufacturer Model"` (Android's
  `Build.MANUFACTURER + MODEL`; the library uses `Config::manufacturerModel`,
  else `NAME` from `/etc/hw-release`);
* the app icon as three PNGs (32, 64, 128 px). The request must still be one
  frame, so the icons are re-encoded with fewer colours (ARGB6666, then
  ARGB4444) until it fits, and dropped only as a last resort;
* a TLS CertificateRequest (the head unit's certificate is accepted whatever it
  is), as Gearhead does.

Head units at 1.6 and newer get just the configured label and device name; this
path is verified on a Ford SYNC 4 and kept unchanged.

### Handshake restarts

If a head unit dislikes our reply it starts over with a new plain
VERSION_REQUEST after a few seconds. Answering on the old encrypted link only
earns an "unexpected message" (0x00FF), so the session resets TLS and runs the
handshake again (at most twice; a restart while running ends the session).

### A handshake that stops

The session ends itself, so the application can reconnect, when the head unit

* sends nothing within 15 s of the transport connecting;
* having started, sends nothing for `Config::handshakeTimeoutMs` (15 s) before
  the channels are open — a Honda stopped after its TLS ClientHello and stayed
  silent for over a minute;
* sends TLS records without a VERSION_REQUEST first: it is continuing a
  handshake this session never saw the start of.

## Service discovery

`ServiceDiscoveryResponse` carries `1 repeated Service`, the car's make, model,
year and vehicle id (2–5), driver position (6), head-unit make, model, software
build and version (7–10) and more. The session logs one line listing every
service the head unit offers, which answers "does this car support X?" from a
user's log.

`Service` has `1 id` (= the channel number) and exactly one descriptor:

| field | service | used by the library |
|---|---|---|
| 2 | SensorSource | night mode, driving status, fuel |
| 3 | MediaSink — video (`video_configs`) or audio (`audio_type`) | main display video, media audio |
| 4 | InputSource | touch, keys |
| 5 | MediaSource (microphone) | car mic |
| 6 | Bluetooth | pairing request: tells the car the phone's address |
| 7 | Radio | – |
| 8 | NavigationStatus | cluster turn-by-turn |
| 9 | MediaPlaybackStatus | now playing on the car's screens |
| 10 | PhoneStatus | in-AA call screen |
| 11 | MediaBrowser | – |
| 12 | VendorExtension | – |
| 13 | Notification | – |
| 14 | WifiProjection | logged: tells whether the car supports wireless AA |

The session opens one channel per service it uses (only the main display,
`display_type` 0, for video) and refuses a head unit without a video sink.

### Video configurations

`VideoConfig`: `1 resolution` (1 = 800×480, 2 = 1280×720, 3 = 1920×1080,
4 = 2560×1440, 5 = 3840×2160, 6 = 720×1280, 7 = 1080×1920, 8 = 1440×2560,
9 = 2160×3840), `2 frame rate` (1 = 60, 2 = 30), `3 width margin`,
`4 height margin`, `5 density` (dpi, required), `11 UiConfig` (insets, not used
yet).

**Margins**: the head unit crops them from the decoded frame. The visible
rectangle is `(wm/2, (hm+1)/2, W−wm, H−hm)` (Android's `Rect`). The Ford SYNC 4
offers 1920×1080 with an 878 px width margin: a 1042×1080 portrait-ish visible
area. Put the UI inside `VideoFormat::contentRect`.

## Session-wide messages

* **PING** — the head unit sends `{1 int64 timestamp}`; the phone echoes it.
  The phone does not originate AAP pings.
* **BYEBYE** — reason 1 user selection, 2 device switch, 3 not supported,
  4 not currently supported, 5 probe supported, 6 wireless projection disabled,
  7 power down, 8 user profile switch. The session answers and ends; on
  `shutdown()` it sends a request with reason 1.
* **Audio focus** — the phone requests `{1 request}`: 1 GAIN, 2 GAIN_TRANSIENT,
  3 MAY_DUCK, 4 RELEASE. The head unit notifies `{1 state, 2 unsolicited}`:
  1 GAIN, 2 GAIN_TRANSIENT, 3 LOSS, 4 LOSS_TRANSIENT_CAN_DUCK, 5 LOSS_TRANSIENT,
  6 GAIN_MEDIA_ONLY, 7 GAIN_TRANSIENT_GUIDANCE_ONLY, at any time.
* **Navigation focus** — 1 NATIVE, 2 PROJECTED (currently only logged).

## Diagnostics

While running the session logs a stats line every 10 s; on failure it logs the
last 12 non-media messages each way with their age, and every message id it
does not handle is logged once per channel.
