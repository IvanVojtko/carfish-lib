#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

class QDBusConnection;
class QDBusMessage;
class QDBusServiceWatcher;
class QObject;

// What the root-side USB gadget code shares: sysfs / configfs file helpers,
// timed UDC writes, and the rule that only one of the library's gadget
// sessions (Android Auto accessory, MirrorLink network) owns the phone's USB
// at a time. Private to carfish::system.
namespace carfish {
namespace gadgetutil {

bool writeFile(const QString &path, const QByteArray &data);
bool writeStr(const QString &path, const QString &value); // value + newline
QByteArray readFileRaw(const QString &path);
QString readTrim(const QString &path);

void runCmd(const QString &program, const QStringList &args, int timeoutMs = 10000);
QString cmdOutput(const QString &program, const QStringList &args, int timeoutMs = 3000);
bool serviceActive(const QString &unit);
bool serviceEnabled(const QString &unit);

// Writing a gadget's UDC file (bind / unbind) can block inside the kernel; seen
// in the field right after a car's AOA START on reconnect, which froze the
// worker for good (no log, no restore, usb-moded left stopped). The write is
// done on a throwaway thread and given up on after timeoutMs, so the caller can
// report and clean up instead. A write that never returns leaks its thread;
// while one is outstanding udcStuck() stays true and further writes are
// refused (they would only queue behind the same kernel lock).
enum class UdcResult { Ok, Failed, TimedOut };
UdcResult writeUdc(const QString &gadget, const QString &value, int timeoutMs, qint64 *tookMs);
bool udcStuck();

// Tests run the gadget code against a directory of plain files. With a test
// root set, every sysfs / configfs / dev path is looked up under it
// (sysPath), systemctl is played by the file <root>/usb-moded ("active" or
// "stopped"), nothing is mounted or chowned, and the long waits (scaledMs)
// are cut to a twentieth. Set it before any gadget object exists.
void setTestRoot(const QString &root);
QString testRoot();
QString sysPath(const char *absolutePath);
int scaledMs(int ms);

// The configfs gadget ("g1" when there is one), its first config and the
// first USB device controller; empty when there is none.
QString findGadget();
QString firstConfig(const QString &gadget);
QString firstUdc();
QString udcState(const QString &udc);

// What the phone sees on its USB port, for field logs: the role its controller
// is in ("device", "host", "none"; empty when the kernel has no role switch)
// and the powered USB supplies with the port type its charger detection chose,
// e.g. "primary_chg SDP" ("no USB power" when there is none). A port whose
// data lines are open (a charging-only cable or socket) is detected as SDP,
// the same as a computer or a car: only the bus state tells them apart.
QString usbRole();
QString usbPower();
// The selected entry of a power supply's usb_type file ("Unknown [SDP] DCP"
// gives "SDP"); empty when none is marked.
QString selectedUsbType(const QString &usbTypeFile);

// Follows the kernel log for what the USB controller, the gadget and the
// charger's port detection say while a session runs (the ring buffer on these
// phones holds a couple of minutes, so it is gone by the time a log is asked
// for). Needs root.
class KernelUsbLog
{
public:
    KernelUsbLog() = default;
    ~KernelUsbLog();
    KernelUsbLog(const KernelUsbLog &) = delete;
    KernelUsbLog &operator=(const KernelUsbLog &) = delete;

    void open();                 // from now on; no-op when /dev/kmsg cannot be read
    // The lines of interest since the last call, at most the remaining
    // allowance of them (the rest are counted).
    QStringList take();
    void allow(int lines) { m_allowance = lines; }
    int dropped() const { return m_dropped; }

    // True for a kernel log line (the text after the "prefix;") that says
    // something about the USB connection, and is not one of the lines that
    // repeat every few seconds whatever happens.
    static bool ofInterest(const QString &line);

private:
    int m_fd = -1;
    int m_allowance = 0;
    int m_dropped = 0;
};

// One gadget session at a time. claim() is false while another one holds the
// gadget; claimedBy() names it for the user ("Android Auto", "MirrorLink").
//
// A session may leave the phone switched after it ends: Android Auto stays
// the car's accessory until the cable is out (usbgadget.cpp). Whoever claims
// the gadget next gets the normal USB back first, through the unpark hook,
// unless it says it takes what was left over itself (keepParked).
bool claim(const char *who, bool keepParked = false);
void setUnparkHook(void (*hook)());
void release();
QString claimedBy();
// The sessions' own unbinds and rebinds look like a cable being replugged:
// noteWork() marks one, msSinceWork() tells the cable watch how long ago
// (a large number when never).
void noteWork();
qint64 msSinceWork();

// A gadget session belongs to the D-Bus client that started it: a client that
// crashes or is killed cannot call Stop(), and the phone would stay switched
// (usb-moded stopped) until the next session. newClientWatch() makes a watcher
// that reports a watched client leaving `bus` (serviceUnregistered);
// watchClient() points it at the caller of a method, and is false when that
// caller has left the bus already. unwatchClient() is for a regular Stop().
QDBusServiceWatcher *newClientWatch(const QDBusConnection &bus, QObject *parent);
bool watchClient(QDBusServiceWatcher *watch, const QDBusMessage &caller);
void unwatchClient(QDBusServiceWatcher *watch);
// Whether `watch` follows a client other than the caller: the session that
// runs is somebody else's.
bool watchesOther(const QDBusServiceWatcher *watch, const QDBusMessage &caller);

// Asks the application's check (carfish/system/callercheck.h) about a method
// call. False: refused; the caller has its error reply and the method must
// return without doing anything.
bool callerAllowed(const QDBusConnection &bus, const QDBusMessage &call);
// Answers a method call with an error instead of the empty reply.
void refuse(const QDBusConnection &bus, const QDBusMessage &call, const QString &reason);

} // namespace gadgetutil
} // namespace carfish
