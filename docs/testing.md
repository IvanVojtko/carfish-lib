# Testing

## Unit tests

```sh
cmake -S . -B build && cmake --build build -j && ctest --test-dir build --output-on-failure
```

`tests/test_framer.cpp` covers the framing rules head units depend on: round
trips, fragmentation with the 16128-byte limit, the plaintext `total_len`,
per-fragment encryption overhead, no 512-multiple frames, control messages kept
whole, interleaved channels, byte-by-byte feeding and fatal decryption errors.

`tests/test_session_audio.cpp` runs a whole `Session` against
`tests/headunit.h`, a scripted head unit in C++ (loopback transport, the HU side
of TLS, configurable services and audio-focus answers; needs the `openssl`
tool for a throwaway certificate). It covers media focus transitions, focus
release at shutdown, the navigation voice's silence gate, lead, backlog limit
and flow control, and the Ford SYNC LOSS answer. Reuse the harness for other
session tests.

## Head-unit simulators

Both need Python 3 with `protobuf` and `protoc` (the `.proto` files are
compiled on the fly); TLS uses Python's `ssl`. Give the phone side a throwaway
self-signed certificate.

**`tools/fake_hu.py`** — a scripted head unit over TCP. It runs the version
exchange (protocol 1.1, so the older-head-unit path), TLS, discovery of a video
sink, touch, sensors and a microphone, records the H.264 stream, taps the
centre of the screen, switches night mode on, presses media / voice keys and
streams a sine wave while the microphone is open. It advertises a 16 kHz mono
navigation voice sink and grants audio focus; `--sync-focus` answers the
voice's may-duck request with LOSS like Ford SYNC 4. Run the minimal example
with `--beep` to send it a test prompt.

```sh
# phone side listening on 5277, e.g. the minimal example:
build/examples/minimal-phone/carfish-minimal-phone cert.pem key.pem &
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

The simulators are our own code, so they confirm that changes did not break
what already worked; they do not reveal new real-car quirks. Pointing them at a
phone (`--host <phone ip>`, phone in TCP server mode) tests the phone's real
media pipeline without a car.

## Other head units for testing

* **OpenAuto / aasdk** on a Linux PC or Raspberry Pi: over USB, or over TCP by
  connecting to the phone's port 5277. Accepts any phone certificate.
* **Google's Desktop Head Unit (DHU)**: connects to port 5277; it validates the
  phone certificate.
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
