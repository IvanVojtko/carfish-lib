#include "carfish/system/usbgadget.h"

#include "gadgetutil_p.h"

#include <QDBusMessage>
#include <QDBusServiceWatcher>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QRegExp>
#include <QTimer>
#include <QProcess>
#include <QSocketNotifier>

#include <QDebug>
#include <QPointer>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <thread>
#include <fcntl.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/netlink.h>
#include <sys/socket.h>

namespace carfish {

// File helpers, timed UDC writes and the one-session-at-a-time claim are
// shared with the MirrorLink gadget (gadgetutil_p.h).
using namespace gadgetutil;

// ---- f_accessory ioctls (linux drivers/usb/gadget/function/f_accessory.h) ----
// _IOW('M', n, char[256]) for the strings, _IO('M', 7) for the start flag.
static constexpr unsigned long ACCESSORY_GET_STRING_MANUFACTURER = 0x41004d01UL;
static constexpr unsigned long ACCESSORY_GET_STRING_MODEL = 0x41004d02UL;
static constexpr unsigned long ACCESSORY_GET_STRING_DESCRIPTION = 0x41004d03UL;
static constexpr unsigned long ACCESSORY_GET_STRING_VERSION = 0x41004d04UL;
static constexpr unsigned long ACCESSORY_GET_STRING_URI = 0x41004d05UL;
static constexpr unsigned long ACCESSORY_GET_STRING_SERIAL = 0x41004d06UL;
static constexpr unsigned long ACCESSORY_IS_START_REQUESTED = 0x00004d07UL;

static const char *kAccessoryDev = "/dev/usb_accessory";
static const char *kGadgetRoot = "/sys/kernel/config/usb_gadget";
static const char *kUdcClass = "/sys/class/udc";
static const char *kDefaultFfsDir = "/dev/usb-ffs/aa";

// The phone's own USB vendor id. Our accessory gadget is 18d1:2d00, and
// usb-moded only ever rewrites idProduct, never idVendor, so a session that
// ended without a clean restore (or a quick second attempt that snapshotted our
// own 18d1 as "the original") left the phone presenting as Google 18d1 until
// reboot. The ask phase then took the "18d1 answers GET_PROTOCOL directly"
// shortcut and no longer reconnected to the car, and cars stopped starting
// Android Auto (seen with a Hyundai i30N and a Ford). Source of truth: the
// Android vendor property (MediaTek: vendor.usb.vid=0x0E8D), else the first
// non-18d1 id this helper saw on the gadget.
static bool isGoogleVendor(const QString &id)
{
    return id.contains(QLatin1String("18d1"), Qt::CaseInsensitive);
}

static QString nativeVendor(const QString &gadget)
{
    static QMutex mu;
    static QString cached;
    QMutexLocker lock(&mu);
    if (cached.isEmpty()) {
        const QString prop = cmdOutput(QStringLiteral("getprop"), { QStringLiteral("vendor.usb.vid") });
        if (QRegExp(QStringLiteral("0x[0-9a-fA-F]{4}")).exactMatch(prop))
            cached = prop;
    }
    if (cached.isEmpty()) {
        const QString cur = readTrim(gadget + QStringLiteral("/idVendor"));
        if (!cur.isEmpty() && !isGoogleVendor(cur))
            cached = cur;
    }
    return cached;
}

// Undo our 18d1 vendor id if it is still on the gadget. Returns a log line
// when something was done (empty when the id was already right / unknown).
static QString restoreNativeVendor(const QString &gadget)
{
    const QString native = nativeVendor(gadget);
    const QString cur = readTrim(gadget + QStringLiteral("/idVendor"));
    if (native.isEmpty() || cur.isEmpty() || !isGoogleVendor(cur) || isGoogleVendor(native))
        return QString();
    if (!writeStr(gadget + QStringLiteral("/idVendor"), native))
        return QStringLiteral("usb: could not put back the phone's USB vendor id %1 (still %2)").arg(native, cur);
    return QStringLiteral("usb: put back the phone's USB vendor id %1 (an earlier session left it as %2)")
        .arg(native, cur);
}

using LogFn = std::function<void(const QString &)>;

// Bind (udc = controller name) or unbind (udc empty) the gadget with a 5 s
// limit, logging slow or stuck writes. False when it failed or got stuck.
static bool setUdcLogged(const QString &gadget, const QString &udc, const char *why, const LogFn &log, bool *stuck)
{
    const QString what = udc.isEmpty() ? QStringLiteral("unbind") : QStringLiteral("bind");
    qint64 took = 0;
    const UdcResult r = writeUdc(gadget, udc, 5000, &took);
    if (r == UdcResult::TimedOut) {
        *stuck = true;
        log(QStringLiteral("usb: UDC %1 (%2) is stuck in the kernel (no return after %3 ms); "
                           "unplug the USB cable, or reboot the phone if that does not help")
                .arg(what, QLatin1String(why)).arg(took));
        return false;
    }
    if (took > 1000)
        log(QStringLiteral("usb: UDC %1 (%2) took %3 ms").arg(what, QLatin1String(why)).arg(took));
    if (r == UdcResult::Failed) {
        log(QStringLiteral("usb: UDC %1 (%2) failed (%3)")
                .arg(what, QLatin1String(why), udc.isEmpty() ? QStringLiteral("not bound?") : udc));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// The accessory gadget, and what it takes to undo it
// ---------------------------------------------------------------------------
namespace {
struct AccessoryState
{
    QString gadget, config, udc, ffsDir;
    int ep0 = -1;                 // open for as long as the accessory is bound
    QByteArray savedVendor, savedProduct;
    bool usbModedStopped = false;
    bool udcStuck = false;
};
} // namespace

// Off the bus and out of the gadget; usb-moded is not touched.
static void takeDownAccessory(AccessoryState &s, const LogFn &log)
{
    // If the UDC is stuck in the kernel, skip the unbind (it would only queue
    // behind it).
    if (!s.udcStuck)
        setUdcLogged(s.gadget, QString(), "restore", log, &s.udcStuck);
    QThread::msleep(150);
    if (s.ep0 >= 0) {
        ::close(s.ep0); // releases FunctionFS so the mount can go
        s.ep0 = -1;
    }
    if (!s.config.isEmpty())
        ::unlink((s.gadget + QStringLiteral("/configs/") + s.config + QStringLiteral("/ffs.aa")).toLocal8Bit().constData());
    if (!s.ffsDir.isEmpty() && testRoot().isEmpty())
        ::umount2(s.ffsDir.toLocal8Bit().constData(), MNT_DETACH);
    ::rmdir((s.gadget + QStringLiteral("/functions/ffs.aa")).toLocal8Bit().constData());
    // Put identity back (belt and suspenders; usb-moded rewrites it on restart).
    if (!s.savedVendor.isEmpty())
        writeFile(s.gadget + QStringLiteral("/idVendor"), s.savedVendor);
    if (!s.savedProduct.isEmpty())
        writeFile(s.gadget + QStringLiteral("/idProduct"), s.savedProduct);
    const QString fixed = restoreNativeVendor(s.gadget);
    if (!fixed.isEmpty())
        log(fixed);
}

// Hand the gadget back to usb-moded, which rebuilds its own charging/MTP mode.
static void resumeUsbModed(AccessoryState &s, const LogFn &log)
{
    if (!s.usbModedStopped)
        return;
    runCmd(QStringLiteral("systemctl"), { QStringLiteral("restart"), QStringLiteral("usb-moded") });
    s.usbModedStopped = false;
    log(QStringLiteral("usb: restarted usb-moded"));
}

// A session that ended with the cable still in leaves the phone the car's
// accessory, as an Android phone stays one until it is unplugged. Handing the
// port back to usb-moded there made the phone arrive at the car as a plain
// USB device once more; the car asked it for Android Auto, the kernel said
// yes with nobody waiting, and a Bosch head unit (Suzuki) never asked again,
// until it was restarted with the cable out. What is parked here is taken
// over by the next session, or undone when the cable goes (UsbGadget) or
// another gadget session wants the port (the claim's unpark hook).
static QMutex g_parkMutex;
static bool g_hasParked = false;
static AccessoryState g_parked;
static LogFn g_parkLog;

static void setParked(const AccessoryState &s)
{
    QMutexLocker lock(&g_parkMutex);
    g_parked = s;
    g_hasParked = true;
}

static bool takeParked(AccessoryState *s)
{
    QMutexLocker lock(&g_parkMutex);
    if (!g_hasParked)
        return false;
    *s = g_parked;
    g_hasParked = false;
    return true;
}

static bool hasParked()
{
    QMutexLocker lock(&g_parkMutex);
    return g_hasParked;
}

// The caller holds the gadget claim.
static void restoreParked()
{
    AccessoryState s;
    if (!takeParked(&s))
        return;
    LogFn say;
    {
        QMutexLocker lock(&g_parkMutex);
        say = g_parkLog;
    }
    if (!say)
        say = [](const QString &l) { qInfo().noquote() << l; };
    say(QStringLiteral("usb: the phone gets its normal USB back (it had stayed the car's accessory)"));
    noteWork();
    takeDownAccessory(s, say);
    resumeUsbModed(s, say);
    noteWork();
}

namespace {
// The cable went while the phone was parked as an accessory.
class Unparker : public QThread
{
public:
    using QThread::QThread;

protected:
    void run() override
    {
        // Busy: a new session has the gadget and took the accessory over, or
        // another gadget session undid it through the claim's hook.
        if (!claim("Android Auto", true))
            return;
        restoreParked();
        release();
    }
};
} // namespace

// ---------------------------------------------------------------------------
// UsbGadgetWorker
// ---------------------------------------------------------------------------
bool UsbGadgetWorker::setUdc(const QString &gadget, const QString &udc, const char *why)
{
    return setUdcLogged(gadget, udc, why, [this](const QString &l) { emit log(l); }, &m_udcStuck);
}

UsbGadgetWorker::UsbGadgetWorker(const QString &deviceUser, QObject *parent)
    : QThread(parent)
{
    // The unprivileged app runs as the device user; resolve it so we can hand
    // the FunctionFS endpoint nodes over after we build the gadget as root.
    if (struct passwd *pw = getpwnam(deviceUser.toLocal8Bit().constData())) {
        m_uid = int(pw->pw_uid);
        m_gid = int(pw->pw_gid);
    } else {
        m_uid = 100000; // Sailfish default device user
        m_gid = 100000;
    }
}

QString UsbGadgetWorker::findGadget()
{
    QDir root(sysPath(kGadgetRoot));
    if (!root.exists())
        return QString();
    const QStringList entries = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (entries.contains(QStringLiteral("g1")))
        return root.filePath(QStringLiteral("g1"));
    return entries.isEmpty() ? QString() : root.filePath(entries.first());
}

QString UsbGadgetWorker::firstUdc()
{
    QDir d(sysPath(kUdcClass));
    const QStringList e = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    return e.isEmpty() ? QString() : e.first();
}

QString UsbGadgetWorker::firstConfig(const QString &gadget)
{
    QDir d(gadget + QStringLiteral("/configs"));
    const QStringList e = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (e.contains(QStringLiteral("c.1")))
        return QStringLiteral("c.1");
    if (e.contains(QStringLiteral("b.1")))
        return QStringLiteral("b.1");
    return e.isEmpty() ? QString() : e.first();
}

QString UsbGadgetWorker::accessoryFunction(const QString &gadget)
{
    QDir d(gadget + QStringLiteral("/functions"));
    const QStringList fns = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &fn : fns) {
        if (fn.startsWith(QStringLiteral("accessory.")))
            return fn;
    }
    // Create the instance (the kernel registers it on mkdir when f_accessory
    // is built in). From here on the kernel answers a car's AOA requests at
    // any time, session or not; where the function is there from boot (most
    // Android-based kernels), it always did.
    const QString name = QStringLiteral("accessory.gs2");
    if (QDir().mkpath(gadget + QStringLiteral("/functions/") + name)) {
        emit log(QStringLiteral("usb: made the accessory function %1 (the phone had none until now)").arg(name));
        return name;
    }
    return QString();
}

void UsbGadgetWorker::linkAskAccessory(const QString &gadget, const QString &config, const QString &udc)
{
    // Make the car's AOA GET_PROTOCOL be answered, then reconnect so the car
    // sees the phone arrive fresh and runs the AOA handshake while we watch.
    // On vendor 0x18d1 kernels the device setup hook already answers
    // (cargadgetd's finding on the Jolla C2); elsewhere the accessory function
    // must be linked into the config (e.g. MediaTek 0e8d).
    //
    // Always reconnect, 18d1 or not: by the time we run, the car has usually
    // already enumerated the phone (and given up on it), and stopping
    // usb-moded may have taken the gadget off the bus entirely. Every car
    // start we have seen came right after this unbind/rebind; without it the
    // car either never sent START (Hyundai i30N) or only a stale one (Ford).
    const QString vendor = readTrim(gadget + QStringLiteral("/idVendor"));
    const QString product = readTrim(gadget + QStringLiteral("/idProduct"));
    const bool bound = !readTrim(gadget + QStringLiteral("/UDC")).isEmpty();
    emit log(QStringLiteral("usb: gadget id %1:%2, %3")
                 .arg(vendor, product, bound ? QStringLiteral("on the bus") : QStringLiteral("off the bus")));

    QString fn, link;
    if (isGoogleVendor(vendor)) {
        emit log(QStringLiteral("usb: vendor 0x18d1 answers AOA GET_PROTOCOL directly; no accessory link"));
    } else {
        fn = accessoryFunction(gadget);
        if (!fn.isEmpty())
            link = gadget + QStringLiteral("/configs/") + config + QLatin1Char('/') + fn;
    }

    if (bound && !setUdc(gadget, QString(), "reconnect for AOA"))
        return;
    QThread::msleep(150);
    if (!link.isEmpty() && !QFileInfo::exists(link)) {
        // configfs resolves the symlink target against the process CWD, so use
        // an ABSOLUTE target (a relative one fails with ENOENT since the
        // helper's CWD is not the gadget dir, and chdir() is unsafe with the
        // D-Bus main thread).
        const QByteArray fnTarget = (gadget + QStringLiteral("/functions/") + fn).toLocal8Bit();
        if (::symlink(fnTarget.constData(), link.toLocal8Bit().constData()) != 0 && errno != EEXIST)
            emit log(QStringLiteral("usb: link accessory failed: %1").arg(QString::fromLocal8Bit(strerror(errno))));
        else
            emit log(QStringLiteral("usb: linked %1 so the car's GET_PROTOCOL is answered").arg(fn));
    }
    m_askOurs = !link.isEmpty() && QFileInfo::exists(link);
    if (m_askOurs) {
        // Show the car ONLY the accessory interface while we wait. usb-moded's
        // charging mode is an empty mass-storage function (0AFE), and some head
        // units (Hyundai i30N: no AOA START in 5 tries) take a device with a
        // storage interface for a USB stick and never try Android Auto on it.
        // An Android phone in charging mode shows a vendor-specific interface
        // (MTP), which this resembles. restore() restarts usb-moded, which
        // rebuilds its own functions.
        const QString cfgDir = gadget + QStringLiteral("/configs/") + config;
        QStringList hidden;
        for (const QString &name : QDir(cfgDir).entryList(QDir::NoDotAndDotDot | QDir::System | QDir::Files | QDir::Dirs)) {
            const QString p = cfgDir + QLatin1Char('/') + name;
            if (name != fn && QFileInfo(p).isSymLink() && ::unlink(p.toLocal8Bit().constData()) == 0)
                hidden << name;
        }
        if (!hidden.isEmpty())
            emit log(QStringLiteral("usb: showing the car only the accessory interface (hid %1)")
                         .arg(hidden.join(QStringLiteral(", "))));
    }
    if (setUdc(gadget, udc, "reconnect for AOA"))
        emit log(QStringLiteral("usb: reconnected to the car"));
}

static int ioctlStart(int fd)
{
    if (!testRoot().isEmpty()) // a file with 0 or 1 in it
        return readTrim(sysPath(kAccessoryDev)).toInt();
    const long r = ::ioctl(fd, ACCESSORY_IS_START_REQUESTED);
    return r < 0 ? -1 : int(r);
}

static QString ioctlString(int fd, unsigned long req)
{
    if (!testRoot().isEmpty())
        return req == ACCESSORY_GET_STRING_MODEL ? readTrim(sysPath(kAccessoryDev) + QStringLiteral(".model"))
                                                 : QString();
    char buf[256];
    ::memset(buf, 0, sizeof(buf));
    if (::ioctl(fd, req, buf) < 0)
        return QString();
    buf[sizeof(buf) - 1] = 0;
    return QString::fromLatin1(buf);
}

static bool isAndroidAuto(const QString &model)
{
    return model == QLatin1String("Android Open Automotive Protocol")
        || model == QLatin1String("Android Auto");
}

// The car's START can be there already when a session begins: the kernel
// answers the AOA requests of any car the phone is plugged into, waited for
// or not, and the accessory never came. Linking the accessory function for
// the ask phase clears the flag, so look before the gadget is touched.
void UsbGadgetWorker::noteEarlierStart()
{
    m_askedEarlier = false;
    const int fd = ::open(sysPath(kAccessoryDev).toLocal8Bit().constData(), O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return;
    const int flag = ioctlStart(fd);
    const QString model = ioctlString(fd, ACCESSORY_GET_STRING_MODEL);
    ::close(fd);
    if (flag != 1)
        return;
    const QString bus = readTrim(QStringLiteral("%1/%2/state").arg(sysPath(kUdcClass), m_udc));
    m_askedEarlier = isAndroidAuto(model);
    emit log(QStringLiteral("usb: a car asked for \"%1\" before Carfish was waiting (the phone said yes and "
                            "never became its accessory); bus state now: %2")
                 .arg(model, bus.isEmpty() ? QStringLiteral("unknown") : bus));
}

// The bus also reads "not attached" for the first tenths of a second after a
// bind, before the car has reset the port: give it that long.
bool UsbGadgetWorker::cableAttached() const
{
    const QString path = QStringLiteral("%1/%2/state").arg(sysPath(kUdcClass), m_udc);
    QElapsedTimer t;
    t.start();
    for (;;) {
        const QString st = readTrim(path);
        if (st.isEmpty())
            return false;
        if (st != QLatin1String("not attached"))
            return true;
        if (t.elapsed() > 500)
            return false;
        QThread::msleep(50);
    }
}

UsbGadgetWorker::Asked UsbGadgetWorker::waitForStart(QString *model, QString *serial, int unaskedAfterMs)
{
    // Poll ACCESSORY_IS_START_REQUESTED for a 0->1 edge. GET_PROTOCOL clears
    // the flag and the host sends START right after, which is the edge we want.
    // A flag already latched when we open is stale (left over from unplug); we
    // prime on it and wait for the next exchange. Fast 2 ms sampling at first
    // (the edge is brief) then back off so a charger does not spin the CPU.
    int prev = 0;
    bool primed = false;
    bool staleAtPrime = false;
    QElapsedTimer sinceOpen;
    sinceOpen.start();
    QElapsedTimer total;
    total.start();
    const qint64 kMaxWaitMs = scaledMs(90000);   // never loop forever; give up and report
    const qint64 kStaleGraceMs = scaledMs(6000); // accept a latched start after this if Android Auto
    const qint64 kPlainMs = scaledMs(10000);     // set up without a start: the car took us for a plain device
    auto accept = [&](int f, const char *via) -> bool {
        const QString m = ioctlString(f, ACCESSORY_GET_STRING_MODEL);
        const QString s = ioctlString(f, ACCESSORY_GET_STRING_SERIAL);
        if (isAndroidAuto(m)) {
            *model = m;
            *serial = s;
            emit log(QStringLiteral("usb: AOA start (%1) model=\"%2\"").arg(QLatin1String(via), m));
            return true;
        }
        emit log(QStringLiteral("usb: AOA start for model \"%1\" is not Android Auto").arg(m));
        return false;
    };
    // What the car does on the bus while we wait, for field logs: the UDC
    // state (attached / addressed / configured / suspended) and the kernel's
    // USB gadget lines (read live from /dev/kmsg; the ring buffer on these
    // phones only holds a couple of minutes, so it is gone by log-fetch time).
    const QString udcState = QStringLiteral("%1/%2/state").arg(sysPath(kUdcClass), m_udc);
    QString lastState;
    QStringList stateTrail;
    int kmsg = testRoot().isEmpty() ? ::open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC) : -1;
    if (kmsg >= 0)
        ::lseek(kmsg, 0, SEEK_END);
    int kmsgLines = 0, kmsgSpam = 0;
    QElapsedTimer diagTick;
    diagTick.start();
    auto pumpDiag = [&] {
        const QString st = readTrim(udcState);
        if (!st.isEmpty() && st != lastState) {
            stateTrail << QStringLiteral("%1 @%2s").arg(st).arg(total.elapsed() / 1000.0, 0, 'f', 1);
            if (stateTrail.size() <= 12)
                emit log(QStringLiteral("usb: bus state %1 (%2 s)").arg(st).arg(total.elapsed() / 1000.0, 0, 'f', 1));
            lastState = st;
        }
        if (kmsg < 0)
            return;
        char buf[1024];
        for (;;) {
            const ssize_t n = ::read(kmsg, buf, sizeof(buf) - 1);
            if (n <= 0)
                break; // EAGAIN (nothing new) or EPIPE (overrun; next read resyncs)
            buf[n] = 0;
            QString rec = QString::fromLatin1(buf).trimmed();
            const int semi = rec.indexOf(QLatin1Char(';'));
            if (semi >= 0)
                rec = rec.mid(semi + 1);
            const QString low = rec.toLower();
            const bool usb = low.contains(QLatin1String("mtu3")) || low.contains(QLatin1String("acc_"))
                || low.contains(QLatin1String("accessory")) || low.contains(QLatin1String("android_work"))
                || low.contains(QLatin1String("gadget")) || low.contains(QLatin1String("configfs"))
                || low.contains(QLatin1String("usb"));
            // charge_info_status: a Sony Xperia's battery line, every 5 s.
            if (!usb || low.contains(QLatin1String("wlan")) || low.contains(QLatin1String("conninfra"))
                || low.contains(QLatin1String("charge_info_status")))
                continue;
            if (low.contains(QLatin1String("suspend_common")) || low.contains(QLatin1String("resume_common"))) {
                ++kmsgSpam; // mtu3 runtime-PM chatter, just count it
                continue;
            }
            if (kmsgLines++ < 40)
                emit log(QStringLiteral("usb: kernel: %1").arg(rec.left(200)));
        }
    };
    auto closeDiag = [&] {
        if (kmsg >= 0)
            ::close(kmsg);
        kmsg = -1;
        if (kmsgLines > 40)
            emit log(QStringLiteral("usb: kernel: (%1 more USB lines not shown)").arg(kmsgLines - 40));
        if (kmsgSpam)
            emit log(QStringLiteral("usb: kernel: %1 controller suspend/resume lines").arg(kmsgSpam));
        if (stateTrail.size() > 12)
            emit log(QStringLiteral("usb: bus states: %1").arg(stateTrail.join(QStringLiteral(", "))));
    };
    struct DiagGuard { std::function<void()> f; ~DiagGuard() { f(); } } diagGuard{ closeDiag };

    // A car that sets the phone up (bus "configured") without starting Android
    // Auto has taken it for a plain USB device. A Ford SYNC 4 did that for a
    // minute after a wireless attempt, then started Android Auto at once on a
    // replug. So after 10 s configured, leave the bus and come back, as a
    // replug would; at most 3 times.
    QElapsedTimer configuredFor;
    int represents = 0;
    // What the car did in that time, as far as the accessory driver shows:
    // the car's GET_PROTOCOL wipes the strings of the session before, its
    // SEND_STRINGs set them, and only its START raises the flag.
    bool modelKnown = false;
    QString modelAtPrime, modelNow;
    QElapsedTimer modelTick;
    bool saidSilence = false;
    auto silence = [&]() -> QString {
        QString did;
        if (!modelKnown)
            did = QStringLiteral("what it asked the phone cannot be told");
        else if (modelNow.isEmpty() && modelAtPrime.isEmpty())
            did = QStringLiteral("it sent no accessory start (whether it asked for the phone's accessory protocol "
                                 "version cannot be told)");
        else if (modelNow.isEmpty())
            did = QStringLiteral("it asked for the phone's accessory protocol version and went no further");
        else if (modelNow == modelAtPrime)
            did = QStringLiteral("it did not ask for the phone's accessory protocol version, as far as the phone "
                                 "can tell");
        else
            did = QStringLiteral("it named \"%1\" and sent no start").arg(modelNow);
        return QStringLiteral("usb: the car set the phone up as a plain USB device and has not started Android "
                              "Auto in %1 s: %2")
            .arg(configuredFor.elapsed() / 1000.0, 0, 'f', 1)
            .arg(did);
    };
    // Without the start flag a car that asks looks just like one that never
    // does, so the log must say when the flag can't be read.
    int lastErrno = 0;
    auto noteUnreadable = [&](const char *what, int err) {
        if (err == lastErrno)
            return;
        lastErrno = err;
        emit log(QStringLiteral("usb: cannot tell whether the car asks for Android Auto: %1 %2: %3")
                     .arg(QLatin1String(what), QLatin1String(kAccessoryDev), QString::fromLocal8Bit(strerror(err))));
    };
    while (!m_stop.load()) {
        if (diagTick.elapsed() >= 100) {
            diagTick.restart();
            pumpDiag();
            if (lastState != QLatin1String("configured")) {
                configuredFor.invalidate();
            } else if (!configuredFor.isValid()) {
                configuredFor.start();
            } else if (unaskedAfterMs > 0 && configuredFor.elapsed() > unaskedAfterMs) {
                // The caller comes to the car as an accessory without its start.
                emit log(silence());
                return Asked::TryUnasked;
            } else if (configuredFor.elapsed() > kPlainMs && represents < 3 && !m_udc.isEmpty()) {
                ++represents;
                if (!saidSilence)
                    emit log(silence());
                saidSilence = true;
                configuredFor.invalidate();
                emit log(QStringLiteral("usb: the car set the phone up as a plain USB device without starting "
                                        "Android Auto in 10 s; reconnecting to it like a replug (%1 of 3)")
                             .arg(represents));
                if (setUdc(m_gadget, QString(), "re-present for AOA")) {
                    QThread::msleep(scaledMs(1500));
                    setUdc(m_gadget, m_udc, "re-present for AOA");
                }
                lastState.clear(); // log the new bus states
                continue;
            }
        }
        if (total.elapsed() > kMaxWaitMs) {
            emit log(QStringLiteral("usb: no Android Auto start within %1 s; giving up").arg(kMaxWaitMs / 1000));
            return Asked::No;
        }
        const int fd = ::open(sysPath(kAccessoryDev).toLocal8Bit().constData(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            // Node not present yet (no cable / f_accessory not active). Wait.
            noteUnreadable("open", errno);
            QThread::msleep(250);
            continue;
        }
        const int cur = ioctlStart(fd);
        if (cur < 0) {
            noteUnreadable("ioctl on", errno);
            ::close(fd);
            QThread::msleep(250);
            continue;
        }
        lastErrno = 0;
        if (!primed || !modelTick.isValid() || modelTick.elapsed() > 500) {
            modelNow = ioctlString(fd, ACCESSORY_GET_STRING_MODEL);
            if (!primed)
                modelAtPrime = modelNow;
            modelKnown = true;
            modelTick.start();
        }
        if (!primed) {
            primed = true;
            prev = cur;
            staleAtPrime = (cur == 1);
            if (staleAtPrime)
                emit log(QStringLiteral("usb: AOA start already pending; confirming the current car"));
            ::close(fd);
        } else if (prev == 0 && cur == 1) {
            // Fresh 0->1 edge: the car just completed the AOA handshake.
            const bool ok = accept(fd, "edge");
            ::close(fd);
            prev = cur;
            if (ok)
                return Asked::Yes;
        } else if (staleAtPrime && cur == 1 && sinceOpen.elapsed() > kStaleGraceMs) {
            // The flag was latched when we started and no fresh edge has come (the
            // gadget was already an accessory, so the car did not re-handshake).
            // If the car wants Android Auto, honour the latched start rather than
            // wait forever.
            const bool ok = accept(fd, "latched");
            ::close(fd);
            if (ok)
                return Asked::Yes;
            staleAtPrime = false; // not Android Auto; fall back to edge detection
        } else {
            prev = cur;
            ::close(fd);
        }
        const bool fast = (cur == 1) || sinceOpen.elapsed() < 5000;
        // (A test reads files where this asks the driver: less often.)
        QThread::msleep(fast ? (testRoot().isEmpty() ? 2 : 10) : 250);
    }
    return Asked::No;
}

// FunctionFS V2 descriptor + strings blobs (matches cargadgetd / ffs-test.c).
static QByteArray buildAccessoryDescriptors()
{
    auto iface = []() -> QByteArray {
        return QByteArray::fromRawData("\x09\x04\x00\x00\x02\xff\xff\x00\x01", 9);
    };
    auto ep = [](unsigned char addr, quint16 maxPkt) -> QByteArray {
        QByteArray b(7, '\0');
        b[0] = 7;              // bLength
        b[1] = 0x05;           // ENDPOINT
        b[2] = char(addr);     // bEndpointAddress
        b[3] = 0x02;           // bmAttributes = BULK
        b[4] = char(maxPkt & 0xff);
        b[5] = char((maxPkt >> 8) & 0xff);
        b[6] = 0;              // bInterval
        return b;
    };
    QByteArray fs = iface();
    fs.append(ep(0x81, 64));   // ep1 IN
    fs.append(ep(0x02, 64));   // ep2 OUT
    QByteArray hs = iface();
    hs.append(ep(0x81, 512));
    hs.append(ep(0x02, 512));

    auto le32 = [](quint32 v) -> QByteArray {
        QByteArray b(4, '\0');
        b[0] = char(v & 0xff);
        b[1] = char((v >> 8) & 0xff);
        b[2] = char((v >> 16) & 0xff);
        b[3] = char((v >> 24) & 0xff);
        return b;
    };
    QByteArray body;
    body.append(QByteArray(12, '\0')); // header filled below
    body.append(le32(3));              // fs descriptor count
    body.append(le32(3));              // hs descriptor count
    body.append(fs);
    body.append(hs);
    // header: magic (V2=3), length, flags (HAS_FS=1 | HAS_HS=2 = 3)
    QByteArray hdr = le32(3) + le32(quint32(body.size())) + le32(3);
    body.replace(0, 12, hdr);
    return body;
}

static QByteArray buildStrings()
{
    const QByteArray str = QByteArrayLiteral("Android Accessory Interface");
    auto le32 = [](quint32 v) -> QByteArray {
        QByteArray b(4, '\0');
        b[0] = char(v & 0xff);
        b[1] = char((v >> 8) & 0xff);
        b[2] = char((v >> 16) & 0xff);
        b[3] = char((v >> 24) & 0xff);
        return b;
    };
    QByteArray inner;
    inner.append(char(0x09)); // lang 0x0409 LE
    inner.append(char(0x04));
    inner.append(str);
    inner.append('\0');

    QByteArray body;
    body.append(le32(2));   // STRINGS_MAGIC
    body.append(le32(0));   // length (filled below)
    body.append(le32(1));   // str_count
    body.append(le32(1));   // lang_count
    body.append(inner);
    body.replace(4, 4, le32(quint32(body.size())));
    return body;
}

bool UsbGadgetWorker::writeFfsDescriptors(const QString &ffsDir, QString *err)
{
    const QString ep0 = ffsDir + QStringLiteral("/ep0");
    m_ep0 = ::open(ep0.toLocal8Bit().constData(), O_RDWR | O_CLOEXEC);
    if (m_ep0 < 0) {
        *err = QStringLiteral("open %1: %2").arg(ep0, QString::fromLocal8Bit(strerror(errno)));
        return false;
    }
    const QByteArray desc = buildAccessoryDescriptors();
    if (::write(m_ep0, desc.constData(), desc.size()) != desc.size()) {
        *err = QStringLiteral("write descriptors: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        ::close(m_ep0);
        m_ep0 = -1;
        return false;
    }
    const QByteArray strs = buildStrings();
    if (::write(m_ep0, strs.constData(), strs.size()) != strs.size()) {
        *err = QStringLiteral("write strings: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        ::close(m_ep0);
        m_ep0 = -1;
        return false;
    }
    return true; // keep m_ep0 open for the bind lifetime
}

void UsbGadgetWorker::exposeEndpoints(const QString &ffsDir)
{
    // Open a path for the unprivileged app: o+rx on the dir chain, and
    // chown/chmod the ep nodes. ep1/ep2 appear slightly after the descriptors.
    for (QString p = ffsDir; p != QStringLiteral("/") && !p.isEmpty();) {
        ::chmod(p.toLocal8Bit().constData(), 0755);
        const int slash = p.lastIndexOf(QLatin1Char('/'));
        if (slash <= 0)
            break;
        p = p.left(slash);
    }
    for (const char *name : { "ep0", "ep1", "ep2" }) {
        const QString p = ffsDir + QLatin1Char('/') + QLatin1String(name);
        ::chmod(p.toLocal8Bit().constData(), 0660);
        if (testRoot().isEmpty() && ::chown(p.toLocal8Bit().constData(), uid_t(m_uid), gid_t(m_gid)) != 0)
            emit log(QStringLiteral("usb: chown %1: %2").arg(p, QString::fromLocal8Bit(strerror(errno))));
    }
}

bool UsbGadgetWorker::buildAccessoryGadget(const QString &gadget, const QString &config,
                                           const QString &udc, QString *ffsDir, QString *err)
{
    const QString cfgDir = gadget + QStringLiteral("/configs/") + config;

    // Snapshot identity for restore.
    // Never take our own 18d1:2d00 as "the original" (a quick retry did, and
    // restore then wrote 18d1 back for good); the vendor id is put back from
    // nativeVendor() in restore() anyway.
    if (!readTrim(gadget + QStringLiteral("/idProduct")).contains(QLatin1String("2d00"))) {
        m_savedVendor = readFileRaw(gadget + QStringLiteral("/idVendor"));
        m_savedProduct = readFileRaw(gadget + QStringLiteral("/idProduct"));
    }

    // Drop the pullup immediately so the host sees us leave the bus inside the
    // AOA exchange, then re-shape the gadget. Each step is logged so a field
    // log shows exactly where a failed switch stopped.
    emit log(QStringLiteral("usb: switching gadget: unbinding from the car"));
    if (!setUdc(gadget, QString(), "leave bus for accessory switch")) {
        *err = QStringLiteral("unbind UDC stuck or failed");
        return false;
    }
    QThread::msleep(100);

    // Remove every function symlink from the config (we want ONLY our ffs iface;
    // a leftover accessory/rndis interface makes the car configure USB without
    // sending the version request on the FunctionFS pipe).
    QDir cfg(cfgDir);
    for (const QString &name : cfg.entryList(QDir::NoDotAndDotDot | QDir::System | QDir::Files | QDir::Dirs)) {
        const QString p = cfgDir + QLatin1Char('/') + name;
        if (QFileInfo(p).isSymLink())
            ::unlink(p.toLocal8Bit().constData());
    }

    // 18d1:2d00 — the "already an accessory" identity the head unit expects, so
    // DHU/cars skip the AOA switch and go straight to the version request.
    writeStr(gadget + QStringLiteral("/idVendor"), QStringLiteral("0x18d1"));
    writeStr(gadget + QStringLiteral("/idProduct"), QStringLiteral("0x2d00"));

    // FunctionFS function instance + mount.
    const QString dir = sysPath(kDefaultFfsDir);
    if (!QDir().mkpath(gadget + QStringLiteral("/functions/ffs.aa"))) {
        *err = QStringLiteral("mkdir functions/ffs.aa failed");
        return false;
    }
    QDir().mkpath(dir);
    const bool real = testRoot().isEmpty(); // a test has plain files for the endpoints
    if (real)
        ::umount2(dir.toLocal8Bit().constData(), MNT_DETACH); // in case of a stale mount
    if (!real || ::mount("aa", dir.toLocal8Bit().constData(), "functionfs", 0, nullptr) != 0) {
        // Already mounted with an ep0? Tolerate that; otherwise fail.
        if (!QFileInfo::exists(dir + QStringLiteral("/ep0"))) {
            *err = QStringLiteral("mount functionfs: %1").arg(QString::fromLocal8Bit(strerror(errno)));
            return false;
        }
    }

    emit log(QStringLiteral("usb: switching gadget: 18d1:2d00, functionfs mounted at %1").arg(dir));

    if (!writeFfsDescriptors(dir, err))
        return false;
    emit log(QStringLiteral("usb: switching gadget: FunctionFS descriptors written"));

    // Link ffs.aa into the config. configfs resolves the symlink target against
    // the process CWD, so the target must be ABSOLUTE (a relative one fails with
    // ENOENT; chdir() is unsafe here because the D-Bus main thread shares the CWD).
    const QString link = cfgDir + QStringLiteral("/ffs.aa");
    ::unlink(link.toLocal8Bit().constData());
    const QByteArray ffsTarget = (gadget + QStringLiteral("/functions/ffs.aa")).toLocal8Bit();
    if (::symlink(ffsTarget.constData(), link.toLocal8Bit().constData()) != 0
        && errno != EEXIST) {
        *err = QStringLiteral("link ffs.aa into config: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        return false;
    }

    exposeEndpoints(dir);

    // Bind the UDC: clear then set, so the host sees a fresh enumeration.
    emit log(QStringLiteral("usb: switching gadget: binding to the car as an accessory"));
    if (!setUdc(gadget, QString(), "before accessory bind")) {
        *err = QStringLiteral("unbind UDC stuck or failed");
        return false;
    }
    QThread::msleep(100);
    if (!setUdc(gadget, udc, "accessory")) {
        *err = QStringLiteral("bind UDC %1 stuck or failed").arg(udc);
        return false;
    }

    // ep nodes can be (re)created by the bind; re-apply ownership.
    QThread::msleep(50);
    exposeEndpoints(dir);

    *ffsDir = dir;
    m_built = true;
    return true;
}

static AccessoryState stateOf(const QString &gadget, const QString &config, const QString &udc,
                              const QString &ffsDir, int ep0, const QByteArray &vendor, const QByteArray &product,
                              bool usbModedStopped, bool udcStuck)
{
    AccessoryState s;
    s.gadget = gadget;
    s.config = config;
    s.udc = udc;
    s.ffsDir = ffsDir;
    s.ep0 = ep0;
    s.savedVendor = vendor;
    s.savedProduct = product;
    s.usbModedStopped = usbModedStopped;
    s.udcStuck = udcStuck;
    return s;
}

void UsbGadgetWorker::restore()
{
    if (m_gadget.isEmpty())
        return;
    emit log(QStringLiteral("usb: restoring gadget"));
    // Unbind and strip our FunctionFS additions, then put usb-moded back (also
    // when the UDC is stuck in the kernel, so that normal USB returns once the
    // kernel recovers).
    AccessoryState s = stateOf(m_gadget, m_config, m_udc, m_ffsDir, m_ep0, m_savedVendor, m_savedProduct,
                               m_usbModedStopped, m_udcStuck);
    const LogFn say = [this](const QString &l) { emit log(l); };
    takeDownAccessory(s, say);
    resumeUsbModed(s, say);
    m_ep0 = -1;
    m_usbModedStopped = false;
    m_udcStuck = s.udcStuck;
    m_built = false;
}

void UsbGadgetWorker::leaveAccessory()
{
    AccessoryState s = stateOf(m_gadget, m_config, m_udc, m_ffsDir, m_ep0, m_savedVendor, m_savedProduct,
                               m_usbModedStopped, m_udcStuck);
    takeDownAccessory(s, [this](const QString &l) { emit log(l); });
    m_ep0 = -1;
    m_udcStuck = s.udcStuck;
    m_ffsDir.clear();
    m_built = false;
}

void UsbGadgetWorker::park()
{
    setParked(stateOf(m_gadget, m_config, m_udc, m_ffsDir, m_ep0, m_savedVendor, m_savedProduct,
                      m_usbModedStopped, m_udcStuck));
    m_ep0 = -1; // went with it
    m_usbModedStopped = false;
    m_built = false;
    emit log(QStringLiteral("usb: the cable is still in: the phone stays the car's accessory until it is pulled, "
                            "as an Android phone does (normal USB comes back then)"));
}

// True when the gadget is currently our 18d1:2d00 FunctionFS accessory, usually
// a leftover from a session that was interrupted before restore() could run.
bool UsbGadgetWorker::gadgetIsAccessoryLeftover(const QString &gadget)
{
    if (readTrim(gadget + QStringLiteral("/idProduct")).contains(QLatin1String("2d00")))
        return true;
    return QFileInfo::exists(gadget + QStringLiteral("/functions/ffs.aa"));
}

// Strip the accessory interface and hand the gadget back to usb-moded so the car
// sees a normal device and performs a fresh AOA handshake (without this, a stale
// accessory gadget means the car never re-sends GET_PROTOCOL/START and we wait
// on a latched start flag forever).
void UsbGadgetWorker::resetLeftoverAccessory(const QString &gadget)
{
    emit log(QStringLiteral("usb: resetting a leftover accessory gadget from an interrupted session"));
    setUdc(gadget, QString(), "reset leftover");
    QThread::msleep(150);
    QDir cfgRoot(gadget + QStringLiteral("/configs"));
    for (const QString &c : cfgRoot.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        ::unlink((gadget + QStringLiteral("/configs/") + c + QStringLiteral("/ffs.aa")).toLocal8Bit().constData());
    if (testRoot().isEmpty())
        ::umount2(sysPath(kDefaultFfsDir).toLocal8Bit().constData(), MNT_DETACH);
    ::rmdir((gadget + QStringLiteral("/functions/ffs.aa")).toLocal8Bit().constData());
    const QString fixed = restoreNativeVendor(gadget);
    if (!fixed.isEmpty())
        emit log(fixed);
    // usb-moded rebuilds its own charging/MTP gadget, which re-enumerates us to
    // the car as a normal Android device.
    runCmd(QStringLiteral("systemctl"), { QStringLiteral("restart"), QStringLiteral("usb-moded") });
    QThread::msleep(scaledMs(1500));
}

void UsbGadgetWorker::run()
{
    // The MirrorLink gadget rebuilds the same configfs gadget: one at a time.
    // The claim is also held, briefly, while a parked accessory is undone
    // after the cable went: wait that out.
    QElapsedTimer claimWait;
    claimWait.start();
    while (!claim("Android Auto", true)) {
        if (claimedBy() != QLatin1String("Android Auto") || claimWait.elapsed() > 12000 || m_stop.load()) {
            emit failed(QStringLiteral("the phone's USB is in use for %1; stop that first").arg(claimedBy()));
            return;
        }
        QThread::msleep(100);
    }
    struct Release { ~Release() { release(); } } releaseClaim;

    // The phone may still be the car's accessory from the session before
    // (see park()): take over from there. The car has not seen a plain phone
    // in between, so it is asked afresh, the way a replug asks it.
    AccessoryState parked;
    if (takeParked(&parked)) {
        m_gadget = parked.gadget;
        m_config = parked.config;
        m_udc = parked.udc;
        m_ffsDir = parked.ffsDir;
        m_ep0 = parked.ep0;
        m_savedVendor = parked.savedVendor;
        m_savedProduct = parked.savedProduct;
        m_usbModedStopped = parked.usbModedStopped;
        m_udcStuck = parked.udcStuck;
        emit log(QStringLiteral("usb: gadget=%1 config=%2 udc=%3; the phone is still the car's accessory from the "
                                "session before, leaving that to ask the car again")
                     .arg(QFileInfo(m_gadget).fileName(), m_config, m_udc));
        leaveAccessory();
    } else {
        m_gadget = findGadget();
        if (m_gadget.isEmpty()) {
            emit failed(QStringLiteral("no configfs USB gadget (/sys/kernel/config/usb_gadget)"));
            return;
        }
        m_config = firstConfig(m_gadget);
        m_udc = firstUdc();
        if (m_config.isEmpty() || m_udc.isEmpty()) {
            emit failed(QStringLiteral("gadget has no config or no UDC"));
            return;
        }
        emit log(QStringLiteral("usb: gadget=%1 config=%2 udc=%3")
                     .arg(QFileInfo(m_gadget).fileName(), m_config, m_udc));

        // Recover from a leftover accessory gadget first, so the car re-handshakes.
        if (gadgetIsAccessoryLeftover(m_gadget)) {
            resetLeftoverAccessory(m_gadget);
            m_config = firstConfig(m_gadget); // usb-moded may rebuild with a new config
            m_udc = firstUdc();
        }

        // usb-moded would rewrite the gadget back to charging/MTP; stop it for the
        // whole session and hand the gadget back on teardown.
        runCmd(QStringLiteral("modprobe"), { QStringLiteral("libcomposite") });
        if (serviceActive(QStringLiteral("usb-moded"))) {
            runCmd(QStringLiteral("systemctl"), { QStringLiteral("stop"), QStringLiteral("usb-moded") });
            m_usbModedStopped = true;
            emit log(QStringLiteral("usb: stopped usb-moded"));
            QThread::msleep(scaledMs(300));
        }
        // An earlier session may have left our Google 18d1 vendor id behind.
        const QString fixed = restoreNativeVendor(m_gadget);
        if (!fixed.isEmpty())
            emit log(fixed);
        noteEarlierStart();
    }
    linkAskAccessory(m_gadget, m_config, m_udc);
    if (m_udcStuck) {
        emit failed(QStringLiteral("the phone's USB controller is stuck: unplug the cable and plug it back in"));
        restore();
        emit stopped();
        return;
    }

    // A car that has the phone set up and does not ask gets the accessory
    // anyway, once: after 10 s, or after 3 s when its START was there before
    // we waited (it will not send another; cars that do ask are there within
    // a second of setting the phone up). Only where the ask gadget is ours:
    // on a phone whose own vendor id is Google's the config is usb-moded's,
    // and a START left from before is honoured in waitForStart instead.
    bool mayComeUnasked = m_askOurs;
    const int kAnswerMs = scaledMs(8000);
    for (;;) {
        emit log(QStringLiteral("usb: waiting for the car to start Android Auto (AOA)"));
        QString model, serial;
        const Asked asked = waitForStart(&model, &serial,
                                         !mayComeUnasked ? 0 : scaledMs(m_askedEarlier ? 3000 : 10000));
        if (asked == Asked::No) {
            if (!m_stop.load())
                emit failed(QStringLiteral("the car did not start Android Auto — replug the USB cable; if that "
                                           "does not help, restart the car's screen with the cable out, and plug "
                                           "it in once Carfish is waiting for the car"));
            restore();
            emit stopped();
            return;
        }
        const bool unasked = asked == Asked::TryUnasked;
        if (unasked) {
            emit log(QStringLiteral("usb: coming to the car as an Android Auto accessory without its start request"));
        } else {
            m_carKnown = true;
            emit startRequested(model, serial);
            emit log(QStringLiteral("usb: AOA start model=\"%1\"").arg(model));
        }

        QString ffsDir, err;
        if (!buildAccessoryGadget(m_gadget, m_config, m_udc, &ffsDir, &err)) {
            emit log(QStringLiteral("usb: accessory switch failed: %1").arg(err));
            emit failed(QStringLiteral("usb: build accessory gadget: %1").arg(err));
            restore();
            emit stopped();
            return;
        }
        m_ffsDir = ffsDir;
        emit log(QStringLiteral("usb: bound 18d1:2d00 FunctionFS gadget on %1").arg(m_udc));
        if (!unasked) {
            emit ready(ffsDir);
            break;
        }

        // Unasked: it stays only if the car talks to it.
        mayComeUnasked = false;
        m_answered.store(false);
        emit this->unasked(ffsDir);
        QElapsedTimer answerWait;
        answerWait.start();
        while (!m_stop.load() && !m_answered.load() && answerWait.elapsed() < kAnswerMs)
            QThread::msleep(20);
        if (m_stop.load())
            break;
        if (m_answered.load()) {
            m_carKnown = true;
            emit log(QStringLiteral("usb: the car talks to the accessory: Android Auto without its start request"));
            break;
        }
        emit log(QStringLiteral("usb: the car said nothing to the accessory in %1 s; taking it away and asking "
                                "the car again").arg(kAnswerMs / 1000.0, 0, 'g', 2));
        emit retracted(QStringLiteral("the car did not talk to the accessory"));
        QThread::msleep(scaledMs(400)); // the client lets go of the endpoints
        leaveAccessory();
        linkAskAccessory(m_gadget, m_config, m_udc);
        if (m_udcStuck) {
            emit failed(QStringLiteral("the phone's USB controller is stuck: unplug the cable and plug it back in"));
            restore();
            emit stopped();
            return;
        }
    }

    // Hold the gadget alive (ep0 open) until stop is requested.
    while (!m_stop.load())
        QThread::msleep(scaledMs(200));

    // With the cable still in, stay what the car knows us as (see park()).
    if (m_built && m_carKnown && m_askOurs && m_keep.load() && !m_udcStuck && cableAttached())
        park();
    else
        restore();
    emit stopped();
}

// ---------------------------------------------------------------------------
// UsbGadget
// ---------------------------------------------------------------------------
UsbGadget::UsbGadget(QObject *parent)
    : QObject(parent)
{
    // Everything also goes to the journal (journalctl -u carfish-helper): the
    // D-Bus Log signal only reaches the app while it is listening, so lines
    // from a stop/teardown or a stuck attempt were lost from the app's log.
    connect(this, &UsbGadget::log, this, [](const QString &l) { qInfo().noquote() << l; });
    connect(this, &UsbGadget::failed, this, [](const QString &r) { qWarning().noquote() << "usb: failed:" << r; });
    {
        QMutexLocker lock(&g_parkMutex);
        g_parkLog = [this](const QString &l) { emit log(l); };
    }
    setUnparkHook(&restoreParked);
    setupCableWatch();
    // On helper startup, recover daily USB if a previous session was interrupted
    // (e.g. the helper was restarted by a package upgrade) and left the gadget as
    // our 18d1:2d00 accessory. Done after the event loop starts so it never
    // blocks D-Bus registration.
    QTimer::singleShot(0, this, [this] {
        const QString root = sysPath(kGadgetRoot);
        const QStringList gs = QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        if (gs.isEmpty())
            return;
        const QString g = gs.contains(QStringLiteral("g1")) ? root + QStringLiteral("/g1")
                                                            : root + QLatin1Char('/') + gs.first();
        const bool is2d00 = readTrim(g + QStringLiteral("/idProduct")).contains(QLatin1String("2d00"));
        const bool hasFfs = QFileInfo::exists(g + QStringLiteral("/functions/ffs.aa"));
        if (!is2d00 && !hasFfs) {
            // Our 18d1 vendor id may still be on usb-moded's gadget (it only
            // rewrites idProduct); put the phone's own back.
            const QString fixed = restoreNativeVendor(g);
            if (!fixed.isEmpty())
                emit log(fixed);
            // A previous helper may have died mid-switch after stopping
            // usb-moded but before building anything: the phone then has no
            // normal USB (charging/MTP mode) until usb-moded runs again.
            const QString unit = QStringLiteral("usb-moded");
            if (!serviceActive(unit) && serviceEnabled(unit)) {
                emit log(QStringLiteral("usb: usb-moded was left stopped by an interrupted session; restarting it"));
                runCmd(QStringLiteral("systemctl"), { QStringLiteral("restart"), unit });
            }
            return;
        }
        emit log(QStringLiteral("usb: recovering normal USB from a leftover accessory gadget at startup"));
        qint64 took = 0;
        writeUdc(g, QString(), 5000, &took);
        QThread::msleep(150);
        for (const QString &c : QDir(g + QStringLiteral("/configs")).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            ::unlink((g + QStringLiteral("/configs/") + c + QStringLiteral("/ffs.aa")).toLocal8Bit().constData());
        if (testRoot().isEmpty())
            ::umount2(sysPath(kDefaultFfsDir).toLocal8Bit().constData(), MNT_DETACH);
        ::rmdir((g + QStringLiteral("/functions/ffs.aa")).toLocal8Bit().constData());
        const QString fixed = restoreNativeVendor(g);
        if (!fixed.isEmpty())
            emit log(fixed);
        runCmd(QStringLiteral("systemctl"), { QStringLiteral("restart"), QStringLiteral("usb-moded") });
    });
}

UsbGadget::~UsbGadget()
{
    // Going away: nothing may stay switched, cable in or not.
    stop(false);
    if (m_unparker)
        m_unparker->wait(15000);
    if (hasParked() && claim("Android Auto", true)) {
        restoreParked();
        release();
    }
    setUnparkHook(nullptr);
    {
        QMutexLocker lock(&g_parkMutex);
        g_parkLog = nullptr;
    }
    if (m_uevent >= 0)
        ::close(m_uevent);
}

void UsbGadget::start()
{
    if (m_worker && m_worker->isRunning())
        return;
    // An earlier attempt is still blocked in the kernel: a new one would block
    // behind it, so say so instead of failing silently.
    bool oldStuck = udcStuck();
    for (const QPointer<UsbGadgetWorker> &w : m_abandoned)
        if (w && w->isRunning())
            oldStuck = true;
    if (oldStuck) {
        emit log(QStringLiteral("usb: a previous USB switch is still stuck in the kernel; not starting"));
        emit failed(QStringLiteral("the phone's USB is stuck from the previous attempt: unplug the cable "
                                   "and plug it back in (reboot the phone if that does not help)"));
        return;
    }
    if (m_worker) {
        m_worker->deleteLater();
        m_worker = nullptr;
    }
    m_lastGadgetWork.restart();
    m_worker = new UsbGadgetWorker(m_deviceUser, this);
    connect(m_worker, &QThread::finished, this, [this] {
        m_lastGadgetWork.restart();
        watchParked();
    });
    connect(m_worker, &UsbGadgetWorker::log, this, &UsbGadget::log);
    connect(m_worker, &UsbGadgetWorker::startRequested, this, &UsbGadget::startRequested);
    connect(m_worker, &UsbGadgetWorker::ready, this, &UsbGadget::ready);
    connect(m_worker, &UsbGadgetWorker::unasked, this, &UsbGadget::unasked);
    connect(m_worker, &UsbGadgetWorker::retracted, this, &UsbGadget::retracted);
    connect(m_worker, &UsbGadgetWorker::failed, this, &UsbGadget::failed);
    m_worker->start();
}

void UsbGadget::carAnswered()
{
    if (m_worker)
        m_worker->carAnswered();
}

// The phone stayed the car's accessory after a session: when the cable goes
// (the bus "not attached" for 3 s; nothing of ours rebinds meanwhile), the
// normal USB comes back. A new session takes the accessory over before that.
void UsbGadget::watchParked()
{
    if (!hasParked())
        return;
    if (!m_parkPoll) {
        m_parkPoll = new QTimer(this);
        m_parkPoll->setInterval(scaledMs(1000));
        connect(m_parkPoll, &QTimer::timeout, this, [this] {
            if (!hasParked()) {
                m_parkPoll->stop();
                return;
            }
            m_parkGone = udcState() == QLatin1String("not attached") ? m_parkGone + 1 : 0;
            if (m_parkGone < 3 || (m_unparker && m_unparker->isRunning()))
                return;
            m_parkPoll->stop();
            m_lastGadgetWork.restart();
            delete m_unparker;
            m_unparker = new Unparker(this);
            connect(m_unparker, &QThread::finished, this, [this] { m_lastGadgetWork.restart(); });
            m_unparker->start();
        });
    }
    m_parkGone = 0;
    m_parkPoll->start();
}

void UsbGadget::stop(bool keepAccessory)
{
    if (!m_worker)
        return;
    m_worker->setKeepAccessory(keepAccessory);
    m_worker->requestStop();
    if (!m_worker->wait(8000)) {
        // Deleting a running QThread aborts the whole helper (and a crash left
        // the gadget half-switched with usb-moded stopped). Let it finish on
        // its own instead: it restores the gadget once its blocked call
        // returns. Its late ready/failed must not be mistaken for a new
        // attempt's, so only its log stays connected.
        UsbGadgetWorker *w = m_worker;
        m_worker = nullptr;
        emit log(QStringLiteral("usb: the USB worker did not stop within 8 s (blocked in the kernel); "
                                "leaving it to finish and clean up on its own"));
        disconnect(w, nullptr, this, nullptr);
        connect(w, &UsbGadgetWorker::log, this, [this](const QString &l) {
            emit log(QStringLiteral("(previous attempt) ") + l);
        });
        connect(w, &QThread::finished, w, &QObject::deleteLater);
        w->setParent(nullptr);
        m_abandoned << w;
        return;
    }
    m_worker->deleteLater();
    m_worker = nullptr;
}

// ---------------------------------------------------------------------------
// UsbGadgetAdaptor (D-Bus)
// ---------------------------------------------------------------------------
// ------------------------------------------------------------ cable watch

void UsbGadget::setupCableWatch()
{
    const QStringList udcs = QDir(sysPath(kUdcClass)).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (udcs.isEmpty())
        return;
    m_udcState = readTrim(QStringLiteral("%1/%2/state").arg(sysPath(kUdcClass), udcs.first()));
    m_uevent = ::socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (m_uevent < 0) {
        qWarning() << "usb: cable watch: no uevent socket:" << strerror(errno);
        return;
    }
    sockaddr_nl addr;
    memset(&addr, 0, sizeof(addr));
    addr.nl_family = AF_NETLINK;
    addr.nl_groups = 1; // kernel uevents
    if (::bind(m_uevent, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
        qWarning() << "usb: cable watch: cannot bind uevent socket:" << strerror(errno);
        ::close(m_uevent);
        m_uevent = -1;
        return;
    }
    auto *n = new QSocketNotifier(m_uevent, QSocketNotifier::Read, this);
    connect(n, &QSocketNotifier::activated, this, [this] { onUevent(); });
    m_cablePoll = new QTimer(this);
    m_cablePoll->setInterval(500);
    connect(m_cablePoll, &QTimer::timeout, this, [this] {
        checkCable();
        if (--m_pollTicks <= 0)
            m_cablePoll->stop();
    });
    qInfo().noquote() << "usb: watching for a USB cable (bus state" << m_udcState << ")";
}

void UsbGadget::onUevent()
{
    char buf[4096];
    bool relevant = false;
    for (;;) {
        const ssize_t n = ::recv(m_uevent, buf, sizeof(buf) - 1, 0);
        if (n <= 0)
            break;
        buf[n] = 0;
        // NUL-separated "action@devpath", then KEY=VALUE lines.
        const QByteArray msg(buf, int(n));
        if (msg.startsWith("libudev"))
            continue;
        const bool battery = msg.contains("POWER_SUPPLY_NAME=battery");
        if ((!battery && msg.contains("SUBSYSTEM=power_supply")) || msg.contains("android_usb")
                || msg.contains("SUBSYSTEM=udc") || msg.contains("SUBSYSTEM=extcon")
                || msg.contains("SUBSYSTEM=typec") || msg.contains("USB_STATE="))
            relevant = true;
    }
    if (!relevant || !m_cablePoll)
        return;
    // The bus reaches "configured" a few seconds after power appears.
    m_pollTicks = 16; // 8 s
    checkCable();
    if (!m_cablePoll->isActive())
        m_cablePoll->start();
}

bool UsbGadget::busy() const
{
    if (m_worker && m_worker->isRunning())
        return true;
    for (const QPointer<UsbGadgetWorker> &w : m_abandoned)
        if (w && w->isRunning())
            return true;
    return false;
}

QString UsbGadget::udcState() const
{
    const QStringList udcs = QDir(sysPath(kUdcClass)).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (udcs.isEmpty())
        return QString();
    return readTrim(QStringLiteral("%1/%2/state").arg(sysPath(kUdcClass), udcs.first()));
}

// Our own sessions unbind/rebind the controller, which looks just like a replug.
bool UsbGadget::recentGadgetWork() const
{
    return (m_lastGadgetWork.isValid() && m_lastGadgetWork.elapsed() < 10000)
        || msSinceWork() < 10000; // the MirrorLink gadget's switching
}

void UsbGadget::checkCable()
{
    const QString state = udcState();
    if (state.isEmpty() || state == m_udcState)
        return;
    const QString old = m_udcState;
    m_udcState = state;
    const QString detached = QStringLiteral("not attached");
    if (state == detached) {
        // A rebind passes through "not attached" for well under a second; a
        // pulled cable stays there. (The worker runs for a whole wired session,
        // so busy() can't tell an unplug from our own work.)
        QTimer::singleShot(3000, this, [this, detached] {
            if (udcState() != detached || recentGadgetWork())
                return;
            emit log(QStringLiteral("usb: cable unplugged"));
            emit cableUnplugged();
        });
        return;
    }
    if (old != detached || state != QLatin1String("configured"))
        return;
    // While another gadget session (MirrorLink) holds the USB, "configured"
    // is its doing, not a new cable.
    if (busy() || recentGadgetWork() || !claimedBy().isEmpty())
        return;
    emit log(QStringLiteral("usb: cable plugged into a USB host"));
    emit cablePlugged();
}

UsbGadgetAdaptor::UsbGadgetAdaptor(UsbGadget *usb, const QDBusConnection &bus)
    : QDBusAbstractAdaptor(usb)
    , m_usb(usb)
    , m_bus(bus)
    , m_client(newClientWatch(bus, this))
{
    connect(m_client, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &name) {
        unwatchClient(m_client);
        if (!m_usb->running())
            return;
        emit m_usb->log(QStringLiteral("usb: the application that started the wired session (%1) is gone without "
                                       "stopping it; giving the phone its normal USB back").arg(name));
        m_usb->stop();
    });
    connect(m_usb, &UsbGadget::ready, this, &UsbGadgetAdaptor::Ready);
    connect(m_usb, &UsbGadget::unasked, this, &UsbGadgetAdaptor::Unasked);
    connect(m_usb, &UsbGadget::retracted, this, &UsbGadgetAdaptor::Retracted);
    connect(m_usb, &UsbGadget::startRequested, this, &UsbGadgetAdaptor::StartRequested);
    connect(m_usb, &UsbGadget::failed, this, &UsbGadgetAdaptor::Failed);
    connect(m_usb, &UsbGadget::log, this, &UsbGadgetAdaptor::Log);
    connect(m_usb, &UsbGadget::cablePlugged, this, &UsbGadgetAdaptor::CablePlugged);
    connect(m_usb, &UsbGadget::cableUnplugged, this, &UsbGadgetAdaptor::CableUnplugged);
}

void UsbGadgetAdaptor::Start(const QDBusMessage &message)
{
    if (!callerAllowed(m_bus, message))
        return;
    // The running session stays with the client that started it: following a
    // second one instead ended the session when that one left.
    if (m_usb->running() && watchesOther(m_client, message)) {
        emit m_usb->log(QStringLiteral("usb: %1 asked for a wired session, but one is already running for another "
                                 "application").arg(message.service()));
        refuse(m_bus, message, QStringLiteral("the phone's USB is in use by another application"));
        return;
    }
    if (!watchClient(m_client, message)) {
        emit m_usb->log(QStringLiteral("usb: not starting: the application that asked for the wired session (%1) "
                                       "has left already").arg(message.service()));
        return;
    }
    m_usb->start();
}

void UsbGadgetAdaptor::CarAnswered(const QDBusMessage &message)
{
    if (!callerAllowed(m_bus, message))
        return;
    // Only the session's own client knows what the car said.
    if (watchesOther(m_client, message))
        return;
    m_usb->carAnswered();
}

void UsbGadgetAdaptor::Stop(const QDBusMessage &message)
{
    if (!callerAllowed(m_bus, message))
        return;
    unwatchClient(m_client);
    m_usb->stop();
}

} // namespace carfish
