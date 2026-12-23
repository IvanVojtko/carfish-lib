# carfish-lib

The phone side of **Android Auto** for Linux phones, as a Qt library: the
Android Auto Protocol (AAP), its TLS layer, and both ways of reaching the car —
**USB** (Android Open Accessory over a FunctionFS gadget) and **wireless**
(Bluetooth RFCOMM bootstrap, then WiFi + TCP). For head units that speak
**MirrorLink** instead, it also has the phone side of that protocol over USB
(new, not yet tried in a car).

It was split out of [Carfish](https://github.com/IvanVojtko/carfish), the
Android Auto app for Sailfish OS, so that other projects can share the protocol
work instead of each reverse-engineering the same head units. The library does
the protocol; the application does the rendering, encoding and audio, which are
specific to each platform.

> Status: **works in real cars** over USB and wireless — confirmed on a Ford
> SYNC 4 (wireless) and a Hyundai Mobis unit (USB, and wireless through a
> dongle); see [docs/head-units.md](docs/head-units.md) for other cars. The API
> is young and may still change before 1.0 — see the [milestones](https://github.com/IvanVojtko/carfish-lib/milestones).
> **MirrorLink** is implemented from the public specification and tested
> against simulators only; see [docs/mirrorlink.md](docs/mirrorlink.md).

## What it covers

| Area | Status |
|---|---|
| AAP framing, fragmentation, per-fragment TLS 1.2 (phone = TLS server) | ✅ |
| Version exchange incl. the older-head-unit (< 1.6) handshake | ✅ |
| Service discovery, channel setup | ✅ |
| Video sink: H.264 setup / focus / ACK flow control, ackless HUs | ✅ (encoder is yours) |
| Media audio sink, gated on audio focus | ✅ (capture is yours) |
| Navigation voice on the guidance sink: silence gate, ducking focus | ✅ (capture is yours) |
| Touch (with the F-Auto touch-mapping rules), keys, rotary / relative events | ✅ |
| Sensors: night mode, driving status, fuel / EV battery + range | ✅ |
| Car microphone (opened by the voice button) | ✅ |
| Instrument-cluster turn-by-turn (modern + legacy messages, lanes, EV forecast) | ✅ |
| Phone status (in-AA call screen, answer / reject) | ✅ |
| Media playback status (now playing on the car's own screens) | ✅ |
| Bluetooth pairing request + BlueZ pairing agent (`BluetoothPairer`) | 🟡 request car-verified (Honda); pairing through the agent awaits a car test |
| USB: AOA start detection + FunctionFS accessory gadget (root helper) | ✅ |
| Wireless: WPP over BlueZ RFCOMM, WiFi join + routing via connman (root helper) | ✅ |
| System audio, H.265, multi-touch, WPP-over-TCP reconnect | ❌ planned |

MirrorLink (the phone is the "MirrorLink Server"):

| Area | Status |
|---|---|
| Discovery and control: SSDP, UPnP description, TmApplicationServer / TmClientProfile actions, events | 🟡 simulators only, awaits a car test |
| Screen: VNC (RFB 3.8) with the MirrorLink extension messages, context information, ARGB 888 / RGB 565 | 🟡 (rendering is yours: plain images) |
| Touch, multi-touch, knob / device / multimedia keys, the car's keyboard, night and driving mode | 🟡 |
| USB: CDC-NCM network gadget, MirrorLink USB command, DHCP server (root helper) | 🟡 network part tested over veth; gadget switch not yet run on a phone |
| Shown while driving (needs CCC certification, which this project has none of) | ❌ by design: parked only |
| Audio over RTP, run-length / H.264 encodings, framebuffer scaling, MirrorLink over WiFi | ❌ not implemented |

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
  mirrorlinksession.h   one MirrorLink server on the link to the car (UPnP + VNC)
  mirrorlinkvnc.h, mirrorlinkupnp.h   MirrorLink wire formats (also usable on their own)
  mirrorlinkgadgetclient.h   asks the root helper for the MirrorLink USB network
  system/               root side: usbgadget.h (configfs/FunctionFS), wifihelper.h (connman),
                        mirrorlinkgadget.h + dhcp.h (CDC-NCM network, DHCP server)
proto/                  aap.proto, wireless.proto (protobuf-lite)
src/                    implementation
tools/                  fake_hu.py, hu_sim.py (head-unit simulators), usb-aoa-probe.sh,
                        fake_ml_hu.py + mirrorlink-netns-test.sh (MirrorLink)
tests/                  unit tests (QtTest)
examples/minimal-phone/ the smallest working phone side
examples/minimal-mirrorlink/   the same for MirrorLink
docs/                   technical documentation
```

Two libraries are built:

* `carfish::lib` — everything the (unprivileged) application needs.
* `carfish::system` — the root-side helpers: switching the USB gadget into
  accessory mode (or into MirrorLink's network adapter, with its DHCP server)
  and joining the car's WiFi / fixing routing through connman.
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

MirrorLink has its own session class and takes plain images instead of video
(see [examples/minimal-mirrorlink](examples/minimal-mirrorlink/main.cpp) and
[docs/integration.md](docs/integration.md#9-mirrorlink)):

```cpp
carfish::MirrorLinkSession::Config cfg;
cfg.address = address;            // from MirrorLinkGadgetClient::ready(interface, address)
cfg.interface = interface;
cfg.friendlyName = "My Phone";
auto *session = new carfish::MirrorLinkSession(cfg, new MyScreenStream, this);
connect(session, &carfish::MirrorLinkSession::touch, myUi, &MyUi::touch);
session->start();
```

Without a car: `build/examples/minimal-mirrorlink/carfish-minimal-mirrorlink`
and `python3 tools/fake_ml_hu.py --url http://127.0.0.1:8080/description.xml`.

## Documentation

Start at [docs/README.md](docs/README.md):
[architecture](docs/architecture.md) ·
[integration guide](docs/integration.md) ·
[AAP framing](docs/aap-framing.md) ·
[AAP session](docs/aap-session.md) ·
[AAP services](docs/aap-services.md) ·
[USB transport](docs/transport-usb.md) ·
[wireless transport](docs/transport-wireless.md) ·
[MirrorLink](docs/mirrorlink.md) ·
[MirrorLink transport](docs/transport-mirrorlink.md) ·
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

MirrorLink's counterpart is certification by the Car Connectivity Consortium:
a head unit shows an uncertified phone only while parked. The project ships no
CCC key or certificate either, answers device attestation with "not available"
and does not work around the car's driving lock
([docs/security.md](docs/security.md#mirrorlink)). "MirrorLink" is a trademark
of the CCC, used here only to say what the code talks to; this library is not
MirrorLink-certified.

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
MirrorLink follows the public specification (ETSI TS 103 544) and the field
work of [mirror-link-pi](https://github.com/rsyrnicki/mirror-link-pi) (GPL-3.0),
which found out what a real head unit needs beyond the specification.

## License

GPL-3.0, as Carfish, which this code comes from. A `LICENSE` file and the
question of LGPL for easier reuse are tracked in issues [#8](https://github.com/IvanVojtko/carfish-lib/issues/8) and [#10](https://github.com/IvanVojtko/carfish-lib/issues/10).
