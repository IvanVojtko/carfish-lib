# carfish-lib documentation

Technical documentation for the library and for the phone-side protocols it
implements: Android Auto and MirrorLink. The protocol pages describe the wire format and the
behaviour real head units expect; the library pages describe how the code is
organised and how to use it.

**Using the library**

* [Architecture](architecture.md) — layers, classes, threads, object ownership
* [Integration guide](integration.md) — add the library to an application, implement the streams, wire the signals
* [Root helper D-Bus API](dbus-helper.md) — the privileged USB / WiFi service and how to install it
* [Testing](testing.md) — unit tests, head-unit simulators, logs

**The protocol**

* [AAP framing](aap-framing.md) — frames, fragmentation, per-fragment encryption, USB transfer rules
* [AAP session](aap-session.md) — control channel, version exchange, TLS, service discovery, channels
* [AAP services](aap-services.md) — video, audio, microphone, input, sensors, cluster navigation, phone and media status
* [USB transport](transport-usb.md) — Android Open Accessory and the FunctionFS accessory gadget
* [Wireless transport](transport-wireless.md) — Bluetooth RFCOMM bootstrap (WPP), WiFi join, routing, TCP
* [Security and certificates](security.md) — TLS roles and the certificate problem
* [MirrorLink](mirrorlink.md) — the other protocol: UPnP discovery and control, VNC with the MirrorLink extensions
* [MirrorLink transport](transport-mirrorlink.md) — the CDC-NCM network over USB, the MirrorLink USB command, DHCP
* [Head-unit notes](head-units.md) — what specific cars need, and how to report a new one
* [Reverse-engineering notes](reverse-engineering.md) — method, where to look, open questions

Conventions: **phone** = the device running this library (Android calls it MD,
mobile device). **HU** = head unit, the car. Message ids are hexadecimal when
written `0x…`. Field numbers refer to `proto/aap.proto` and `proto/wireless.proto`.
Where behaviour was learned from a specific car, the page says so.

Provenance: the Android Auto protocol was reconstructed from the Android Auto 18.0 app
(protobuf-lite field tables, message dispatch), from field logs of real cars, and
with help from the open-source projects credited in the main README. No Google
code or key material is part of this repository. MirrorLink is implemented from
its public specification (ETSI TS 103 544) and the field notes of
[mirror-link-pi](https://github.com/rsyrnicki/mirror-link-pi); no key or
certificate of the Car Connectivity Consortium is part of it either.
