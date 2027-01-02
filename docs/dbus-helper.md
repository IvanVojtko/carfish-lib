# Root helper and its D-Bus API

USB and wireless both need root for one step each: rebuilding the USB gadget
(as an Android Auto accessory, or as MirrorLink's network adapter with its
address and DHCP server), and joining a WiFi network / changing routes through
connman. On Sailfish OS
the app runs as the unprivileged device user, so those steps live in a small
system service built from `carfish::system`, and the app talks to it with
`UsbGadgetClient`, `MirrorLinkGadgetClient` and `WifiJoiner` (used inside
`WirelessSetup`).

Several applications can share one installed helper: the clients take the bus
name as a constructor argument (default `org.carfish.Helper`).

## Interfaces

Bus: **system**. Service name: `org.carfish.Helper` (the helper's choice; pass
the same name to the clients).

### `org.carfish.Helper1` at `/org/carfish/Helper` — WiFi (`WifiHelper`)

| Member | Kind | Description |
|---|---|---|
| `Join(s ssid, s passphrase, s bssid)` | method | Start joining the head unit's access point; returns at once. Then: no default route over the car WiFi, cellular pinned as default. |
| `Release()` | method | Leave the car WiFi and restore routing (cellular first, then disconnect, then DHCP config back). Disconnects the car WiFi also when the routing was never changed, e.g. while still connecting. |
| `Joined(s localAddress)` | signal | On the access point, with the phone's address. |
| `Failed(s reason)` | signal | Join failed (after retries). |
| `Log(s line)` | signal | Progress for the app's log. |

Routing is also reverted automatically when the car WiFi drops. The helper
logs `helper: started (pid …)` when it comes up; restarted while on the car
WiFi, it picks the session up from `/run/carfish-helper-wifi`.

### `org.carfish.Usb1` at `/org/carfish/Usb` — USB gadget (`UsbGadget`)

| Member | Kind | Description |
|---|---|---|
| `Start()` | method | Stop usb-moded, prepare the gadget, wait for the car's AOA START, build the FunctionFS accessory gadget. |
| `Stop()` | method | End the session. The normal gadget / usb-moded come back at once, or, after a session with the car and the cable still in, when the cable is pulled. |
| `CarAnswered()` | method | The client read the car's first bytes. Keeps an accessory announced with `Unasked`. |
| `StartRequested(s model, s serial)` | signal | The car sent AOA START. |
| `Ready(s ffsDir)` | signal | Gadget bound; open `ffsDir` with `UsbFfsTransport`. |
| `Unasked(s ffsDir)` | signal | The car configured the phone and sent no START; the accessory is bound all the same. Open `ffsDir` as for `Ready` and call `CarAnswered()` when the car speaks. |
| `Retracted(s reason)` | signal | No `CarAnswered()` within 8 s of `Unasked`: the accessory is gone again, drop the transport. The helper goes on waiting for the car. |
| `Failed(s reason)` | signal | This attempt failed. |
| `CablePlugged()` | signal | A USB host (car or computer, not a charger) was plugged in while idle. |
| `CableUnplugged()` | signal | The cable is gone (bus "not attached" for 3 s, outside our own switching). |
| `Log(s line)` | signal | Progress; also written to the journal. |

### `org.carfish.MirrorLink1` at `/org/carfish/MirrorLink` — MirrorLink USB network (`MirrorLinkGadget`)

| Member | Kind | Description |
|---|---|---|
| `Start()` | method | Stop usb-moded, rebuild the gadget as a CDC-NCM network adapter (plus the interface that answers the MirrorLink USB command), address the interface, serve DHCP. |
| `Stop()` | method | Tear down and restore the normal gadget / usb-moded. |
| `Ready(s interface, s address)` | signal | The network is up: run a `MirrorLinkSession` on this address. |
| `CarAddress(s address)` | signal | The car took this address by DHCP (each time it does). |
| `UsbCommand(s version)` | signal | The car sent the MirrorLink USB command; its MirrorLink version, e.g. `1.1`. |
| `BusState(s state)` | signal | The USB device state changed: `not attached` (no USB host talks to the phone), `default`, `addressed`, `configured`, `suspended`. |
| `NoUsbHost()` | signal | No USB host has talked to the phone for 20 s (no cable, a cable or socket that only charges, or a car that ignores the phone). The attempt goes on. |
| `Failed(s reason)` | signal | This attempt failed (no `f_ncm` in the kernel, USB in use for Android Auto, …). |
| `Log(s line)` | signal | Progress; also written to the journal. |

Only one of `Usb1` and `MirrorLink1` holds the gadget at a time; `Start()` on
the other fails with "the phone's USB is in use for …". See
[transport-mirrorlink.md](transport-mirrorlink.md).

A session of either belongs to the client that called `Start()`: when that
client leaves the bus without calling `Stop()` (it crashed or was killed), the
helper stops the session and restores the normal USB. A one-shot caller such
as `dbus-send` therefore cannot hold a session open. `Start()` from another
client while a session runs is refused. All adaptors take the
bus they are exported on as their second constructor argument (the system bus
by default).

### Who may call

The bus policy decides which users get through, and on a phone where every
application runs as the same user that is not enough. `setCallerCheck()`
(`carfish/system/callercheck.h`) installs a function that is asked before every
method call on the three interfaces; a refused caller gets
`org.freedesktop.DBus.Error.AccessDenied` and nothing happens. Carfish's check
(`app/helper/callercheck.cpp`) lets in root and processes of the device user
that run `/usr/bin/carfish`, directly or through the app launcher's booster.
Without a check everybody the policy admits may call.

## A helper in 30 lines

```cpp
#include <carfish/system/mirrorlinkgadget.h>
#include <carfish/system/usbgadget.h>
#include <carfish/system/wifihelper.h>
#include <QCoreApplication>
#include <QDBusConnection>

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    carfish::WifiHelper wifi;
    new carfish::WifiHelperAdaptor(&wifi);     // org.carfish.Helper1
    carfish::UsbGadget usb;
    usb.setDeviceUser(QStringLiteral("defaultuser"));   // who may open the FunctionFS endpoints
    new carfish::UsbGadgetAdaptor(&usb);       // org.carfish.Usb1
    carfish::MirrorLinkGadget mirrorLink;      // leave out if you do not offer MirrorLink
    new carfish::MirrorLinkGadgetAdaptor(&mirrorLink);   // org.carfish.MirrorLink1

    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.registerObject(QStringLiteral("/org/carfish/Helper"), &wifi)
            || !bus.registerObject(QStringLiteral("/org/carfish/Usb"), &usb)
            || !bus.registerObject(QStringLiteral("/org/carfish/MirrorLink"), &mirrorLink)
            || !bus.registerService(QStringLiteral("org.carfish.Helper")))
        return 1;
    return app.exec();
}
```

Link it with `carfish::system` (Qt Core + DBus only). Carfish's helper
(`app/helper/helpermain.cpp`) adds its own contacts interface next to these.

## Installing on Sailfish OS

Carfish's packaging (`app/config/`, `app/rpm/carfish.spec`) is a working
example. You need:

**D-Bus policy** — `/usr/share/dbus-1/system.d/<name>.conf`:

```xml
<busconfig>
    <policy user="root">
        <allow own="org.carfish.Helper"/>
        <allow send_destination="org.carfish.Helper"/>
        <allow send_destination="net.connman"/>
    </policy>
    <policy user="defaultuser">
        <allow send_destination="org.carfish.Helper"/>
    </policy>
    <policy context="default">
        <allow receive_sender="org.carfish.Helper"/>
    </policy>
</busconfig>
```

Do not allow calls in the `default` policy: that lets every local user drive
a root service.

**systemd unit** — `/usr/lib/systemd/system/<name>.service` (systemd reads
`/usr/lib`):

```ini
[Unit]
After=connman.service dbus.service
Wants=connman.service

[Service]
Type=dbus
BusName=org.carfish.Helper
ExecStart=/usr/bin/my-helper
Restart=on-failure
RestartSec=2

[Install]
WantedBy=multi-user.target
```

Leave out the sandboxing options that give the service a mount namespace of
its own (`PrivateTmp=`, `ProtectSystem=`, `PrivateDevices=`, …): the FunctionFS
mount made for Android Auto would then not be visible to the application. A
helper that needs scratch space should make a private directory under `/run`.

**D-Bus activation** (optional) — `/usr/share/dbus-1/system-services/org.carfish.Helper.service`
with `Name=`, `Exec=`, `User=root`, `SystemdService=`.

In `%post`: `dbus-send --system --dest=org.freedesktop.DBus / org.freedesktop.DBus.ReloadConfig`,
`systemctl daemon-reload`, `systemctl enable --now <name>.service`.

No udev rule is needed for the FunctionFS design: the helper opens
`/dev/usb_accessory` as root and hands the endpoints to the device user.
(Carfish still installs one from an earlier design; note that on Sailfish
devices udev reads `/lib/udev/rules.d`, not `/usr/lib/udev/rules.d`.)

## Why not do this in the app?

* connman only lets root or the `privileged` group connect services, and the
  Sailfish device user is in neither by default.
* configfs, usb-moded and the UDC are root-only.
* Addressing a network interface and listening on the DHCP port (UDP 67) need
  root; MirrorLink's other sockets (SSDP, HTTP, VNC) are opened by the
  application itself.

Keeping these in a tiny service with a few fixed jobs (and no generic "run
command") limits what the privilege can be used for. See also
[security.md](security.md).
