# MirrorLink transport: a network over USB

MirrorLink is IP. Over USB the phone has to be a **CDC-NCM network adapter**
with a **DHCP server** behind it; the car joins that network and finds the
phone there (ETSI TS 103 544-1). Implementation: root side `MirrorLinkGadget`
(`include/carfish/system/mirrorlinkgadget.h`) and `dhcp.h`, app side
`MirrorLinkGadgetClient`. What runs on the network is in
[mirrorlink.md](mirrorlink.md).

> **Status: not yet run on a phone.** The gadget switch follows what
> [mirror-link-pi](https://github.com/rsyrnicki/mirror-link-pi) does on a
> Raspberry Pi and reuses this library's Android Auto gadget code; the address
> and DHCP part is tested over a veth pair ([testing.md](testing.md)). Expect
> device-specific surprises, and please report them.

## What the car expects

1. **The MirrorLink USB command**, a vendor control request the car sends
   before or after configuring the phone:

   ```
   bmRequestType 0x40 (host to device, vendor, device)   bRequest 0xF0
   wValue  MirrorLink version: low byte major, high byte minor (0x0101 = 1.1)
   wIndex  the car's USB vendor id                        wLength 0
   ```

   A phone that cannot switch to MirrorLink answers with STALL. The car takes a
   device for a MirrorLink server when the command is not stalled **and** the
   device has CDC-NCM **and** a MirrorLink device is announced over UPnP. The
   car may skip the command when the phone is already announcing itself.
2. **CDC-NCM** (16-bit NTB), as its own device or one function among others.
3. **DHCP**: the phone is the server and gives addresses in `192.168.x.y` with
   x from 2 to 127, netmask `255.255.255.z`. No IPv6.

## Root side: `MirrorLinkGadget`

Runs in the privileged helper (D-Bus `org.carfish.MirrorLink1`, see
[dbus-helper.md](dbus-helper.md)). One attempt, in a worker thread:

1. **Claim the USB.** Android Auto's `UsbGadget` rebuilds the same configfs
   gadget, so only one of the two runs at a time; the other fails with "the
   phone's USB is in use for …".
2. **Stop usb-moded**, which would rewrite the gadget.
3. **Rebuild the gadget**: unbind, take every function out of the config (a
   head unit that sees a storage or MTP interface first takes the phone for
   something else; the links are remembered), add the network function
   `ncm.ml`, and bind again. Vendor and product id stay the phone's own.
4. **Answer the USB command.** A plain Linux gadget stalls every vendor
   request. A FunctionFS function (`ffs.ml`, mounted at `/dev/usb-ffs/ml`: one
   vendor-specific interface) is added with the descriptor flags
   `FUNCTIONFS_ALL_CTRL_RECIP | FUNCTIONFS_CONFIG0_SETUP`, which hand the
   function the control requests addressed to the device, also before the car
   configures it. Request `0x40 / 0xF0` is acknowledged (and reported:
   `UsbCommand(version)`), everything else is stalled.
   * Old kernels (before about 4.7) lack those flags; then, and whenever
     FunctionFS is missing, the gadget is the network alone and the command is
     stalled.
   * If the car enumerates the phone but does not configure it within 15 s, the
     extra interface is dropped and the gadget rebuilt as the network alone.
   * `setAnswerUsbCommand(false)` leaves it out from the start. A VW MIB2 went
     on with mirror-link-pi although the command was stalled.
5. **Address the interface**: the function's `ifname` (e.g. `usb0`) gets
   `192.168.7.2/24` and is brought up. If the phone already has an address in
   `192.168.7.0/24` on another interface the next free third number is taken
   (`setSubnet()` chooses the first one tried).
6. **Serve DHCP** on UDP 67 of that interface only (`SO_BINDTODEVICE`): the car
   gets `.44`, with the subnet mask, the broadcast address, a one-hour lease and
   the phone as router and DNS server. That says nothing about internet access:
   the phone forwards nothing.
7. Emit `Ready(interface, address)`, then `CarAddress(address)` each time the
   car takes its address.
8. **Restore** on `Stop()`: unbind, remove both functions, put the hidden links
   back, restart usb-moded (without usb-moded, bind what was bound before).

A helper restarted in the middle of a session finds `ncm.ml` / `ffs.ml` at its
next start, removes them and gives the gadget back. UDC writes are timed as in
the Android Auto gadget ([transport-usb.md](transport-usb.md)).

A session belongs to the D-Bus client that called `Start()`. If that client
leaves the bus without `Stop()` (the application crashed or was killed), the
adaptor stops the session and the phone gets its normal USB back. The same
holds for `org.carfish.Usb1`.

### What the log says about the USB port

A car nobody can reach is debugged from a log, so the worker writes down what
the phone sees of the port:

* **Before it touches anything**: `usb: before the switch: bus state
  configured (a USB host is talking to the phone), USB role device, power:
  primary_chg SDP; gadget 0x0e8d:0x0afe on the bus with mass_storage.usb0`.
  This is the line that tells a cable problem from a problem with the switch:
  `configured` here means the cable and the car's socket carry data.
* **Each change of the bus state afterwards** (`usb: bus state …`, also the
  `BusState(state)` signal): `not attached` while no USB host talks to the
  phone, `default` / `addressed` while one sets it up, `configured` once it
  has.
* **The kernel's lines** about the USB controller, the gadget, the Type-C
  attach state and the charger's port detection (`usb: kernel: …`), read live
  from `/dev/kmsg`: on these phones the kernel's own buffer holds a couple of
  minutes. A cable plugged into a computer reads, on a MediaTek phone:
  `TYPEC:** Attached.SNK`, `port stat: 13(SDP)`, `ssusb_set_mode device`,
  `gadget (high-speed) pullup D+`, `gadget RESET`.
* **A silent port**: when no USB host has talked to the phone for 20 s, one
  line with the bus state, the USB role, the power on the port and what that
  combination looks like (no cable, a charger, a cable or socket with only the
  power wires, or a car that was there before the switch and did not come
  back), and the `NoUsbHost()` signal. The session goes on waiting.

The charger's port detection cannot tell a data port from open data wires:
both are `SDP`. So `power: … SDP` and a USB mode chosen by usb-moded do not
show that the car is a USB host; only a bus state other than `not attached`
does.

### DHCP details

`dhcp::Server` (no sockets, tested in `tests/test_dhcp.cpp`):

| Car sends | Phone answers |
|---|---|
| DISCOVER | OFFER of the client's address (the same one each time, by hardware address) |
| REQUEST for that address | ACK |
| REQUEST for another address (its last network's) | NAK, broadcast |
| REQUEST naming another server | nothing |
| INFORM | ACK with the settings, no address |
| DECLINE (the address is in use on another of the car's networks) | nothing; the address is never offered again |

A client that has no address yet and did not set the broadcast flag — what real
clients do — gets its answer **unicast to the address it is being given**. It
cannot answer ARP for it yet, so the helper first adds a permanent neighbour
entry (`SIOCSARP`) for that address and the client's hardware address; if that
fails the answer is broadcast.

## App side

```cpp
auto *usb = new carfish::MirrorLinkGadgetClient(this);
connect(usb, &carfish::MirrorLinkGadgetClient::ready, this, [this](const QString &interface, const QString &address) {
    carfish::MirrorLinkSession::Config cfg;
    cfg.interface = interface;
    cfg.address = address;
    // ... names, uuid, icon
    m_session = new carfish::MirrorLinkSession(cfg, new MyScreen, this);
    m_session->start();
});
connect(usb, &carfish::MirrorLinkGadgetClient::carAddress, this, [this] { if (m_session) m_session->announce(); });
connect(usb, &carfish::MirrorLinkGadgetClient::failed, this, &App::usbFailed);
usb->start();          // usb->stop() restores the normal USB mode
```

The phone's USB is either Android Auto's accessory or MirrorLink's network: an
application that offers both lets the user choose, or tries one after the
other. `UsbGadget`'s `CablePlugged` is not emitted while MirrorLink holds the
USB; `CableUnplugged` still is, and is the moment to stop.

## Kernel and system requirements

* `CONFIG_USB_CONFIGFS_NCM` (`f_ncm`), a configfs gadget, and for the USB
  command `CONFIG_USB_CONFIGFS_F_FS` on a kernel that knows the two flags
  above (about 4.7 or newer). Check with
  `zcat /proc/config.gz | grep -E 'CONFIGFS_NCM|CONFIGFS_F_FS'` and
  `ls /sys/kernel/config/usb_gadget/*/functions`. `setNetworkFunction("ecm")`
  or `"rndis"` exist for experiments, but MirrorLink specifies NCM.
* Nothing else may manage the new interface or listen on UDP 67 on it. connman
  leaves gadget interfaces alone unless USB tethering is on.
* The car must be able to reach the phone on that interface: UDP 67 and 1900,
  and the TCP ports of the session (8080, 5900, 5510 by default). A firewall
  that drops incoming traffic on unknown interfaces has to let these through.

## Open questions

Things a phone and a car have to answer:

* Whether head units insist on the USB command being acknowledged, and whether
  the extra vendor interface puts any of them off.
* Whether the device descriptor usb-moded leaves behind (class, product id)
  suits every head unit, or one wants the vendor id of a phone maker it knows.
* Whether the kernel of a given phone has `f_ncm` at all.
