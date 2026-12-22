# MirrorLink

MirrorLink is the Car Connectivity Consortium's (CCC) way of showing a phone on
a car's screen: the phone sends its picture over **VNC**, the car sends touch
and keys back, and everything is found and started over **UPnP**. The public
specification is ETSI TS 103 544 (29 parts, v1.3.1, 2019). In its words the
phone is the **MirrorLink Server** and the head unit the **MirrorLink Client**.

Implementation: `MirrorLinkSession` (`include/carfish/mirrorlinksession.h`),
the wire helpers in `mirrorlinkvnc.h` and `mirrorlinkupnp.h`, tests in
`tests/test_mirrorlink_*.cpp`. The USB network underneath is described in
[transport-mirrorlink.md](transport-mirrorlink.md).

> **Status: not yet tried in a car.** The code follows the specification and
> what [mirror-link-pi](https://github.com/rsyrnicki/mirror-link-pi) learned
> from a VW MIB2; it is tested against our own simulator, a scripted car in the
> unit tests and gtk-vnc's VNC client. Please report what your head unit does
> ([CONTRIBUTING.md](../CONTRIBUTING.md)).

## What to expect from a car

* **Parked only.** A head unit shows applications that are not certified for
  driving only while the car stands. Certification needs a device key and
  application certificates issued by the CCC, which has wound down; this
  library has none and does not pretend to (see [security.md](security.md#mirrorlink)).
  While driving, the car hides the picture and says why
  (`MirrorLinkSession::blocked()`).
* **Opt-in certified claim.** `Config::claimCertified` (off by default)
  reports the certified trust level and answers the car's certification
  queries "true"; a head unit that reads the self-reported state then shows
  the picture while driving. Nothing cryptographic is forged — see
  [security.md](security.md#the-opt-in-claimcertified-flag).
* **No audio.** MirrorLink's own audio (RTP) is not implemented. Phones use
  their Bluetooth link to the car for sound, as certified phones mostly did.
* **800 × 480**, uncompressed, at the rate the car asks for (a VW MIB2 managed
  about 20 pictures a second with mirror-link-pi).

## The sequence

```
car                                         phone (MirrorLinkSession)
 |  USB: MirrorLink command, CDC-NCM, DHCP    |   root helper, transport-mirrorlink.md
 |-- SSDP M-SEARCH (multicast) -------------->|
 |<------------- 200 OK, LOCATION ------------|   also NOTIFY ssdp:alive on its own
 |-- GET description, service descriptions -->|   Stage: Described
 |-- SetClientProfile ----------------------->|   headUnitIdentified(); ProfileSet
 |-- GetApplicationList --------------------->|   Listed
 |-- SUBSCRIBE /evt/TmApplicationServer ----->|
 |<------------- NOTIFY (SEQ 0) --------------|   every application id
 |-- LaunchApplication(0x2) ----------------->|   launchRequested(); Launched
 |<------------- AppURI VNC://ip:port --------|
 |<------------- NOTIFY AppStatusUpdate ------|   after the response
 |-- GetApplicationStatus ------------------->|
 |== TCP to the VNC server ===================|   Connected
 |   RFB 3.8 handshake, SetEncodings(-523)    |
 |<-- Server Display / Event Configuration ---|
 |--- Client Display / Event Configuration -->|
 |--- DeviceStatusRequest ------------------->|   drivingMode(), nightMode()
 |--- SetPixelFormat, FramebufferUpdateRequest|   ScreenStream::start()
 |<-- FramebufferUpdate: context + pixels ----|   Streaming
 |--- PointerEvent / KeyEvent / TouchEvent -->|   touch(), key(), navKey(), ...
```

This is not one connection: the car makes many short ones and may start again
from the description at any time (a MIB2 repeats the UPnP part every few
seconds until it is satisfied). The session therefore has no end of its own;
`stage()` says where the car is, `furthestStage()` how far it ever got.

## Discovery (SSDP)

The phone listens on UDP 1900, joins `239.255.255.250` on the car's interface
and

* answers `M-SEARCH` for `ssdp:all`, `upnp:rootdevice`, its `uuid:`, the device
  type `urn:schemas-upnp-org:device:TmServerDevice:1` and each service type
  (one answer per target; the `ST` mirrors the request),
* announces all of them with `NOTIFY ssdp:alive` at start, when the application
  calls `announce()` (do so when the car has taken its address) and every five
  minutes, and `ssdp:byebye` on shutdown.

Only searches from the car's /24 are answered: the socket hears every interface
(it cannot be bound to one address and still receive multicast), and a search
from the phone's WiFi should not learn that the phone is here.

## Description and services (UPnP over HTTP)

One request per connection, `CONNECTION: close`. Paths:

| Path | |
|---|---|
| `/description.xml` (also `/`) | root device: `TmServerDevice:1`, `URLBase`, the services |
| `/scpd/<service>.xml` | service descriptions |
| `/ctrl/<service>` | SOAP actions (POST) |
| `/evt/<service>` | SUBSCRIBE / UNSUBSCRIBE |
| `/icon/app.png` | the application icon, 128 × 128 PNG, 24 bit |

Head units build URLs by joining `URLBase` and the service URL, slashes and all
(`//ctrl/TmApplicationServer`): the request parser folds leading slashes.

The description carries `<X_mirrorLinkVersion>` (namespace
`urn:schemas-carconnectivity-org:ml-1-1`) only when the profile declares a
version; without it the car assumes MirrorLink 1.0, which needs no device
attestation. `<X_connectivity><bluetooth><bdAddr>` is added when
`Config::bluetoothAddress` is set. `<X_Signature>` is never there: it needs the
key that device attestation certifies.

### TmClientProfile

| Action | Answer |
|---|---|
| `GetMaxNumProfiles` | 1 |
| `SetClientProfile(ProfileID 0, ClientProfile)` | the profile, unchanged; logged as "the car is: …" |
| `GetClientProfile` | the profile set, or a default one |

Arguments that are XML documents travel entity-escaped **once**. The profile is
un-escaped once when read and escaped once when returned (mirror-link-pi lost
weeks to a double escape: the car got text back instead of its profile).

### TmApplicationServer

| Action | Answer |
|---|---|
| `GetApplicationList` | the list below |
| `LaunchApplication(AppID)` | `AppURI`; the application comes to the foreground; `AppStatusUpdate` event after the response |
| `TerminateApplication(AppID)` | `true`; status `Notrunning` |
| `GetApplicationStatus(AppID or *)` | `Foreground` / `Background` / `Notrunning` per id |
| `GetApplicationCertificateInfo`, `GetCertifiedApplicationsList`, `GetAppCertificationStatus` | empty / empty / `false`: nothing is certified. With `Config::claimCertified`: the advertised ids and `true` for the last two; `Config::appCertificate`, when set, answers the first as it is |
| `SetAllowedApplicationsList` | accepted and logged |

Application ids compare by value (`0x1` = `0x00000001`); a status is returned
under the spelling the car used, since a MIB2 launches `0x00000001` and then
asks about `0x1`. Unknown or malformed ids give UPnP error 810, unknown actions
401.

**Events (GENA).** `SUBSCRIBE` with `CALLBACK: <http://car:port/>` returns a
`SID`; a `SUBSCRIBE` with only the `SID` renews it. The first `NOTIFY` (SEQ 0)
lists every application id in `AppListUpdate` and `AppStatusUpdate`; later ones
list the ids whose status changed. Events of one subscription go out one at a
time in SEQ order, even when the car launches a few milliseconds after
subscribing. A car that subscribes again from the same address replaces its
earlier subscription (it never unsubscribes).

### The application list, and profiles

```
0x00000001  <name> VNC Server   VNC, appCategory 0xF0000001 (server)
0x00000002  the home screen     VNC, appCategory 0x00010001, trust 0x0080
0x00000005… RTP Server 99, RTP Server 98, RTP Client 99, RTP Client 98
0x00000009  Bluetooth Audio (BTA2DP), 0x0000000A Bluetooth Phone (BTHFP)   with a Bluetooth address
0x00000003  Device Attestation (DAP)                                       profiles that declare a version
```

`Config::apps` replaces the home screen with the application's own screens
(ids from `0x10`); launching one emits `launchRequested()` and sends the
previous one to the background.

What a head unit needs in this list is the least certain part, so it is a
`mirrorlink::Profile`:

| Profile | |
|---|---|
| `phone-like` (default) | No version (1.0), RTP entries, `allowedProfileIDs`, no namespace on `<appList>`, trust level on the server entry, TmNotificationServer announced. The shape mirror-link-pi found a VW MIB2 to accept, modelled on a certified Galaxy S6: with the VNC entry alone the car stopped after `GetApplicationList`. |
| `spec-1.0` | The specification read literally: VNC server and applications only. |
| `spec-1.1` | Declares MirrorLink 1.1 and lists the attestation server. |

An application can step through `Profile::all()` with `setProfile()` until a
head unit reaches `Connected`; the new profile takes effect when the car next
fetches the description.

The RTP entries are listed but **no audio is streamed**; launching one returns
an `RTP://` address nothing listens on.

### Device attestation (DAP)

A MirrorLink 1.1+ car launches the DAP entry, connects and sends an
`<attestationRequest>`. The phone answers result 1, "attestation not
available", in the lower of the two versions. The car then treats the phone as
uncertified.

## The screen (VNC)

RFB 3.8 (3.7 and 3.3 clients are served too), security type None only — the
specification allows nothing else, which is why the server listens **only on
the address of the link to the car**. Pixel formats ARGB 888 and RGB 565 as
the car chooses (`SetPixelFormat`; other true-colour formats are converted,
colour maps refused). Encoding Raw.

The server only ever answers `FramebufferUpdateRequest`:

* non-incremental: the whole requested area,
* incremental: sent when something changed, as one rectangle around all
  changes since the last update; until then the request stays open.

So the car sets the pace, and pictures it has no time for are merged, not
queued. `ScreenStream::start()` is called at the car's first request (its
pixel format is known by then) and `stop()` when it disconnects.

### Extension messages

All are `u8 128, u8 type, u16 length, payload` (big-endian); unknown types and
extra bytes are read and ignored.

| Type | Message | Handling |
|---|---|---|
| 0 | ByeBye | answered with ByeBye; the phone sends one itself on `closeScreen()` / `shutdown()` and closes after 5 s at the latest |
| 1 / 2 | Server / ClientDisplayConfiguration | sent at once when the car's `SetEncodings` has −523: version, no scaling, ARGB 888 + RGB 565. The car's answer (pixels, millimetres) is logged |
| 3 / 4 | Server / ClientEventConfiguration | knob 0 (shift x / y, push, rotate z), the device and multimedia keys below, pointer events with button 1, touch events when `Config::touchPoints > 1` |
| 5 / 6 | EventMapping(Request) | answered: the key maps to itself when handled, to 0 when not |
| 11 / 12 | DeviceStatus(Request) | the car's driving mode and night mode wishes are followed, reported back and emitted as `drivingMode()` / `nightMode()`; device lock "disabled", landscape |
| 16 | FramebufferBlockingNotification | `blocked(true, reason)`; `blocked(false)` when the car takes an update without repeating it |
| 20 | TouchEvent | `touchPoint()` per finger, `touch()` for the first; only when both sides agreed on touch events |
| 13 / 14, 18 | content attestation, audio blocking | not handled (logged once) |

**Context information** (pseudo encoding −524) leads the first update, every
non-incremental one and the first after it changed: application id, trust level
(twice), application category, content category. It tells the car what it is
showing, and the car decides from it what is allowed while driving.
`setContext()` changes it; launching an application sets it from the
application's entry. A request beyond the framebuffer is answered once with a
DesktopSize rectangle (−223) and no pixels.

### Input

`PointerEvent` button 1 becomes `touch(TouchDown / TouchMove / TouchUp)`. A
press whose release never comes is ended after 5 s, and when the car
disconnects.

`KeyEvent` key symbols are X11 for text and MirrorLink's own block
`0x3000 xxxx`:

| Key symbols | Signal |
|---|---|
| `0x300000nm` knob n: m = 0 right, 1 left, 2 up, 5 down, 8 push, E / F rotate | `navKey("right" … "select", "rotary-cw", "rotary-ccw")` |
| `0x300002xx` device keys: 00 / 01 call / end, 05 applications, 06 ok, 08 / 09 zoom, 0B forward, 0C back, 0D home, 0E search, 0F menu | `phoneAnswer()` / `phoneReject()`, `navKey(…)` |
| `0x300004xx` multimedia: play, pause, stop, forward, rewind, next, previous, mute, unmute | `mediaKey("play" … "unmute")` |
| Latin-1, `0x01000000 + Unicode`, BackSpace, Return | `textInput()` (never logged) |

`key(keysym, down)` reports every event as it came. A held key arrives as
repeated presses; only text and the rotary knob repeat as actions.

Which keys a head unit sends is its choice: a VW MIB2 Standard sends its
on-screen keyboard's text and nothing from its knob or hard keys, so a
projected UI needs its own Back and Home buttons.

## Not implemented

* Audio over RTP, the Common Data Bus (CDB), notifications (TmNotificationServer
  has no actions), WiFi (MirrorLink over an access point).
* Run-length (−525), H.264 and HSML encodings; server-side scaling (the
  framebuffer is `Config::framebufferSize` whatever the car's display is).
* Everything that needs a CCC-certified key: `X_Signature`, the signed
  application list, a passing device attestation, content attestation,
  application certificates.

## Reading a log

| Log shows | Usually means |
|---|---|
| `MirrorLink server on …` and nothing else | the car is not on the network: look at the helper's `usb:` / `dhcp:` lines |
| `dhcp: the car has address …` but no `is searching for` | the car does not look for MirrorLink (not enabled, or it wants the USB command answered), or a firewall drops UDP 1900 |
| `fetched the application list` again and again, never `launched` | the car does not like the list: try another profile |
| `launched …` but never `connected to the screen` | the same, or the car waits for an event: check for `could not send an event` |
| `the car hides the picture: …` | driving mode and an uncertified application; expected while moving |
| `stats: … the car is waiting for a change` | normal when the UI stands still |
