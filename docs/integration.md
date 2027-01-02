# Integration guide

How to build a phone-side Android Auto application on carfish-lib (MirrorLink:
[section 9](#9-mirrorlink)). Carfish
(the Sailfish OS app) is the reference user; its `src/controller.cpp` and
`src/media/carvideostream.cpp` show everything below in a real application.

## 1. Add the library

As a git submodule (recommended while the API is young):

```sh
git submodule add https://github.com/IvanVojtko/carfish-lib.git external/carfish-lib
```

```cmake
add_subdirectory(external/carfish-lib EXCLUDE_FROM_ALL)
target_link_libraries(myapp PRIVATE carfish::lib)
target_link_libraries(myhelper PRIVATE carfish::system)          # root helper, see dbus-helper.md
target_link_libraries(mytool PRIVATE carfish::headers)           # header-only bluetooth.h
```

As a subproject the library is built static (also under an RPM `%cmake`, which
turns `BUILD_SHARED_LIBS` on), installs nothing and builds no tests. Options:

| Option | Default (subproject) | |
|---|---|---|
| `CARFISHLIB_SYSTEM` | `ON` | build `carfish::system` (set `OFF` where you have no helper) |
| `CARFISHLIB_SHARED` | `OFF` | shared libraries |
| `CARFISHLIB_TESTS`, `CARFISHLIB_EXAMPLES`, `CARFISHLIB_INSTALL` | `OFF` | `ON` when built on its own |

Installed elsewhere, use `find_package(CarfishLib 0.1 REQUIRED)` and the same
`carfish::` targets.

On Sailfish OS add to the spec: `BuildRequires: pkgconfig(openssl)`,
`pkgconfig(protobuf-lite)`, `protobuf-compiler`, `pkgconfig(Qt5DBus)`,
`pkgconfig(Qt5Network)`, `pkgconfig(Qt5Gui)`.

**Build type.** Build with `NDEBUG` defined (`CMAKE_BUILD_TYPE` `Release` or
`RelWithDebInfo`); an RPM `%cmake` sets no build type, so set one in your
`CMakeLists.txt`. Without `NDEBUG`, protobuf 25 puts a debug hook in
thread-local storage of your executable. On phones with an Android graphics
driver (libhybris) that memory is also used by the Android libraries, and the
application can crash when the car opens its input channel. For the same reason
keep `thread_local` out of the executable: `readelf -lW <binary>` must show no
`TLS` segment.

## 2. Supply the video

The head unit shows only what the phone encodes. Implement
`carfish::VideoStream`:

```cpp
class MyVideo : public carfish::VideoStream
{
public:
    bool start(const carfish::VideoFormat &f, QString *error) override
    {
        // f.size: frame to encode (800x480 ... 1920x1080)
        // f.contentRect: the part the car shows; put your UI there, the rest is cropped
        // f.fps, f.density (dpi), f.bitrateKbps (suggested)
        return m_renderer.start(f.size, f.contentRect, f.fps, error)
            && m_encoder.start(f.size, f.fps, f.bitrateKbps, error);
    }
    void stop() override { m_encoder.stop(); m_renderer.stop(); }
    void requestKeyFrame() override { m_encoder.forceIdr(); }
    // The car has no room for another frame: render nothing new until false.
    void setHeadUnitBusy(bool busy) override { m_renderer.setPaused(busy); }
    // from the encoder:
    //   emit codecConfig(spsPps);                  once, SPS+PPS, Annex-B
    //   emit frame(accessUnit, timestampUs, isIdr); every access unit, Annex-B
};
```

Requirements: H.264 **Constrained Baseline**, Annex-B with start codes, SPS and
PPS sent once through `codecConfig()` before the first frame. While the car
holds all the unacknowledged frames it takes, the session calls
`setHeadUnitBusy(true)`; frames still coming out of the encoder wait in order
for its acks. A stream that keeps encoding anyway fills that queue, and past 8
frames the session drops them, calls `requestKeyFrame()` and discards non-IDR
frames until one arrives. Head units
accept fewer frames than announced; Carfish renders 30 fps even when 60 is
offered. On a phone, the projected UI is typically a separate scene rendered
offscreen (Carfish: `QQuickRenderControl` → openh264), because the compositor
does not allow screen capture.

## 3. Supply the audio (optional)

Implement `carfish::AudioStream` to send media audio: signed 16-bit
little-endian interleaved PCM at the rate and channel count passed to
`start()` (normally 48 kHz stereo), in chunks of about 2048 frames, through
`pcm()`. Pass `nullptr` instead to open no media audio channel. The session
starts the stream when the car grants audio focus and stops it on loss. Between
asking for focus and the answer (0 to 2 s) it calls `prepare()`, which a stream
may use to get going and to silence the music on the phone. Start with audio
that runs on: a gap right after the first chunks is a loud pop in the car. Carfish
captures a PulseAudio monitor of a dedicated sink that the players are moved to
(`src/media/audiosource.cpp`).

**Navigation voice.** A second `AudioStream` for the car's guidance channel,
set before `start()`:

```cpp
session->setGuidanceStream(new MyNavVoice);   // owned by the session
```

It is started with the guidance channel's format (usually 16 kHz mono) and
runs for the whole session: keep emitting PCM (silence between prompts is
fine, so is nothing). The library does the rest: on sound it asks the car to
duck its own audio, holds up to 1 s until the car agrees, streams the prompt,
and 3 s after the last sound closes the channel and gives focus back. Your music
is not stopped for a prompt: the session lowers it (`Config::guidanceDuckGain`)
while the voice speaks. Only a stream that emits AAC has to do that itself, in
`setGain()`, with `PcmGain` before its encoder.

Capture the voice from a sink of its own (e.g. a PulseAudio sink your
navigation app's stream is moved to), not from the media sink.

Not every car has a guidance channel, or lets us use it. `guidanceChannelKnown(bool)`
(or `hasGuidanceChannel()` afterwards) says which: when it is `false`, route the
navigation voice into the media capture instead (for PulseAudio, a loopback
from the voice sink into the media sink), or the car never hears it.

## 4. Create the session

```cpp
carfish::Session::Config cfg;
cfg.certPath = certPath;              // PEM: leaf + chain
cfg.keyPath = keyPath;                // PEM private key
cfg.label = "MyApp";                  // shown by head units >= 1.6
cfg.deviceName = "My OS";
cfg.manufacturerModel = "Vendor Model";   // older head units (< 1.6); "" = /etc/hw-release
cfg.icon = QImage(":/icon.png");          // older head units; sent as 32/64/128 px PNG
cfg.bluetoothAddress = "";            // "" = BlueZ's adapter address; bluetoothPairing = false to skip
cfg.handshakeTimeoutMs = 15000;       // give up on a head unit that goes quiet mid-handshake; 0 = never

auto *session = new carfish::Session(transport, cfg, new MyVideo, new MyAudio, this);
session->setBatteryCapacityKwh(settings.batteryKwh);   // EV cluster forecast, optional
session->start();
```

Check the credentials first with `carfish::inspectCredentials()`: its
`summary()` explains in one line what is wrong (missing, unparsable, key does
not match, expired, not Google-rooted) instead of a raw TLS error later.

Without a certificate from the user, let `carfish::IdentityStore` make and
manage one (see [security.md](security.md#falling-back-between-identities)):

```cpp
auto *ids = new carfish::IdentityStore(
    QStandardPaths::writableLocation(QStandardPaths::AppDataLocation), this);
ids->load("My phone");                       // generates dir/identity/ on first use
// ids->import(p12Path, QString(), password); // a pair the user's head unit accepts
cfg.certPath = ids->currentCertPath();
cfg.keyPath = ids->currentKeyPath();
// after creating the session:
connect(session, &carfish::Session::certificateRefused, ids, &carfish::IdentityStore::refused);
// and once session->reachedCar(): ids->worked();
```

## 5. React to the car

| Signal | Meaning | Typical handling |
|---|---|---|
| `stateChanged(text)`, `logMessage(line)` | progress | status line, durable log |
| `finished(reason)` | the session is over | `deleteLater()`; reconnect if `reachedCar()` |
| `certificateRefused()` | the head unit refused the phone certificate (just before `finished`) | `IdentityStore::refused()`, reconnect with the other identity |
| `touch(action, pos)` | touch in video-frame pixels (already mapped, inside `contentRect`) | inject into the projected UI |
| `nightMode(bool)` | the car's light sensor | switch the UI theme |
| `drivingStatus(int)` | driving restrictions bitmask, 0 = none | limit UI while moving |
| `mediaKey(action)` | `play`, `pause`, `play-pause`, `stop`, `next`, `prev`, `ff`, `rew` (`-long` suffix for long presses) | drive your media player (MPRIS) |
| `navKey(action)` | `back`, `home`, `menu`, `up`, `down`, `left`, `right`, `select`, `rotary` | UI focus navigation |
| `voiceRequested(bool)` | the voice button toggled the car microphone (always `true` with `Config::voiceKeyOpensMicrophone` off, which leaves the microphone closed) | start/stop a voice assistant |
| `microphoneStarted(rate, ch)`, `microphoneData(pcm)`, `microphoneStopped()` | the car's microphone | record / recognise; a voice assistant opens and closes it itself with `setMicrophone()` |
| `phoneChannelReady()` | the car can show calls | push the current call with `updateCall()` |
| `phoneAnswer()`, `phoneReject()` | call screen taps, CALL / ENDCALL buttons | drive telephony |
| `energySource(electric, combustion)` | what the car runs on, once per session: both for a plug-in hybrid, neither when it does not say | chargers or petrol stations |
| `carSpeed(metresPerSecond)` | the car's own speed, from cars that offer it; many times a second on some | position estimate without GPS |
| `carLocation(CarLocation)` | the car's own position (latitude, longitude; accuracy, speed, bearing or -1), from cars that offer it | use it instead of the phone's GPS. Check it first: nothing says how old it is |
| `energyStatus(pct, rangeKm, electric, low)` | the car's fuel / battery level | battery-at-arrival estimate |
| `bluetoothPairingResponse(ok, alreadyPaired, carAddress)`, `bluetoothAuthenticationData(data)` | the car's answer to the phone's Bluetooth pairing request, the passkey it shows | `BluetoothPairer::attach()` |
| `guidanceChannelKnown(bool)` | whether the navigation voice has a working channel of its own | if not, mix the voice into media audio |

Connect them with the session (or an object it owns) as the context, so they go
away with it.

## 6. Tell the car things

```cpp
session->updateCall(carfish::Session::CallIncoming, number, name);   // CallInactive clears
session->updateMediaStatus(carfish::Session::PlaybackPlaying, "Spotify", positionSec);
session->updateMediaMetadata(title, artist, album, coverPng /* <= 256x256 PNG */, durationSec);

carfish::NavigationUpdate nav;
nav.active = true;
nav.stepMeters = 350;
nav.remainingMeters = 12400;
nav.remainingSeconds = 960;
nav.eta = "15:42";
nav.destination = "Example Street 1";
nav.instruction = "Turn right onto Main Street";
carfish::NavigationUpdate::Step step;
step.type = carfish::NavTurnNormalRight;
step.road = "Main Street";
step.text = nav.instruction;
nav.steps << step;
session->updateNavigation(nav);       // call on every change; active = false clears the cluster
```

All of these are cached and replayed when the corresponding channel opens, and
are no-ops on cars without the service. The session rate-limits navigation to
the interval the car asks for and picks the message set the car understands.

### Bluetooth pairing

The car may ask to pair (or to connect) its Bluetooth over AAP. `BluetoothPairer`
does the phone's side through BlueZ: it connects to a car that knows the phone,
otherwise discovers and pairs with it, confirming the passkey the car shows.

```cpp
auto *pairer = new carfish::BluetoothPairer(this);   // keep one for the app's lifetime
connect(pairer, &carfish::BluetoothPairer::log, this, &App::log);
// for each session:
pairer->attach(session);                             // reset when the session finishes
```

It registers an `org.bluez.Agent1` (KeyboardDisplay) at
`/org/carfish/bluetoothagent` and answers only for the car's device. **On
Sailfish OS** BlueZ lets only the `privileged` group register an agent and pair
(`DBusAuthorizedGroups` in `/etc/bluetooth/jolla.conf`). Start the process that
owns the pairer through `invoker` (e.g. `ExecStart=/usr/bin/invoker -o
--type=generic /usr/bin/your-app`) and list the binary in a mapplauncherd
privileges file (`/usr/share/mapplauncherd/privileges.d/your-app`, one line
`/usr/bin/your-app,`), as Autosail does. Otherwise pairing logs "BlueZ refused
the pairing agent" and the user pairs in the car's menu instead.

## 7. Get a transport

**Wireless** (BlueZ + connman + the root helper):

```cpp
auto *wireless = new carfish::WirelessSetup(this);           // optional: helper service name
wireless->setIdentity({"My Phone", "serial-123", stableUuid}); // keep stable: the car remembers the phone by it
wireless->setTarget(devicePath);                             // optional: one paired car only
connect(wireless, &carfish::WirelessSetup::readyForProjection, this, [this](const QString &host, quint16 port) {
    startSession(carfish::TcpTransport::client(host, port, this));
});
connect(wireless, &carfish::WirelessSetup::log, this, &App::log);
QString error;
if (!wireless->start(&error)) { /* BlueZ unavailable */ }
// after a session ends: wireless->retrySoon();
```

**USB** (configfs + FunctionFS + the root helper):

```cpp
auto *usb = new carfish::UsbGadgetClient(this);
connect(usb, &carfish::UsbGadgetClient::ready, this, [this](const QString &ffsDir) {
    startSession(new carfish::UsbFfsTransport(ffsDir, this));
});
connect(usb, &carfish::UsbGadgetClient::failed, this, &App::usbFailed);
usb->start();          // waits for the car; usb->stop() ends the session
```

A car that has the phone on its USB and does not ask for Android Auto gets the
accessory all the same, once per `start()`: `unasked(ffsDir)` instead of
`ready`. Start a session on it as above, call `usb->carAnswered()` when the
transport's first `dataReceived` comes, and drop the session on `retracted()`
(the helper took the accessory away after 8 s of silence and goes on waiting).
A client that ignores `unasked` loses nothing but that try. Why:
[transport-usb.md](transport-usb.md#a-car-that-stops-asking).

**Test server:** `carfish::TcpTransport::server(5277, this)`.

## 8. Ship the root helper

USB (Android Auto and MirrorLink) and wireless need a small privileged service
built on `carfish::system`; see
[dbus-helper.md](dbus-helper.md) for the code (about 30 lines), the D-Bus policy,
the systemd unit and the udev rule.

## 9. MirrorLink

MirrorLink is a separate protocol with its own session class; nothing from
sections 2 to 7 applies to it, and there are no certificates to manage. See
[mirrorlink.md](mirrorlink.md) for what the car does and
[transport-mirrorlink.md](transport-mirrorlink.md) for the USB network. It has
not been tried in a car yet.

**The picture** is plain images, not video. Implement `carfish::ScreenStream`:

```cpp
class MyScreen : public carfish::ScreenStream
{
public:
    bool start(const carfish::ScreenFormat &f, QString *error) override
    {
        // f.size: render exactly this (800x480 unless you configured otherwise)
        // f.imageFormat: QImage::Format_RGB16 or Format_RGB32, whichever the car's
        //                pixel format copies fastest from; other formats are converted
        return m_renderer.start(f.size, f.imageFormat, error);
    }
    void stop() override { m_renderer.stop(); }
    // from the renderer, whenever the UI changed:
    //   emit frame(image, changedRect);      a null rectangle = everything
};
```

Emit a frame when something changed, not on a timer: the session keeps the last
image, sends the car what it asks for and merges what the car has no time for.
The stream is started when the car connects to the screen and stopped when it
leaves, possibly several times in one session. The session keeps a reference to
the image you emit (`QImage` is shared, so painting on your copy afterwards is
safe).

**The session** lives on the address the root helper reports:

```cpp
auto *usb = new carfish::MirrorLinkGadgetClient(this);           // optional: helper service name
connect(usb, &carfish::MirrorLinkGadgetClient::ready, this, [this](const QString &interface, const QString &address) {
    carfish::MirrorLinkSession::Config cfg;
    cfg.interface = interface;
    cfg.address = address;
    cfg.friendlyName = "My Phone";        // the car's application list shows it
    cfg.manufacturer = "Vendor";
    cfg.modelName = "Model";
    cfg.uuid = stableUuid;                // keep stable: the car remembers the phone by it
    cfg.icon = QImage(":/icon.png");
    m_session = new carfish::MirrorLinkSession(cfg, new MyScreen, this);
    connect(m_session, &carfish::MirrorLinkSession::touch, myUi, &MyUi::touch);
    QString error;
    if (!m_session->start(&error)) { /* address not usable, ports taken */ }
});
connect(usb, &carfish::MirrorLinkGadgetClient::carAddress, this, [this] { if (m_session) m_session->announce(); });
connect(usb, &carfish::MirrorLinkGadgetClient::failed, this, &App::usbFailed);
usb->start();
// when the cable goes or the user leaves:  m_session->shutdown(); usb->stop();
```

| Signal | Meaning | Typical handling |
|---|---|---|
| `stateChanged(text)`, `logMessage(line)`, `stageChanged(stage)` | progress; `stage()` is where the car is, `furthestStage()` how far it ever got | status line, durable log |
| `headUnitIdentified(manufacturer, model)` | the car's client profile | show / remember the car |
| `launchRequested(appId)`, `terminateRequested(appId)` | the car's user picked one of `Config::apps` | show that screen |
| `screenConnected()`, `screenDisconnected(reason)` | the car's VNC connection | |
| `touch(action, pos)` | touch in framebuffer pixels, same shape as `Session::touch` | inject into the projected UI |
| `touchPoint(id, action, pos, pressure)` | every finger, with `Config::touchPoints > 1` | multi-touch gestures |
| `navKey(action)`, `mediaKey(action)`, `phoneAnswer()`, `phoneReject()`, `textInput(text)`, `key(keysym, down)` | the car's knob, keys and keyboard ([mirrorlink.md](mirrorlink.md#input)) | focus navigation, MPRIS, telephony, text fields |
| `nightMode(bool)`, `drivingMode(restricted)` | the car's wishes | theme; simplify the UI while moving |
| `blocked(blocked, reason)` | the car hides / shows the picture | tell the user why (usually: driving, not certified) |

There is no `finished()`: the car makes many connections and may run its whole
sequence again at any time. `reachedCar()` is true once a picture was sent.

**Several screens.** List them in `Config::apps` (ids from
`mirrorlink::kAppFirstCustom`, a name and a category each); the car shows them
as applications. `setForegroundApp()` tells the car when the phone itself
switches, and `setContext()` says what the picture shows when it is not simply
the application in front (the car decides from it what it may show).

**If a head unit does not get to `Connected`**, try the other
`mirrorlink::Profile`s with `setProfile()` and report which one worked
([mirrorlink.md](mirrorlink.md#the-application-list-and-profiles)).

**Design for the car.** Head units differ in what they send: a VW MIB2 Standard
sends touches and its on-screen keyboard, but no knob or hard keys, so the UI
needs its own Back and Home buttons. Audio is not carried: keep using the
phone's Bluetooth link to the car.

**Android Auto and MirrorLink in one application.** The phone's USB can be one
or the other at a time (`UsbGadgetClient` or `MirrorLinkGadgetClient`); the
second to start fails with "the phone's USB is in use for …".

