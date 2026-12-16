#include "gadgetutil_p.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

namespace carfish {
namespace gadgetutil {

static const char *kGadgetRoot = "/sys/kernel/config/usb_gadget";
static const char *kUdcClass = "/sys/class/udc";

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
    QProcess p;
    p.start(program, args);
    p.waitForFinished(timeoutMs);
}

QString cmdOutput(const QString &program, const QStringList &args, int timeoutMs)
{
    QProcess p;
    p.start(program, args);
    if (!p.waitForFinished(timeoutMs))
        return QString();
    return QString::fromLatin1(p.readAllStandardOutput()).trimmed();
}

bool serviceActive(const QString &unit)
{
    QProcess p;
    p.start(QStringLiteral("systemctl"), { QStringLiteral("is-active"), QStringLiteral("--quiet"), unit });
    p.waitForFinished(5000);
    return p.exitCode() == 0;
}

bool serviceEnabled(const QString &unit)
{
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
    QDir root(QString::fromLatin1(kGadgetRoot));
    if (!root.exists())
        return QString();
    const QStringList entries = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (entries.contains(QStringLiteral("g1")))
        return root.filePath(QStringLiteral("g1"));
    return entries.isEmpty() ? QString() : root.filePath(entries.first());
}

QString firstUdc()
{
    QDir d(QString::fromLatin1(kUdcClass));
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
                         : readTrim(QStringLiteral("%1/%2/state").arg(QLatin1String(kUdcClass), udc));
}

static QMutex g_claimMutex;
static const char *g_claimedBy = nullptr;
static QElapsedTimer g_lastWork;

bool claim(const char *who)
{
    QMutexLocker lock(&g_claimMutex);
    if (g_claimedBy)
        return false;
    g_claimedBy = who;
    return true;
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

} // namespace gadgetutil
} // namespace carfish
