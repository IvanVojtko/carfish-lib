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

The diagram is Android Auto. MirrorLink has the same split — application,
`carfish::lib`, root helper — with other classes: see [MirrorLink](#mirrorlink)
below.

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

**MirrorLink.** A different protocol on a different transport, with no shared
session code: see [MirrorLink](#mirrorlink).

**Testing.** `TcpTransport::server(5277)` listens like Android's developer
"head unit server"; `tools/fake_hu.py` or a Desktop Head Unit connects to it.

From there the session is the same on every transport: version exchange, TLS,
service discovery, channel setup, then streaming. See
[aap-session.md](aap-session.md).

## MirrorLink

```
 application (yours)                         carfish::lib                              car
┌────────────────────────┐   ┌─────────────────────────────────────────────┐
│ UI renderer            │──►│ ScreenStream ─┐  MirrorLinkSession          │
│ (ScreenStream: images) │   │               │   SSDP   (UDP 1900)   ◄────►│  head unit
│ touch / keys / modes   │◄──│ signals ◄─────┤   HTTP: description, SOAP,  │  (many short
│                        │   │               │         events        ◄────►│  connections)
│                        │   │               └─► VNC server          ◄────►│
│                        │   │   MirrorLinkGadgetClient (asks for the      │
│                        │   │   USB network)                              │
└────────────────────────┘   └───────────────┬─────────────────────────────┘
                                             │ system D-Bus
                             ┌───────────────▼─────────────────────────────┐
                             │ carfish::system (in a root helper)          │
                             │   MirrorLinkGadget: CDC-NCM gadget, USB     │
                             │   command, interface address, DHCP server   │
                             └─────────────────────────────────────────────┘
```

| Layer | Classes | Notes |
|---|---|---|
| Wire format | `mirrorlink::` functions in `mirrorlinkvnc.h`, `mirrorlinkupnp.h`; `dhcp::` in `system/dhcp.h` | Pure functions of bytes and text. See [mirrorlink.md](mirrorlink.md). |
| Protocol | `MirrorLinkSession` | One per link to the car. Owns the SSDP socket, the HTTP and VNC servers and the application / event state. No TLS, no certificates. |
| Media seam | `ScreenStream` (in `streams.h`) | Plain images; the session converts to the car's pixel format. No audio. |
| Bring-up | `MirrorLinkGadgetClient` | Produces an interface name and an address. |
| Root side | `MirrorLinkGadget` + D-Bus adaptor | See [transport-mirrorlink.md](transport-mirrorlink.md). |

`MirrorLinkGadgetClient::start()` asks the root helper to turn the USB gadget
into a network adapter; it emits `ready(interface, address)`. The application
creates a `MirrorLinkSession` on that address with its `ScreenStream`. The
session has no end of its own (the car makes many connections and may start
over at any time): shut it down when the cable goes or the user leaves.
`MirrorLinkSession` takes ownership of its stream, as `Session` does, but
starts and stops the **same** stream each time the car connects to the screen.
Everything runs on the owning thread; `MirrorLinkGadget` works in a worker
thread like `UsbGadget`.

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
`aap.bluetooth`, `aap.wpp`, `mirrorlink.session`. A MirrorLink head unit repeats
itself every few seconds while it is not satisfied, so each kind of line is
logged three times and then every 25th time.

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
| `MirrorLinkGadget` | the same configfs gadget and usb-moded as `UsbGadget`, a kernel with `f_ncm` (CDC-NCM); FunctionFS for the MirrorLink USB command |
