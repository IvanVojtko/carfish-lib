# USB transport

Wired Android Auto uses **Android Open Accessory (AOA)**: the car is the USB
host and switches the phone into accessory mode; AAP then runs over a pair of
bulk endpoints. Implementation: app side `UsbFfsTransport` + `UsbGadgetClient`,
root side `UsbGadget` (`include/carfish/system/usbgadget.h`).

## AOA on Android

1. The car sends AOA vendor control requests to the phone: 51 GET_PROTOCOL,
   52 SEND_STRING (manufacturer `Android`, model `Android Auto` or
   `Android Open Automotive Protocol`, description, version, URI, serial),
   53 START.
2. The kernel's `f_accessory` gadget function answers them; Android userspace
   then re-enumerates the phone as Google `18d1:2d00` (accessory) with one
   vendor interface and two bulk endpoints.
3. The app opens the accessory; the two endpoints are a plain byte stream.
   USB writes are unbuffered (one write per frame), reads up to 16 KiB.
4. The **head unit sends VERSION_REQUEST** first. There is no USB-specific
   preamble.

## Why a gadget switch is needed on Linux phones

On Sailfish OS devices (configfs gadget managed by usb-moded, Android-derived
kernel), `f_accessory` answers the AOA requests but **nothing re-enumerates the
phone as an accessory** — on Android that is userspace's job. The car then sees
no accessory interface and never sends AAP bytes; `/dev/usb_accessory` opens
fine but stays silent. (The chardev exists from boot, so opening it proves
nothing.)

The fix, reverse-engineered from
[cargadgetd](https://github.com/mrcyjanek/cargadgetd), is to rebuild the
configfs gadget ourselves as an accessory with a **FunctionFS** function, and
to run AAP over FunctionFS endpoints. `/dev/usb_accessory` is used only for the
AOA start ioctls.

## Root side: `UsbGadget`

Runs in the privileged helper (D-Bus `org.carfish.Usb1`, see
[dbus-helper.md](dbus-helper.md)). One attempt, in a worker thread:

1. **Discover** the gadget under `/sys/kernel/config/usb_gadget`, its first
   config and the UDC. If a previous run left the gadget as `18d1:2d00`
   (helper restarted mid-session), tear it down first.
2. **Stop usb-moded**, which would otherwise rewrite the gadget.
3. **Ask phase** — make the car's GET_PROTOCOL be answered: hide the other
   functions (a Hyundai head unit never sent START while an empty
   mass-storage function was visible: it took the phone for a USB stick), link
   `accessory.*` into the config, restore the device's **native** vendor id and
   always unbind / rebind the UDC so the car enumerates afresh. (After one
   failed session the vendor id stayed `0x18d1` until reboot and the car never
   re-handshook; every good start in the logs followed an unbind / rebind.)
4. **Wait for START**: poll `ACCESSORY_IS_START_REQUESTED` (`ioctl 0x4d07`) on
   `/dev/usb_accessory` for a 0 → 1 edge and read the model string
   (`0x41004d02`), which must be `Android Auto` or
   `Android Open Automotive Protocol`.
5. **Build the accessory gadget**: `idVendor 0x18d1`, `idProduct 0x2d00`, one
   FunctionFS function (`ffs.aa`, mounted at `/dev/usb-ffs/aa`) with one vendor
   interface FF/FF/00, bulk IN ep1 and bulk OUT ep2. Write the FunctionFS
   descriptors (v2 layout: header, `fs_count`, `hs_count`, then the full-speed
   and high-speed descriptors), keep ep0 open for the lifetime of the bind,
   bind the UDC, and hand the endpoint nodes to the device user. configfs
   resolves symlink targets against the process's working directory, so all
   links use **absolute** targets.
6. Emit `Ready(ffsDir)`.
7. **Restore** on `Stop()` or unplug: unbind, remove the accessory function,
   restore the vendor / product ids, restart usb-moded.

UDC writes are given 5 s: on some kernels an unbind blocks in the kernel, and
the helper must not hang with it. A worker that does not stop in time is
abandoned (it deletes itself when the kernel returns) and new attempts refuse
to start meanwhile.

The helper also watches the cable: kernel uevents wake a short poll of the UDC
state; "not attached" → "configured" outside its own gadget work is a **plug**
(`CablePlugged`), a lasting "not attached" an **unplug** (`CableUnplugged`).
Carfish uses these to start Android Auto automatically.

## App side: `UsbFfsTransport`

Opens `ep0`, `ep1` (IN, phone → car) and `ep2` (OUT, car → phone) in the
FunctionFS directory and:

* **ep0 pump** (thread): answers the car's GET_PROTOCOL on the new gadget with
  AOA version 2, stalls other control requests, and fails the session on
  DISABLE / SUSPEND / UNBIND once the car has started talking. Only one process
  may read ep0 events; the helper merely holds its own ep0 open.
* **reader** (thread): blocking reads of up to ~64 KiB from ep2.
* **writer** (thread): a FunctionFS write blocks until the car reads, so frames
  are queued and written in order from a thread — **one frame per write, one
  frame per USB transfer** ([aap-framing.md](aap-framing.md)). A frame whose
  length is a multiple of 512 is followed by a zero-length packet. The queue is
  capped at 8 MiB, and a write blocked for more than 8 s fails the session
  ("car stopped reading").
* `stop()` first gives the car up to 500 ms to take what is queued, and 200 ms
  to act on it: the last frame is the session's BYEBYE. Until 2027-01 the
  writer was stopped with it still queued, so the phone vanished in the middle
  of a session.
* `close()` does not wake a blocked FunctionFS read, so threads are interrupted
  with a private real-time signal (`SIGRTMIN + 7`) before they are joined.
* `takeStats()` reports bytes written, slow frames and the longest wait for the
  session's 10 s stats line.

## Kernel requirements

`CONFIG_USB_CONFIGFS_F_ACC` (for the AOA start ioctls), `CONFIG_USB_CONFIGFS_F_FS`
(FunctionFS) and a configfs gadget. Check with `zcat /proc/config.gz | grep -E 'F_ACC|F_FS'`
and `ls /sys/kernel/config/usb_gadget/*/functions`. `tools/usb-aoa-probe.sh`
records the uevents and gadget state while you plug into a car, without
changing anything.

Mainline kernels have no `f_accessory`; there the AOA control requests would
have to be answered from FunctionFS ep0 too (planned, [#46](https://github.com/IvanVojtko/carfish-lib/issues/46)).
