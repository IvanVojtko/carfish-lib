# Head-unit notes

What specific head units need, learned from field logs. If your car is not
here, or behaves differently, please open a **head-unit report** issue
([CONTRIBUTING.md](../CONTRIBUTING.md)) — this table is the most useful thing
the project can grow together.

Status: ✅ confirmed working · 🟡 partly / fix awaiting a car test · ❌ not working

| Car / head unit | AAP | Link | Status | Notes |
|---|---|---|---|---|
| Ford Mustang Mach-E, SYNC 4.0 | 1.6 | wireless (WPP 1.6) | ✅ | 1920×1080@60 with an 878 px width margin (visible 1042×1080), 1280×720 and 800×480 also offered. Declares a 1200×1244 touch panel but reports visible-area pixels (touch rule in [aap-services.md](aap-services.md#input-car--phone)). Needed the Gearhead-style WifiVersionResponse. Cluster kept the last turn after STATUS(INACTIVE) → clear sequence (🟡 awaiting test). Answers the navigation voice's GAIN_TRANSIENT_MAY_DUCK with a plain LOSS (seen with Autosail): taken as a grant (🟡 awaiting a carfish-lib car test, also for the music going on lowered). |
| Hyundai i30N (Mobis) | 1.0 | USB | ✅ | Needs the older-head-unit handshake (icons, `"Android"`, manufacturer + model, CertificateRequest). One AAP frame per USB transfer, ≤ 16128 bytes — otherwise drops after 1–3 min. Sent no AOA START while an empty mass-storage function was visible. |
| Hyundai i30N via an AAWireless dongle | 1.0 | wireless (dongle) | ✅ | Same application-level requirements as wired. |
| Skoda (protocol 1.4) | 1.4 | USB | 🟡 | Ignored a 17 KB service discovery request split into two fragments, pinged, then dropped the link. Control messages are now always one frame (icons re-encoded smaller). |
| Peugeot 508, NAC Wave 4 (2019) | – | USB | 🟡 | Advertises no Android Auto UUID over Bluetooth: wired only. First USB session worked; reconnects hung in a blocking UDC unbind → timed UDC writes. |
| Suzuki, Bosch CM unit ("Suzuki SLN Model E") | 1.2 | USB | 🟡 | Wired only, 800×480 without margins. Declares a 480×800 touch panel but reports touches in the 800×480 picture (touch rule in [aap-services.md](aap-services.md#input-car--phone), awaiting a car test). Projects well once started, but asks only a phone it has not yet seen idle: in two days of logs the four sessions that started were those where the cable went in while the session was already waiting, and after the head unit had seen the phone without a waiting session (plugged in first, or a session ended with the cable in) it configured the phone again and again without AOA START, over replugs and a phone restart, with or without BYEBYE, until it was restarted with the cable out. Reading: its START was acknowledged by the kernel and no accessory came ([transport-usb.md](transport-usb.md#a-car-that-stops-asking)); the phone now stays the accessory while the cable is in and comes unasked when the car is silent (awaiting a car test). |
| SmartScreen Tcar (aftermarket screen) | 1.7 | wireless (WPP 1.0) | 🟡 | 1280×720 with a 245 px height margin (visible 1280×475, about 2.7:1). Declares a 1280×720 touch panel but reports visible-area pixels: taps landed up to 160 px too high near the bottom until the frame-sized-panel touch rule (fix awaiting a car test). |
| OpenAuto / aasdk / Crankshaft | – | USB, TCP, WPP | – | Accept a self-signed phone certificate. OpenAuto-based WPP reads one message per socket read: space WPP messages (≥ 120 ms). |

## MirrorLink

Nothing has been tried with carfish-lib's MirrorLink code yet. The one data
point is from [mirror-link-pi](https://github.com/rsyrnicki/mirror-link-pi),
whose findings the default profile copies:

| Car / head unit | MirrorLink | Link | Status | Notes |
|---|---|---|---|---|
| VW Polo, MIB2 Standard (`VW-Mibstd2`) | 1.1 client | USB (CDC-NCM) | 🟡 works with mirror-link-pi (a Raspberry Pi), not yet tried with carfish-lib | Repeats description → client profile → application list every few seconds until it is satisfied. Stopped after `GetApplicationList` when the list held only the VNC server; went on when the list looked like a certified phone's (home screen application, RTP entries for payload types 98 / 99, `allowedProfileIDs`) — profile `phone-like`. Launches `0x00000001`, then asks for the status of `0x1`. Waits for the `AppStatusUpdate` event after a launch. Builds URLs as `URLBase` + `/ctrl/…` (`//ctrl/…`). RGB 565, 800 × 480, about 20 pictures a second. Sends touch and its on-screen keyboard, no knob or hard keys. Went on although the MirrorLink USB command was stalled. Hides the picture while driving. |

When you try a car, the lines to report are `the car is: …`, `the car takes
these encodings`, `the car's display`, `the car's controls`, the profile that
got to `the car connected to the screen`, and any `the car hides the picture`
([mirrorlink.md](mirrorlink.md#reading-a-log)).

## Behaviour families

**Google receiver-library head units** (many OEM wireless units): ignore every
phone WPP message except pings until the WifiVersionResponse carries the phone's
instance id; stop talking after the version exchange unless the phone pings
every second; tear down projection if the phone closes RFCOMM.

**Strict OEM WPP** (reported for Toyota units by F-Auto): withhold
WifiStartRequest until the version response is "satisfactory" (echoed version,
serial, channel type, device info).

**Mobis (Hyundai / Kia)**: exact USB framing (one frame per transfer, maximum
16128 bytes, no 512-multiple transfers without a terminating short packet) and,
at protocol 1.0, the stock phone's exact service discovery request.

**Mazda Connect** (reported by Autosail): keeps its own screen, never granting
video focus, until the phone has sent its Bluetooth address in a pairing
request; a unit that has lost the phone's key shows "couldn't pair device" and
pairs again only when the phone confirms the passkey over AAP
(AUTHENTICATION_RESULT). Pairing completes the bring-up. 🟡 Not yet tested with
carfish-lib.

**Honda** (factory unit on Android 4.0.4, protocol 1.0, USB): the same gate.
It answered every video focus request with NATIVE and audio focus with LOSS
until the pairing request arrived; then it answered the request twice
("accepted", a second later "already paired") and granted video focus on its
own two seconds after that. A focus request repeated in between was still
refused. Seen with the phone already paired and connected to the car's
hands-free. Just after the car starts it can fail several sessions in a row
(TLS records that don't decrypt, a handshake that stops half way); it settled
after about two minutes.

**Older head units in general (< 1.6)**: legacy cluster messages only
(TURN_EVENT / DISTANCE_EVENT), and the stock-phone service discovery request.

## Reading a log

The session logs enough to tell most failures apart:

| Log shows | Usually means |
|---|---|
| `transport connected, waiting for head unit's first AAP message` and nothing else | USB: no accessory interface / gadget problem. Wireless: the car never started its AAP server — look at the WPP part. |
| `TLS established`, `ctrl tx service discovery request`, then silence or a new `VERSION_REQUEST` | the car does not like the service discovery request (size, fragmentation, identity) |
| `head unit rejected authentication`, `the head unit refused the phone certificate` | the certificate is not accepted (certified head unit, see [security.md](security.md#falling-back-between-identities)) |
| `session failed: … last messages: …` | the last messages each way before the drop |
| `stats: … video N sent/M acked (W/X waiting)` with M stuck | the car stopped acknowledging video |
| `head unit services: …` | what the car offers (cluster, phone status, sensors, wireless) |
| `head unit sensors: … fuel types …` | whether battery / range estimates are possible |
| `WPP rx …` / `head unit sent no WifiStartRequest in 5 s; prompting` | where the wireless bootstrap stalls |
