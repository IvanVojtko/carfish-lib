# Contributing

Thanks for helping. The protocol is learned car by car, so reports from real
head units are as valuable as code.

## Reporting a head unit

Open an issue with the **Head-unit report** template. Include the car, the
head unit, the connection (USB / wireless / dongle), what works and what does
not, and the relevant part of the log: from `transport connected` (or the
`WPP rx` lines for wireless) to `session failed … last messages`.
The lines `Head unit protocol`, `head unit services`, `head unit sensors` and
`video config` are especially useful. For MirrorLink: everything from
`MirrorLink server on` on, with the helper's `usb:` and `dhcp:` lines, and the
profile that worked ([docs/head-units.md](docs/head-units.md#mirrorlink)).

**Scrub logs first.** Remove GPS coordinates and place names, Bluetooth MAC
addresses, WiFi names (SSIDs), IP addresses you consider private, phone
numbers and contact names. Never post certificates or keys.

## Code

* Qt 5, and it must keep building with **Qt 5.6** (Sailfish OS 5): no
  `QThread::create`, functor-based `QMetaObject::invokeMethod`, `qOverload`,
  `Q_NAMESPACE`, or `QString::split(…, Qt::SkipEmptyParts)`. C++17 is fine.
* Public API in `include/carfish/`, namespace `carfish`; the generated
  protobuf classes (`aap::`, `wpp::`) stay private to `src/`.
* No platform specifics in the protocol code: rendering, encoding, audio and
  UI belong to applications behind `VideoStream` / `AudioStream` / signals.
* Every class reports progress through a `log` signal, in plain sentences that
  help a user's log answer "what did the car do?". Log protocol surprises once,
  not per frame.
* When behaviour comes from a specific car, say so in a comment and in
  `docs/head-units.md`, and keep other head units' paths unchanged unless
  tested. Several branches exist because one car needed them.
* Add or update tests (`tests/`) for framing, state machine and mapping
  changes; run `ctest` and, for session changes, `tools/fake_hu.py` against
  `examples/minimal-phone`.
* Keep `docs/` in step with the code.

## Legal

* **Never** add Google key material, certificates, or code from Google apps
  (decompiled or otherwise). Describe behaviour in your own words and code.
* The same for MirrorLink: no keys or certificates of the Car Connectivity
  Consortium or of a phone or car maker, nothing that fakes device attestation
  or application certification, and no copy of the ETSI specification (it is
  public; cite the clause).
* Contributions are accepted under the project's licence (see README).

## Commit messages

Imperative subject naming the area, e.g. `session: answer handshake restarts`,
`usb: time out UDC writes`; a body explaining *why*, especially which car or
log motivated the change.
