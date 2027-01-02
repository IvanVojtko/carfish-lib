#include "gadgetutil_p.h"
#include "carfish/system/callercheck.h"

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDBusServiceWatcher>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <future>
#include <memory>
#include <thread>
#include <unistd.h>

namespace carfish {
namespace gadgetutil {

static const char *kGadgetRoot = "/sys/kernel/config/usb_gadget";
static const char *kUdcClass = "/sys/class/udc";

static QString g_testRoot;

void setTestRoot(const QString &root)
{
    g_testRoot = root;
}

QString testRoot()
{
    return g_testRoot;
}

QString sysPath(const char *absolutePath)
{
    return g_testRoot + QLatin1String(absolutePath);
}

int scaledMs(int ms)
{
    return g_testRoot.isEmpty() ? ms : qMax(1, ms / 20);
}

// systemctl under a test root: only usb-moded, whose state is a file.
static bool testService(const QStringList &args, bool *answer)
{
    if (g_testRoot.isEmpty())
        return false;
    const QString state = g_testRoot + QStringLiteral("/usb-moded");
    const QString verb = args.value(0);
    if (verb == QLatin1String("stop"))
        writeStr(state, QStringLiteral("stopped"));
    else if (verb == QLatin1String("start") || verb == QLatin1String("restart"))
        writeStr(state, QStringLiteral("active"));
    if (answer)
        *answer = verb == QLatin1String("is-enabled") || readTrim(state) == QLatin1String("active");
    return true;
}

bool writeFile(const QString &path, const QByteArray &data)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    const bool ok = f.write(data) == data.size();
    f.close();
    return ok;
}

bool writeStr(const QString &path, const QString &val)
{
    return writeFile(path, (val + QLatin1Char('\n')).toLatin1());
}

QByteArray readFileRaw(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QByteArray();
    return f.readAll();
}

QString readTrim(const QString &path)
{
    return QString::fromLatin1(readFileRaw(path)).trimmed();
}

void runCmd(const QString &program, const QStringList &args, int timeoutMs)
{
    if (!g_testRoot.isEmpty()) {
        if (program == QLatin1String("systemctl"))
            testService(args, nullptr);
        return;
    }
    QProcess p;
    p.start(program, args);
    p.waitForFinished(timeoutMs);
}

QString cmdOutput(const QString &program, const QStringList &args, int timeoutMs)
{
    if (!g_testRoot.isEmpty())
        return QString();
    QProcess p;
    p.start(program, args);
    if (!p.waitForFinished(timeoutMs))
        return QString();
    return QString::fromLatin1(p.readAllStandardOutput()).trimmed();
}

bool serviceActive(const QString &unit)
{
    bool answer = false;
    if (testService({ QStringLiteral("is-active"), unit }, &answer))
        return answer;
    QProcess p;
    p.start(QStringLiteral("systemctl"), { QStringLiteral("is-active"), QStringLiteral("--quiet"), unit });
    p.waitForFinished(5000);
    return p.exitCode() == 0;
}

bool serviceEnabled(const QString &unit)
{
    bool answer = false;
    if (testService({ QStringLiteral("is-enabled"), unit }, &answer))
        return answer;
    QProcess p;
    p.start(QStringLiteral("systemctl"), { QStringLiteral("is-enabled"), QStringLiteral("--quiet"), unit });
    p.waitForFinished(5000);
    return p.exitCode() == 0;   // enabled / static / alias / indirect
}

static std::atomic_bool g_udcStuck{false};

bool udcStuck()
{
    return g_udcStuck.load();
}

UdcResult writeUdc(const QString &gadget, const QString &value, int timeoutMs, qint64 *tookMs)
{
    QElapsedTimer t;
    t.start();
    if (g_udcStuck.load()) {
        *tookMs = 0;
        return UdcResult::TimedOut;
    }
    auto result = std::make_shared<std::promise<bool>>();
    std::future<bool> done = result->get_future();
    const QString path = gadget + QStringLiteral("/UDC");
    g_udcStuck.store(true);
    std::thread([result, path, value] {
        const bool ok = writeStr(path, value);
        g_udcStuck.store(false);
        result->set_value(ok);
    }).detach();
    const bool finished = done.wait_for(std::chrono::milliseconds(timeoutMs)) == std::future_status::ready;
    *tookMs = t.elapsed();
    if (!finished)
        return UdcResult::TimedOut; // g_udcStuck stays set until the write returns
    return done.get() ? UdcResult::Ok : UdcResult::Failed;
}

QString findGadget()
{
    QDir root(sysPath(kGadgetRoot));
    if (!root.exists())
        return QString();
    const QStringList entries = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (entries.contains(QStringLiteral("g1")))
        return root.filePath(QStringLiteral("g1"));
    return entries.isEmpty() ? QString() : root.filePath(entries.first());
}

QString firstUdc()
{
    QDir d(sysPath(kUdcClass));
    const QStringList e = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    return e.isEmpty() ? QString() : e.first();
}

QString firstConfig(const QString &gadget)
{
    QDir d(gadget + QStringLiteral("/configs"));
    const QStringList e = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (e.contains(QStringLiteral("c.1")))
        return QStringLiteral("c.1");
    if (e.contains(QStringLiteral("b.1")))
        return QStringLiteral("b.1");
    return e.isEmpty() ? QString() : e.first();
}

QString udcState(const QString &udc)
{
    return udc.isEmpty() ? QString()
                         : readTrim(QStringLiteral("%1/%2/state").arg(sysPath(kUdcClass), udc));
}

QString usbRole()
{
    const QDir d(QStringLiteral("/sys/class/usb_role"));
    const QStringList e = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    return e.isEmpty() ? QString() : readTrim(d.filePath(e.first()) + QStringLiteral("/role"));
}

QString selectedUsbType(const QString &usbTypeFile)
{
    const int open = usbTypeFile.indexOf(QLatin1Char('['));
    const int close = usbTypeFile.indexOf(QLatin1Char(']'), open + 1);
    return (open < 0 || close < 0) ? QString() : usbTypeFile.mid(open + 1, close - open - 1).trimmed();
}

QString usbPower()
{
    const QDir d(sysPath("/sys/class/power_supply"));
    QStringList powered;
    for (const QString &name : d.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System)) {
        const QString dir = d.filePath(name);
        // "USB", "USB_DCP", ... : supplies fed from the USB port.
        if (!readTrim(dir + QStringLiteral("/type")).startsWith(QLatin1String("USB")))
            continue;
        const QString online = readTrim(dir + QStringLiteral("/online"));
        if (online.isEmpty() || online == QLatin1String("0"))
            continue;
        const QString type = selectedUsbType(readTrim(dir + QStringLiteral("/usb_type")));
        powered << (type.isEmpty() ? name : name + QLatin1Char(' ') + type);
    }
    return powered.isEmpty() ? QStringLiteral("no USB power") : powered.join(QStringLiteral(", "));
}

KernelUsbLog::~KernelUsbLog()
{
    if (m_fd >= 0)
        ::close(m_fd);
}

void KernelUsbLog::open()
{
    if (m_fd >= 0)
        return;
    m_fd = ::open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (m_fd >= 0)
        ::lseek(m_fd, 0, SEEK_END);
}

bool KernelUsbLog::ofInterest(const QString &line)
{
    const QString low = line.toLower();
    // Repeated every few seconds whatever happens.
    static const char *const noise[] = {
        "pending wakeup", "suspend_common", "resume_common", "wlan", "conninfra", "usb_boost", "hwrscs",
        "remap_axi",
    };
    for (const char *n : noise) {
        if (low.contains(QLatin1String(n)))
            return false;
    }
    // The device controllers of the phones this runs on and the gadget core,
    // and what decides whether the port is taken for a data port: the Type-C
    // attach state and the charger's port detection (BC 1.2) result. Not all
    // of the Type-C and charger drivers' lines: with a USB Power Delivery
    // source attached they write thirty a second.
    static const char *const wanted[] = {
        "mtu3", "musb", "dwc3", "gadget", "configfs", "usb_role", "port stat", "typec_pd_attach", "typec:**",
    };
    for (const char *w : wanted) {
        if (low.contains(QLatin1String(w)))
            return true;
    }
    return false;
}

QStringList KernelUsbLog::take()
{
    QStringList lines;
    if (m_fd < 0)
        return lines;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(m_fd, buf, sizeof(buf) - 1);
        if (n < 0 && errno == EPIPE)
            continue; // overrun: the next read continues with what is still there
        if (n <= 0)
            break;    // EAGAIN: nothing new
        buf[n] = 0;
        // "priority,sequence,time,flags;text", then continuation lines.
        QString record = QString::fromLatin1(buf);
        record = record.left(record.indexOf(QLatin1Char('\n'))).trimmed();
        const int semi = record.indexOf(QLatin1Char(';'));
        if (semi >= 0)
            record = record.mid(semi + 1);
        if (!ofInterest(record))
            continue;
        if (m_allowance > 0) {
            --m_allowance;
            lines << record.left(200);
        } else {
            ++m_dropped;
        }
    }
    return lines;
}

static QMutex g_claimMutex;
static const char *g_claimedBy = nullptr;
static QElapsedTimer g_lastWork;
static void (*g_unparkHook)() = nullptr;

bool claim(const char *who, bool keepParked)
{
    void (*hook)() = nullptr;
    {
        QMutexLocker lock(&g_claimMutex);
        if (g_claimedBy)
            return false;
        g_claimedBy = who;
        hook = keepParked ? nullptr : g_unparkHook;
    }
    if (hook)
        hook(); // with the claim held: nobody else touches the gadget meanwhile
    return true;
}

void setUnparkHook(void (*hook)())
{
    QMutexLocker lock(&g_claimMutex);
    g_unparkHook = hook;
}

void release()
{
    QMutexLocker lock(&g_claimMutex);
    g_claimedBy = nullptr;
}

QString claimedBy()
{
    QMutexLocker lock(&g_claimMutex);
    return g_claimedBy ? QString::fromLatin1(g_claimedBy) : QString();
}

void noteWork()
{
    QMutexLocker lock(&g_claimMutex);
    g_lastWork.restart();
}

qint64 msSinceWork()
{
    QMutexLocker lock(&g_claimMutex);
    return g_lastWork.isValid() ? g_lastWork.elapsed() : (qint64(1) << 40);
}

QDBusServiceWatcher *newClientWatch(const QDBusConnection &bus, QObject *parent)
{
    auto *watch = new QDBusServiceWatcher(parent);
    watch->setConnection(bus);
    watch->setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
    return watch;
}

bool watchClient(QDBusServiceWatcher *watch, const QDBusMessage &caller)
{
    const QString name = caller.service();
    if (name.isEmpty()) { // not called over a bus
        unwatchClient(watch);
        return true;
    }
    watch->setWatchedServices({ name });
    // One that left between its call and now would never be reported.
    QDBusConnectionInterface *bus = watch->connection().interface();
    if (!bus)
        return true;
    const QDBusReply<bool> there = bus->isServiceRegistered(name);
    if (there.isValid() && !there.value()) {
        unwatchClient(watch);
        return false;
    }
    return true;
}

void unwatchClient(QDBusServiceWatcher *watch)
{
    watch->setWatchedServices(QStringList());
}

bool watchesOther(const QDBusServiceWatcher *watch, const QDBusMessage &caller)
{
    const QStringList watched = watch->watchedServices();
    return !watched.isEmpty() && !watched.contains(caller.service());
}

static CallerCheck g_callerCheck; // set once at start, main thread only

bool callerAllowed(const QDBusConnection &bus, const QDBusMessage &call)
{
    if (!g_callerCheck || call.service().isEmpty()) // no check, or not called over a bus
        return true;
    QString who;
    if (g_callerCheck(bus, call, &who))
        return true;
    qWarning().noquote() << "carfish::system: refused" << call.interface() + QLatin1Char('.') + call.member()
                         << "for" << (who.isEmpty() ? call.service() : who);
    refuse(bus, call, QStringLiteral("this caller may not use %1").arg(call.interface()));
    return false;
}

void refuse(const QDBusConnection &bus, const QDBusMessage &call, const QString &reason)
{
    if (call.service().isEmpty())
        return;
    call.setDelayedReply(true); // ours instead of Qt's empty one
    bus.send(call.createErrorReply(QDBusError::AccessDenied, reason));
}

} // namespace gadgetutil

void setCallerCheck(const CallerCheck &check)
{
    gadgetutil::g_callerCheck = check;
}

} // namespace carfish
