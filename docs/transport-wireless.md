# Wireless transport

Wireless Android Auto bootstraps over **Bluetooth RFCOMM**, moves the phone onto
an **access point run by the head unit**, then runs AAP over **TCP**. Google
calls the bootstrap WPP, the WiFi Projection Protocol. There is no WiFi Direct,
BLE or NFC. Implementation: `WirelessSetup`, `BluezProfile`, `WifiJoiner`
(app side), `WifiHelper` (root side).

## Prerequisites

* The phone is **paired** with the head unit, and **HFP or A2DP is
  connected** — Android refuses to start WPP otherwise ("HU is not present").
  Pair once in the car's Bluetooth menu, or let a first wired session do it:
  the car asks for pairing on its AAP Bluetooth channel and `BluetoothPairer`
  answers through BlueZ ([aap-services.md](aap-services.md#bluetooth-field-6)).
* The head unit advertises service UUID `4de17a00-52cb-11e6-bdf4-0800200c9a66`
  over SDP (some advertise the byte-reversed `669a0c20-0008-f4bd-e611-cb52007ae14d`).
  Not every car with wired Android Auto supports wireless: the service
  discovery log line "does not advertise wireless Android Auto" says so after a
  wired session.

## Bluetooth: the phone is the RFCOMM client

The stock phone calls `createRfcommSocketToServiceRecord(uuid)` and never
listens. With BlueZ the library registers an external profile
(`org.bluez.ProfileManager1.RegisterProfile`, role client, object
`/org/carfish/aawireless`) and calls `Device1.ConnectProfile(uuid)` on each
paired device that advertises the UUID and is not clearly something else by its
Class of Device (computer, phone, headset, …; see `bluetooth.h`). BlueZ does
the SDP lookup and connect and hands over the socket in
`Profile1.NewConnection`.

Gotchas:

* Closing our duplicate of the socket does **not** drop the link: BlueZ keeps
  its own fd, the car stays silent, and a later ConnectProfile returns "ok"
  without a new socket. `BluezProfile::dropLink()` calls
  `Device1.DisconnectProfile` first; if no socket arrives within 12 s of
  ConnectProfile the profile is re-registered.
* Hold the RFCOMM link open for the whole session. Google's receiver library
  tears down projection when the phone drops it.

## WPP framing

Each message is `u16 BE length | u16 BE message_id | protobuf`. The phone drops
messages larger than 1024 bytes. Some head units (OpenAuto-based) read one
message per socket read, so the library spaces outgoing messages **at least
120 ms apart**.

| id | message | dir | fields |
|---|---|---|---|
| 1 | WifiStartRequest | HU→ph | 1 ip, 2 port, 3 reason |
| 2 | WifiInfoRequest | ph→HU | – |
| 3 | WifiInfoResponse | HU→ph | 1 ssid, 2 key, 3 bssid, 4 security_mode, 5 access_point_type |
| 4 | WifiVersionRequest | HU→ph | 1 major, 2 minor, 3 channel_type, 4 channels, 5 HU info, 6 WPP-TCP endpoint |
| 5 | WifiVersionResponse | ph→HU | 1 major, 2 minor, 3 device serial, 4 status, 5 channel_type, 6 device_info{1 uuid, 3 bt name, …}, 7 setup token |
| 6 | WifiConnectStatus | ph→HU | 1 status, 2 error |
| 7 | WifiStartResponse | ph→HU | 1 ip, 2 port, 3 status |
| 8 / 9 | WifiPingRequest / Response | both | 1 timestamp ms |
| 10 | WifiConnectionRejection | HU→ph | 1 reason (1 unknown device, 2 bad setup token) |
| 11 | WifiSetupInfo | HU→ph | credentials + endpoint for WPP-over-TCP reconnects (HU ≥ 4.5) |

`security_mode`: 8 WPA2_PERSONAL, 32 WPA3, 40 WPA2/WPA3 (the ones accepted).
`channel_type`: 0 5 GHz, 1 2.4 GHz, 2 dual band. `status`: 0 success, negative
values are errors (−3 wrong credentials, −6 not yet started, …).

## Sequence as implemented

```
ph ── RFCOMM connect (BlueZ ConnectProfile) ───────────────────────► HU
ph ◄────────────────────────────── WifiVersionRequest{major, minor} ── HU
ph ── WifiVersionResponse{HU version echoed, serial, status 0,
                          channel_type echoed, device_info{uuid, name}} ► HU
ph ── WifiPingRequest every 1 s (keepalive, from now on) ──────────► HU
ph ◄────────────────────────────── WifiStartRequest{ip, port} ──────── HU
ph ── WifiStartResponse{status 0} ─────────────────────────────────► HU
ph ── WifiInfoRequest (resent once if the answer is slow) ─────────► HU
ph ◄────────────────── WifiInfoResponse{ssid, key, bssid, WPA2} ───── HU
     the root helper joins the access point (connman)
ph ── WifiConnectStatus{0} ────────────────────────────────────────► HU
ph ── TCP connect ip:port ─────────────────────────────────────────► HU
     … AAP exactly as over USB: the HU sends VERSION_REQUEST, TLS, …
```

What real head units taught us:

* **A "satisfactory" version response.** A bare `{6.1, status 0}` (what a
  genuine phone logs) made a strict head unit withhold WifiStartRequest. The
  Gearhead-style response echoes the head unit's version and carries a device
  serial, the channel type and `device_info` with a **stable instance id** —
  Google's receiver library ignores every phone message except pings until it
  has that id, and the car uses it to recognise the phone across USB and
  wireless. Set it with `WirelessSetup::setIdentity()` and never change it.
* **Keepalive pings.** Receiver-library head units go silent after the version
  exchange if the phone does not ping; a real phone pings every second.
* **Who sends WifiStartRequest.** A genuine phone waits for the head unit's.
  If none arrives within 5 s of the version exchange, the library prompts with
  its own (and a WifiInfoRequest) as a fallback; the log shows which happened.
* **Timeouts.** The head unit must make progress every 15 s (40 s while the
  phone joins its WiFi, since the access point may still be coming up); ping
  responses do not count as progress. Failures are retried with backoff;
  `retrySoon()` re-arms the bring-up after a session ends.
* **A car that vanishes.** One that drives off or loses power closes nothing,
  and a quiet AAP session is no sign of it (a Honda said nothing for 85 s).
  `TcpTransport` leaves it to TCP: keepalive probes when nothing is sent, and
  `TCP_USER_TIMEOUT` for what is sent and never acknowledged. After 15 s
  (`setDeadPeerTimeout()`) it reports `disconnected()`; the kernel's own limit
  is about 15 minutes. No AAP pings are sent for this: no head unit in our logs
  has ever been asked to answer one.

## The car's access point has no internet

The head unit's access point carries only projection traffic. On connman the
phone then loses mobile data: connman gives the default route to its one
"online" service and promotes the gatewayless car WiFi, so all traffic goes
into the car. The root helper (`WifiHelper`) therefore, after joining:

1. sets the car WiFi's IPv4 to manual with the same address and netmask but
   **no gateway** (AAP to the head unit still works over the on-link route);
2. **pins the kernel default route to the cellular interface** and re-asserts
   it every few seconds while on the car WiFi;
3. on release or when the car WiFi drops: pins cellular first, disconnects the
   car WiFi (removing its dead default route), then restores DHCP for the next
   join — so there is no window where data is dark;
4. retries on `net.connman.Error.NoCarrier` (a stale saved service when joining
   too early, e.g. on automatic start) with a rescan.
5. while connman shows no connected mobile data service, logs what it shows
   instead ("no internet while on the car WiFi: mobile data service … is
   idle"), once per different answer, and asks connman to connect an idle one
   every 20 s, unless its `AutoConnect` is off (Sailfish's mobile data
   switch);
6. keeps the rerouted service in `/run/carfish-helper-wifi`, so a helper that
   is restarted mid-session goes on re-asserting the route and can still
   release; `Release` leaves the car WiFi even if the routing change never
   happened.

## TCP

`TcpTransport::client(host, port)` connects with up to 20 attempts, 3 s per
attempt and 700 ms between them (the head unit's AAP server may start a moment
after the WiFi join), then the session starts. The port is whatever the head
unit sends (5288 is common). Port 5277 is the stock phone's developer "head
unit server" (`TcpTransport::server`), useful for testing.
