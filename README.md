# carfish-lib

The phone side of **Android Auto** for Linux phones, as a Qt library: the
Android Auto Protocol (AAP), its TLS layer, and both ways of reaching the car —
**USB** (Android Open Accessory over a FunctionFS gadget) and **wireless**
(Bluetooth RFCOMM bootstrap, then WiFi + TCP).

It was split out of [Carfish](https://github.com/IvanVojtko/carfish), the
Android Auto app for Sailfish OS, so that other projects can share the protocol
work instead of each reverse-engineering the same head units. The library does
the protocol; the application does the rendering, encoding and audio, which are
specific to each platform.

> Status: **works in real cars** over USB and wireless — confirmed on a Ford
> SYNC 4 (wireless) and a Hyundai Mobis unit (USB, and wireless through a
> dongle); see [docs/head-units.md](docs/head-units.md) for other cars. The API
> is young and may still change before 1.0 — see the [milestones](https://github.com/IvanVojtko/carfish-lib/milestones).

## What it covers

| Area | Status |
|---|---|
| AAP framing, fragmentation, per-fragment TLS 1.2 (phone = TLS server) | ✅ |
| Version exchange incl. the older-head-unit (< 1.6) handshake | ✅ |
| Service discovery, channel setup | ✅ |
| Video sink: H.264 setup / focus / ACK flow control, ackless HUs | ✅ (encoder is yours) |
| Media audio sink, gated on audio focus | ✅ (capture is yours) |
| Touch (with the F-Auto touch-mapping rules), keys, rotary / relative events | ✅ |
| Sensors: night mode, driving status, fuel / EV battery + range | ✅ |
| Car microphone (opened by the voice button) | ✅ |
| Instrument-cluster turn-by-turn (modern + legacy messages, lanes, EV forecast) | ✅ |
| Phone status (in-AA call screen, answer / reject) | ✅ |
| Media playback status (now playing on the car's own screens) | ✅ |
| Bluetooth pairing request + BlueZ pairing agent (`BluetoothPairer`) | 🟡 request car-verified (Honda); pairing through the agent awaits a car test |
| USB: AOA start detection + FunctionFS accessory gadget (root helper) | ✅ |
| Wireless: WPP over BlueZ RFCOMM, WiFi join + routing via connman (root helper) | ✅ |
| Guidance / system audio, H.265, multi-touch, WPP-over-TCP reconnect | ❌ planned |

## Layout

```
include/carfish/        public headers (namespace carfish)
  session.h             one Android Auto session (the protocol state machine)
  streams.h             VideoStream / AudioStream: what the application supplies
  navigation.h          NavigationUpdate: turn-by-turn for the cluster
  transport.h           Transport base; tcptransport.h, usbffstransport.h
  wirelesssetup.h       wireless bootstrap (WPP) -> host:port for TcpTransport
  usbgadgetclient.h     asks the root helper for a USB accessory gadget
  framer.h, cryptor.h   AAP frames and TLS (also usable on their own)
  bluetooth.h           header-only Android Auto UUID / car-class / pairing helpers
  bluetoothpairer.h     answers the car's Bluetooth pairing request through BlueZ
  credentials.h         checks, generates and imports the phone's TLS certificate + key
  identitystore.h       generated + imported identities, fallback after a refusal
  system/               root side: usbgadget.h (configfs/FunctionFS), wifihelper.h (connman)
proto/                  aap.proto, wireless.proto (protobuf-lite)
src/                    implementation
tools/                  fake_hu.py, hu_sim.py (head-unit simulators), usb-aoa-probe.sh
tests/                  unit tests (QtTest)
examples/minimal-phone/ the smallest working phone side
docs/                   technical documentation
```

Two libraries are built:

* `carfish::lib` — everything the (unprivileged) application needs.
* `carfish::system` — the root-side helpers: switching the USB gadget into
  accessory mode and joining the car's WiFi / fixing routing through connman.
  You run these inside a small privileged service (see
  [docs/dbus-helper.md](docs/dbus-helper.md)).

## Quick start

Requirements: CMake ≥ 3.16, a C++17 compiler, Qt 5.6+ (Core, Network, DBus,
Gui), OpenSSL, protobuf-lite and `protoc`. On Sailfish OS these come from the
SDK target (`openssl-devel`, `protobuf-devel`, `protobuf-compiler`).

```sh
cmake -S . -B build && cmake --build build -j
ctest --test-dir build                 # unit tests
```

Use it from your application as a git submodule:

```cmake
add_subdirectory(external/carfish-lib EXCLUDE_FROM_ALL)
target_link_libraries(myapp PRIVATE carfish::lib)
# and for your root helper:  target_link_libraries(myhelper PRIVATE carfish::system)
```

or install it and use `find_package(CarfishLib 0.1 REQUIRED)`.

A session in a few lines (see
[examples/minimal-phone](examples/minimal-phone/main.cpp) and
[docs/integration.md](docs/integration.md)):

```cpp
carfish::Session::Config cfg;
cfg.certPath = "phone-cert.pem";
cfg.keyPath = "phone-key.pem";
auto *transport = carfish::TcpTransport::server(5277, this);   // or UsbFfsTransport / TcpTransport::client
auto *session = new carfish::Session(transport, cfg, new MyVideoStream, new MyAudioStream, this);
connect(session, &carfish::Session::touch, myUi, &MyUi::touch);
session->start();
```

Try it without a car: `python3 tools/fake_hu.py` plays a head unit over TCP.

## Documentation

Start at [docs/README.md](docs/README.md):
[architecture](docs/architecture.md) ·
[integration guide](docs/integration.md) ·
[AAP framing](docs/aap-framing.md) ·
[AAP session](docs/aap-session.md) ·
[AAP services](docs/aap-services.md) ·
[USB transport](docs/transport-usb.md) ·
[wireless transport](docs/transport-wireless.md) ·
[security & certificates](docs/security.md) ·
[root helper D-Bus API](docs/dbus-helper.md) ·
[head-unit notes](docs/head-units.md) ·
[testing](docs/testing.md)

## Certificates

Certified head units only accept a phone whose TLS certificate chains to
Google's "Google Automotive Link" root. **This project never ships, extracts or
embeds Google key material**; the application loads a certificate and key the
user supplies. Open head units (OpenAuto / aasdk, Crankshaft, the simulators in
`tools/`) accept a self-signed certificate, which `carfish::generateSelfSigned()`
makes. `carfish::importCredentials()` takes a user's PKCS#12 or (encrypted) PEM
pair, and `carfish::IdentityStore` keeps both and switches to the other one when
a head unit refuses a certificate (`Session::certificateRefused()`). See
[docs/security.md](docs/security.md).

## Contributing

Car reports are the most valuable contribution — see
[CONTRIBUTING.md](CONTRIBUTING.md) and the head-unit report issue template.
Planned work is tracked in the [milestones](https://github.com/IvanVojtko/carfish-lib/milestones) and [issues](https://github.com/IvanVojtko/carfish-lib/issues).

## Credits

Protocol knowledge comes from analysing the Android Auto app and from these
projects: [F-Auto / AARE](https://github.com/malashhab/F-Auto) (phone side,
Kotlin), [cargadgetd](https://github.com/mrcyjanek/cargadgetd) (FunctionFS
accessory gadget), [aasdk](https://github.com/f1xpl/aasdk) /
[OpenAuto](https://github.com/f1xpl/openauto) (head-unit side).

## License

GPL-3.0, as Carfish, which this code comes from. A `LICENSE` file and the
question of LGPL for easier reuse are tracked in issues [#8](https://github.com/IvanVojtko/carfish-lib/issues/8) and [#10](https://github.com/IvanVojtko/carfish-lib/issues/10).
