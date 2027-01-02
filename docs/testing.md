# Testing

## Unit tests

```sh
cmake -S . -B build && cmake --build build -j && ctest --test-dir build --output-on-failure
```

`tests/test_framer.cpp` covers the framing rules head units depend on: round
trips, fragmentation with the 16128-byte limit, the plaintext `total_len`,
per-fragment encryption overhead, no 512-multiple frames, control messages kept
whole, interleaved channels, byte-by-byte feeding and fatal decryption errors.
`tests/test_bluetooth.cpp` covers the pairing helpers (address and passkey
text, method choice, next step). `tests/test_session_bluetooth.cpp` runs a
`Session` against `tests/scriptedheadunit.h`, a scripted head unit over an
in-memory transport (TLS with a throwaway `openssl req` certificate; skipped
without `openssl`), for the Bluetooth channel's message flow. Reuse it for other
session tests.

`tests/test_session_microphone.cpp` covers the voice button and the car's
microphone (opened only when wanted, closed again after the limit), and
`tests/test_tcptransport.cpp` a head unit that stops answering without closing
its connection, against one that is merely quiet.

`tests/test_usbffstransport.cpp` runs the USB transport on named pipes instead of
FunctionFS endpoints: what was written before `stop()` reaches the car, and a
car that stopped reading does not hold `stop()` up.

`tests/test_usbgadget.cpp` runs the root helper's wired bring-up (`UsbGadget`)
on a directory of plain files in place of configfs, sysfs, the accessory driver
and usb-moded (`gadgetutil::setTestRoot`), with a thread that plays the car:
the order of things for a car that asks, one that never does, one that asked
before anybody waited, and the phone staying the accessory until the cable is
out. Its long waits are cut to a twentieth. It does not touch a kernel; what a
real controller and a real head unit do is only seen in a car.

`tests/test_credentials.cpp` covers phone identities: a generated certificate
passes `inspectCredentials()` (v3, RSA-2048, 30 years, key `0600`), PKCS#12 and
encrypted-PEM imports round trip (and fail with a wrong password or a
mismatched key), and `IdentityStore` falls back between the imported and the
generated identity and remembers the one that worked.

MirrorLink: `tests/test_mirrorlink_vnc.cpp` (pixel formats and Raw encoding,
every extension message byte for byte against the tables of the specification,
the key mapping), `tests/test_mirrorlink_upnp.cpp` (description, service
descriptions, application list per profile, SOAP with the escaping a VW MIB2
uses, SSDP, events, the HTTP parser) and `tests/test_mirrorlink_session.cpp`,
which runs a `MirrorLinkSession` on the loopback interface against a scripted
car: search, description, client profile, list, subscription, launch, VNC with
the extension messages, touch and keys, blocking, goodbye, reconnects and
misbehaving clients. `tests/test_dhcp.cpp` covers the DHCP server of the USB
network and the FunctionFS descriptors.

`tests/test_session_guidance.cpp` runs a whole `Session` against
`tests/headunit.h`, a scripted head unit in C++ (loopback transport, the HU side
of TLS, configurable services and audio-focus answers; needs the `openssl`
tool for a throwaway certificate). It covers media focus transitions, focus
release at shutdown, the navigation voice's silence gate, lead, backlog limit
and flow control, how each focus answer (Ford SYNC's LOSS, VW's guidance-only)
leaves the music playing but lowered, calls and the radio around a prompt, and
guidance channels that don't work. Reuse the harness for other
session tests.

## Head-unit simulators

Both need Python 3 with `protobuf` and `protoc` (the `.proto` files are
compiled on the fly); TLS uses Python's `ssl`. Give the phone side a throwaway
self-signed certificate, or none: the minimal example then generates one in
its data directory (`~/.local/share/carfish-minimal-phone/identity/`).

**`tools/fake_hu.py`** — a scripted head unit over TCP. It runs the version
exchange (protocol 1.1, so the older-head-unit path), TLS, discovery of a video
sink, touch, sensors and a microphone, records the H.264 stream, taps the
centre of the screen, switches night mode on, presses media / voice keys and
streams a sine wave while the microphone is open. `--bluetooth CAR_ADDRESS`
adds a Bluetooth service and answers the phone's pairing request. It advertises
a 16 kHz mono navigation voice sink and grants audio focus; `--sync-focus`
answers the voice's may-duck request with LOSS like Ford SYNC 4. Run the minimal
example with `--beep` to send it a test prompt.

```sh
# phone side listening on 5277, e.g. the minimal example:
build/examples/minimal-phone/carfish-minimal-phone &       # or: ... cert.pem key.pem
python3 tools/fake_hu.py --host 127.0.0.1 --port 5277 --frames 120 --res 800x480
ffplay stream.h264
```

**`tools/hu_sim.py`** — an interactive simulator with a window: decodes the
video live (ffmpeg + OpenCV), sends clicks as touches, plays the media audio
and navigation voice (ffplay), advertises media audio, a navigation voice sink
(`--sync-focus` as above), cluster navigation and now-playing, and
mimics specific screens:

```sh
python3 tools/hu_sim.py --host 127.0.0.1 --port 5277                 # Ford SYNC 4 preset (1920x1080, margins 878x0)
python3 tools/hu_sim.py --res 800x480 --margins 0x0 --aap-version 1.6
python3 tools/hu_sim.py --headless --frames 300 --save frame.png     # CI / screenshots
```

Needs `ffmpeg`, `python3-opencv`, `numpy`. Carfish's `app/tools/run_sim.sh`
starts its desktop build plus the simulator in one go.

**`tools/fake_ml_hu.py`** — a scripted MirrorLink head unit (Python standard
library only). It searches for the phone (or takes `--url`), runs the UPnP
sequence in a VW MIB2's order, device attestation if listed, then VNC with the
MirrorLink extension messages, taps the screen, presses Back, follows the
picture for `--seconds` and saves what the car would show as a PNG.

```sh
build/examples/minimal-mirrorlink/carfish-minimal-mirrorlink &   # a test picture on 127.0.0.1
python3 tools/fake_ml_hu.py --url http://127.0.0.1:8080/description.xml --screenshot screen.png
python3 tools/fake_ml_hu.py --url ... --rounds 3 --pixels argb888 --app 0x1
```

**`tools/mirrorlink-netns-test.sh`** — the same over a real network, without a
car and without root: the phone side (with `--network`, which addresses the
interface and serves DHCP exactly as the root helper does on the USB network)
and the simulator (with `--dhcp`) in two network namespaces joined by a veth
pair. It exercises the DHCP exchange, the SSDP multicast search and everything
after it. Needs unprivileged user namespaces.

```sh
tools/mirrorlink-netns-test.sh build --seconds 3
```

Any VNC viewer shows the picture too (`vncviewer 127.0.0.1:5900`): without the
MirrorLink encodings the session behaves as a plain VNC server.

What none of this covers is the USB gadget switch itself, which needs a phone
and a car (or a PC as the USB host: it sees a CDC-NCM network adapter, gets an
address by DHCP, and `fake_ml_hu.py --interface usbN` does the rest; add
`--dhcp`, as root, if nothing else configures that interface).

The simulators are our own code, so they confirm that changes did not break
what already worked; they do not reveal new real-car quirks. Pointing them at a
phone (`--host <phone ip>`, phone in TCP server mode) tests the phone's real
media pipeline without a car.

## Other head units for testing

* **OpenAuto / aasdk** on a Linux PC or Raspberry Pi: over USB, or over TCP by
  connecting to the phone's port 5277. Accepts any phone certificate.
* **Google's Desktop Head Unit (DHU)**: connects to port 5277; it validates the
  phone certificate.
* **MirrorLink**: no open head unit is known. A PC as USB host plus
  `tools/fake_ml_hu.py` is the nearest thing.
* **Wireless**: a Raspberry Pi running WirelessAndroidAutoDongle or aa-proxy-rs
  plays the head-unit side of WPP (RFCOMM + access point).

## In the car

Collect the application's durable log (Carfish: `~/carfish.log`), and for USB
the helper's journal (`devel-su journalctl -b -u carfish-helper`) — the phone's
journal is often RAM-only and only a few minutes long, so fetch it right after
the problem. `tools/usb-aoa-probe.sh` (run as root, then plug in) records
uevents, gadget state and kernel messages around the AOA handshake without
changing anything.

Before sharing a log, remove GPS positions, Bluetooth addresses, WiFi names
and anything else that identifies you or your car.
