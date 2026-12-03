# Integration guide

How to build a phone-side Android Auto application on carfish-lib. Carfish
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
    // from the encoder:
    //   emit codecConfig(spsPps);                  once, SPS+PPS, Annex-B
    //   emit frame(accessUnit, timestampUs, isIdr); every access unit, Annex-B
};
```

Requirements: H.264 **Constrained Baseline**, Annex-B with start codes, SPS and
PPS sent once through `codecConfig()` before the first frame. After the session
drops frames (the car is behind on acknowledgements) it calls
`requestKeyFrame()` and discards non-IDR frames until one arrives. Head units
accept fewer frames than announced; Carfish renders 30 fps even when 60 is
offered. On a phone, the projected UI is typically a separate scene rendered
offscreen (Carfish: `QQuickRenderControl` → openh264), because the compositor
does not allow screen capture.

## 3. Supply the audio (optional)

Implement `carfish::AudioStream` to send media audio: signed 16-bit
little-endian interleaved PCM at the rate and channel count passed to
`start()` (normally 48 kHz stereo), in chunks of about 2048 frames, through
`pcm()`. Pass `nullptr` instead to open no media audio channel. The session
starts the stream when the car grants audio focus and stops it on loss. Carfish
captures a PulseAudio monitor of a dedicated sink that the players are moved to
(`src/media/audiosource.cpp`).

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
| `voiceRequested(bool)` | the voice button toggled the car microphone | start/stop a voice assistant |
| `microphoneStarted(rate, ch)`, `microphoneData(pcm)`, `microphoneStopped()` | the car's microphone | record / recognise |
| `phoneChannelReady()` | the car can show calls | push the current call with `updateCall()` |
| `phoneAnswer()`, `phoneReject()` | call screen taps, CALL / ENDCALL buttons | drive telephony |
| `energyStatus(pct, rangeKm, electric, low)` | the car's fuel / battery level | battery-at-arrival estimate |
| `bluetoothPairingResponse(ok, alreadyPaired, carAddress)`, `bluetoothAuthenticationData(data)` | the car's answer to the phone's Bluetooth pairing request, the passkey it shows | `BluetoothPairer::attach()` |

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
usb->start();          // waits for the car; usb->stop() restores the normal USB mode
```

**Test server:** `carfish::TcpTransport::server(5277, this)`.

## 8. Ship the root helper

USB and wireless need a small privileged service built on `carfish::system`; see
[dbus-helper.md](dbus-helper.md) for the code (about 30 lines), the D-Bus policy,
the systemd unit and the udev rule.
