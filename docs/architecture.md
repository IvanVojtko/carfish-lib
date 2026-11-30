# Architecture

```
 application (yours)                         carfish::lib                              car
┌────────────────────────┐   ┌─────────────────────────────────────────────┐
│ UI renderer + H.264    │──►│ VideoStream ─┐                              │
│ encoder (VideoStream)  │   │              │   Session                    │
│ audio capture          │──►│ AudioStream ─┤   (control channel, service  │
│ (AudioStream)          │   │              │    channels, flow control)   │
│ touch / keys / sensors │◄──│ signals ◄────┘        │                     │
│ navigation engine      │──►│ updateNavigation()    │ Framer + Cryptor     │
│ telephony, media       │──►│ updateCall(), …       │ (frames, TLS 1.2)    │
└────────────────────────┘   │                       ▼                     │
                             │                  Transport ◄───────────────►│  head unit
                             │   TcpTransport (wireless / test server)     │
                             │   UsbFfsTransport (FunctionFS bulk eps)     │
                             │                                             │
                             │   WirelessSetup (Bluetooth WPP → host:port) │
                             │   UsbGadgetClient (asks for the USB gadget) │
                             └───────────────┬─────────────────────────────┘
                                             │ system D-Bus
                             ┌───────────────▼─────────────────────────────┐
                             │ carfish::system (in a root helper)          │
                             │   UsbGadget: AOA wait + FunctionFS gadget   │
                             │   WifiHelper: connman join + routing        │
                             └─────────────────────────────────────────────┘
```

## Layers

| Layer | Classes | Notes |
|---|---|---|
| Wire format | `Framer`, `Message`, `makePayload()` | Pure functions of bytes; no Qt event loop needed. See [aap-framing.md](aap-framing.md). |
| TLS | `Cryptor` | OpenSSL over memory BIOs: the TLS records travel inside AAP messages, never on a socket. |
| Protocol | `Session` | One per connection. Owns the control state machine and every service channel. |
| Media seams | `VideoStream`, `AudioStream` (abstract, in `streams.h`) | Implemented by the application. |
| Guidance seam | `NavigationUpdate` (`navigation.h`) | Plain data the application fills. |
| Transports | `Transport` (abstract), `TcpTransport`, `UsbFfsTransport` | Byte pipes; the AAP stream is identical over both. |
| Bring-up | `WirelessSetup` (+ `BluezProfile`, `WifiJoiner`), `UsbGadgetClient` | Produce a connected transport. |
| Root side | `UsbGadget`, `WifiHelper` + D-Bus adaptors | Run in a separate privileged process. |
| Utilities | `inspectCredentials()`, `bluetooth.h` | |

## A connection, end to end

**Wireless.** `WirelessSetup::start()` registers the Android Auto RFCOMM profile
with BlueZ and connects to paired head units. Over RFCOMM it runs the WiFi
Projection Protocol, asks the root helper (via `WifiJoiner`) to join the car's
access point, and emits `readyForProjection(host, port)`. The application then
creates `TcpTransport::client(host, port)` and a `Session` on it.
See [transport-wireless.md](transport-wireless.md).

**USB.** `UsbGadgetClient::start()` asks the root helper to wait for the car's
Android Open Accessory start and rebuild the USB gadget as an accessory. It
emits `ready(ffsDir)`; the application creates `UsbFfsTransport(ffsDir)` and a
`Session`. See [transport-usb.md](transport-usb.md).

**Testing.** `TcpTransport::server(5277)` listens like Android's developer
"head unit server"; `tools/fake_hu.py` or a Desktop Head Unit connects to it.

From there the session is the same on every transport: version exchange, TLS,
service discovery, channel setup, then streaming. See
[aap-session.md](aap-session.md).

## Objects and ownership

* The application owns the transport and the session (pass them a parent).
* The session **takes ownership of the streams** passed to its constructor
  (they become its children) and stops them when it fails, shuts down or is
  destroyed. Create new streams for every session.
* A finished session should be deleted with `deleteLater()`; delete the
  transport after the session (or together, via the same parent).
* `WirelessSetup` lives across sessions: after a session ends, call
  `retrySoon()` to re-arm the Bluetooth bring-up so a lost car reconnects.

## Threads

Everything runs on the thread that owns the objects (normally the GUI thread),
except inside `UsbFfsTransport` and `UsbGadget`:

* `UsbFfsTransport` reads ep2 and pumps ep0 events in blocking threads, and
  writes ep1 from a writer thread, because a FunctionFS write blocks until the
  car reads. Frames are queued in order; the queue is capped at 8 MiB and a
  write stuck for 8 s fails the session. Threads blocked in the kernel are
  woken with a private real-time signal (`SIGRTMIN + 7`) on shutdown.
* `UsbGadget` does configfs work in a worker thread; writes to the UDC file are
  timed because they can block in the kernel.

Signals from those threads reach the application through queued connections.

## Logging

Every class reports human-readable progress through a `log` / `logMessage`
signal, so the application can keep a durable log (on Sailfish OS, `qCInfo` is
not shown). The session adds a stats line every 10 s while running
(messages received, frames sent / acknowledged / dropped, transport health) and,
when it fails, the last dozen non-media messages each way. Qt logging
categories: `aap.session`, `aap.framer`, `aap.tls`, `aap.tcp`, `aap.usb.ffs`,
`aap.bluetooth`, `aap.wpp`.

When you ask users for logs, ask them to remove location data, MAC addresses and
WiFi names first ([CONTRIBUTING.md](../CONTRIBUTING.md)).

## Platform assumptions

The library is Qt 5 (5.6 or newer, which is what Sailfish OS 5 ships) and Linux.
Some pieces assume a particular stack and are the obvious places to extend for
other distributions (see the [milestones](https://github.com/IvanVojtko/carfish-lib/milestones)):

| Piece | Assumes |
|---|---|
| `BluezProfile` | BlueZ 5 on the system bus |
| `WifiHelper` | connman (Sailfish OS); NetworkManager is not supported yet |
| `UsbGadget` | a configfs gadget managed by usb-moded, a kernel with `f_accessory` for AOA start detection, `defaultuser` as the device user (configurable) |
| `UsbFfsTransport` | FunctionFS |
