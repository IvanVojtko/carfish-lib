#include "carfish/system/wifihelper.h"
#include "gadgetutil_p.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QCoreApplication>
#include <QFile>
#include <QProcess>
#include <QStringList>

static const QString kConnman = QStringLiteral("net.connman");
static const QString kServiceIface = QStringLiteral("net.connman.Service");
// The rerouted car WiFi service (path, interface), kept while the change is in
// force. /run is a tmpfs: a reboot, which also drops the WiFi, forgets it.
static const QString kStateFile = QStringLiteral("/run/carfish-helper-wifi");

namespace {
struct ConnmanObject {
    QDBusObjectPath path;
    QVariantMap props;
};
typedef QList<ConnmanObject> ConnmanObjectList;
} // namespace

Q_DECLARE_METATYPE(ConnmanObject)
Q_DECLARE_METATYPE(ConnmanObjectList)

static const QDBusArgument &operator>>(const QDBusArgument &arg, ConnmanObject &o)
{
    arg.beginStructure();
    arg >> o.path >> o.props;
    arg.endStructure();
    return arg;
}
static QDBusArgument &operator<<(QDBusArgument &arg, const ConnmanObject &o)
{
    arg.beginStructure();
    arg << o.path << o.props;
    arg.endStructure();
    return arg;
}

static constexpr int kMaxAttempts = 12;


namespace carfish {

WifiHelper::WifiHelper(QObject *parent)
    : QObject(parent)
{
    qDBusRegisterMetaType<ConnmanObject>();
    qDBusRegisterMetaType<ConnmanObjectList>();
    m_retry.setSingleShot(true);
    m_retry.setInterval(2000);
    connect(&m_retry, &QTimer::timeout, this, &WifiHelper::attempt);
    m_routeRetry.setSingleShot(true);
    m_routeRetry.setInterval(1200);
    connect(&m_routeRetry, &QTimer::timeout, this, &WifiHelper::applyRoutingFromService);
    // While we're on the car WiFi, keep re-asserting the cellular default route.
    // Cellular can be briefly not-"ready" right as the car WiFi associates (so a
    // one-shot pin misses it, leaving the gatewayless car WiFi as default = no
    // internet). Re-checking every few seconds recovers connectivity on its own
    // the moment cellular is back.
    m_enforce.setInterval(4000);
    connect(&m_enforce, &QTimer::timeout, this, &WifiHelper::enforceCellularDefault);
    // Once the event loop runs, i.e. after main() has put us on the bus, so the
    // lines reach a listening app.
    QTimer::singleShot(0, this, &WifiHelper::started);
}

void WifiHelper::started()
{
    // In the app's log a start in the middle of a session shows that the helper
    // was restarted under it.
    emit log(QStringLiteral("helper: started (pid %1)").arg(QCoreApplication::applicationPid()));
    restoreState();
}

void WifiHelper::saveState() const
{
    QFile f(kStateFile);
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        f.write((m_servicePath + QLatin1Char('\n') + m_wifiIface + QLatin1Char('\n')).toUtf8());
}

void WifiHelper::clearState() const
{
    QFile::remove(kStateFile);
}

// A helper that was restarted while the phone sat on the car WiFi used to come
// back knowing nothing: nobody re-asserted the cellular route, and Release found
// nothing to undo, so the phone stayed on the car's dead network. Pick the
// session up again from the saved service instead.
void WifiHelper::restoreState()
{
    QFile f(kStateFile);
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
    f.close();
    const QString path = lines.value(0).trimmed();
    if (!path.startsWith(QLatin1String("/net/connman/service/"))) {
        clearState();
        return;
    }
    QDBusConnection bus = QDBusConnection::systemBus();
    QDBusInterface svc(kConnman, path, kServiceIface, bus);
    QDBusReply<QVariantMap> props = svc.call(QStringLiteral("GetProperties"));
    const QString state = props.value().value(QStringLiteral("State")).toString();
    if (state == QLatin1String("ready") || state == QLatin1String("online")) {
        m_servicePath = path;
        m_wifiIface = lines.value(1).trimmed();
        m_ready = true;
        m_rerouted = true;
        bus.connect(kConnman, path, kServiceIface, QStringLiteral("PropertyChanged"), this,
                    SLOT(onServicePropertyChanged(QString, QDBusVariant)));
        emit log(QStringLiteral("helper: restarted while on the car WiFi; keeping internet on cellular again"));
        m_cellularPinned = false;
        enforceCellularDefault();
        m_enforce.start();
        return;
    }
    // The car WiFi is gone already; connman has dropped its route. Only the
    // gatewayless manual config is left to undo, for the next clean join.
    QVariantMap cfg;
    cfg.insert(QStringLiteral("Method"), QStringLiteral("dhcp"));
    svc.call(QStringLiteral("SetProperty"), QStringLiteral("IPv4.Configuration"),
             QVariant::fromValue(QDBusVariant(QVariant(cfg))));
    clearState();
    emit log(QStringLiteral("helper: restarted after a car WiFi session; its WiFi is back on automatic addressing"));
}

// Re-read the joined service's IPv4 and (re)apply the routing change. Used by the
// retry timer while connman is still settling the car WiFi address after "ready".
void WifiHelper::applyRoutingFromService()
{
    if (m_servicePath.isEmpty())
        return;
    QDBusInterface svc(kConnman, m_servicePath, kServiceIface, QDBusConnection::systemBus());
    QDBusReply<QVariantMap> props = svc.call(QStringLiteral("GetProperties"));
    applyRouting(qdbus_cast<QVariantMap>(props.value().value(QStringLiteral("IPv4"))));
}

void WifiHelper::join(const QString &ssid, const QString &passphrase, const QString &bssid)
{
    // Starting a fresh join: undo any previous routing change first.
    revertRouting();
    stopWatching();
    m_ssid = ssid;
    m_passphrase = passphrase;
    m_bssid = bssid.toLower();
    m_attempts = 0;
    ++m_joinGen;
    m_routeAttempts = 0;
    m_routeRetry.stop();
    m_ready = false;
    m_servicePath.clear();
    emit log(QStringLiteral("helper: joining \"%1\"").arg(ssid));

    QDBusInterface wifi(kConnman, QStringLiteral("/net/connman/technology/wifi"),
                        QStringLiteral("net.connman.Technology"), QDBusConnection::systemBus());
    wifi.call(QStringLiteral("SetProperty"), QStringLiteral("Powered"),
              QVariant::fromValue(QDBusVariant(true)));
    attempt();
}

void WifiHelper::release()
{
    emit log(QStringLiteral("helper: release"));
    ++m_joinGen;
    m_retry.stop();
    m_routeRetry.stop();
    m_enforce.stop();
    m_cellularPinned = false;
    // Leave the car WiFi whatever state we think the routing is in: its network
    // has no internet, so staying on it is never what the phone wants.
    revertRouting(true);
    stopWatching();
    m_servicePath.clear();
    m_ready = false;
}

void WifiHelper::attempt()
{
    if (++m_attempts > kMaxAttempts) {
        emit failed(QStringLiteral("access point \"%1\" not found").arg(m_ssid));
        return;
    }
    QDBusInterface mgr(kConnman, QStringLiteral("/"), QStringLiteral("net.connman.Manager"),
                       QDBusConnection::systemBus());
    QDBusReply<ConnmanObjectList> services = mgr.call(QStringLiteral("GetServices"));
    if (services.isValid()) {
        for (const ConnmanObject &s : services.value()) {
            if (s.props.value(QStringLiteral("Type")).toString() != QLatin1String("wifi"))
                continue;
            const bool bssidMatch = !m_bssid.isEmpty()
                    && s.props.value(QStringLiteral("BSSID")).toString().toLower() == m_bssid;
            if (!bssidMatch && s.props.value(QStringLiteral("Name")).toString() != m_ssid)
                continue;
            watchService(s.path.path());
            return;
        }
    }
    QDBusInterface wifi(kConnman, QStringLiteral("/net/connman/technology/wifi"),
                        QStringLiteral("net.connman.Technology"), QDBusConnection::systemBus());
    wifi.asyncCall(QStringLiteral("Scan"));
    m_retry.start();
}

void WifiHelper::watchService(const QString &path)
{
    m_servicePath = path;
    QDBusConnection bus = QDBusConnection::systemBus();
    bus.connect(kConnman, path, kServiceIface, QStringLiteral("PropertyChanged"), this,
                SLOT(onServicePropertyChanged(QString, QDBusVariant)));

    QDBusInterface svc(kConnman, path, kServiceIface, bus);
    QDBusReply<QVariantMap> props = svc.call(QStringLiteral("GetProperties"));
    const QString state = props.value().value(QStringLiteral("State")).toString();
    if (state == QLatin1String("ready") || state == QLatin1String("online")) {
        onServicePropertyChanged(QStringLiteral("State"), QDBusVariant(state));
        return;
    }
    if (!m_passphrase.isEmpty())
        svc.call(QStringLiteral("SetProperty"), QStringLiteral("Passphrase"),
                 QVariant::fromValue(QDBusVariant(m_passphrase)));

    // Self-heal before connecting. The internet-on-cellular feature demotes this
    // service to a manual IPv4 config (no gateway). The car's projection SSID is
    // stable per phone, so connman *saves* the service — and it can retain stale
    // address/netmask keys from that manual config even after the method is
    // flipped back to dhcp, which then makes the NEXT association fail with
    // "No carrier" / "Input/output error". So unconditionally push a clean dhcp
    // IPv4 config here (method alone, no stored address) to wipe any remnants
    // before we Connect. applyRouting re-applies the no-gateway override once we
    // are actually on the AP again.
    const QVariantMap ipCfg = qdbus_cast<QVariantMap>(props.value().value(QStringLiteral("IPv4.Configuration")));
    const QString priorMethod = ipCfg.value(QStringLiteral("Method")).toString();
    QVariantMap dhcp;
    dhcp.insert(QStringLiteral("Method"), QStringLiteral("dhcp"));
    svc.call(QStringLiteral("SetProperty"), QStringLiteral("IPv4.Configuration"),
             QVariant::fromValue(QDBusVariant(QVariant(dhcp))));
    if (priorMethod == QLatin1String("manual"))
        emit log(QStringLiteral("helper: reset a stale manual IPv4 config to dhcp before connecting"));
    m_rerouted = false;
    clearState();

    QDBusMessage msg = QDBusMessage::createMethodCall(kConnman, path, kServiceIface, QStringLiteral("Connect"));
    auto *w = new QDBusPendingCallWatcher(bus.asyncCall(msg, 60000), this);
    const int gen = m_joinGen;
    connect(w, &QDBusPendingCallWatcher::finished, this, [this, gen](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        QDBusPendingReply<> r = *w;
        if (gen != m_joinGen || m_ready)
            return; // released or joined meanwhile: this reply is stale
        if (r.isError()) {
            // "AlreadyConnected" and "InProgress" are not failures — connman is
            // already associating this service (often because flipping the IPv4
            // config above kicked off a connect). The PropertyChanged watcher
            // reports "ready" (join) or "failure" (retry), so just wait for it;
            // emitting failed here tore down a connection that was coming up.
            const QString name = r.error().name();
            if (name == QLatin1String("net.connman.Error.AlreadyConnected")
                    || name == QLatin1String("net.connman.Error.InProgress")) {
                emit log(QStringLiteral("helper: connman already associating (%1), waiting for state")
                             .arg(r.error().message()));
            } else if (name == QLatin1String("net.connman.Error.NoCarrier") && m_attempts < kMaxAttempts) {
                // The car's access point is not up (or not scanned) yet: connman
                // still lists the saved service from an old scan. Happens when
                // automatic start begins right as the car turns on. Scan and try
                // again instead of failing the whole bring-up.
                emit log(QStringLiteral("helper: \"%1\" not reachable yet (%2), scanning again")
                             .arg(m_ssid, r.error().message()));
                // What the scan sees, so a field log tells "the car's access
                // point is not up" from "it is there but connman cannot join".
                if (m_attempts == 1 || m_attempts % 4 == 0)
                    emit log(QStringLiteral("helper: scan: %1").arg(scanSummary()));
                stopWatching();
                m_servicePath.clear();
                QDBusInterface wifi(kConnman, QStringLiteral("/net/connman/technology/wifi"),
                                    QStringLiteral("net.connman.Technology"), QDBusConnection::systemBus());
                wifi.asyncCall(QStringLiteral("Scan"));
                m_retry.start();
            } else {
                emit failed(QStringLiteral("connman Connect: ") + r.error().message());
            }
        }
    });
}

QString WifiHelper::scanSummary() const
{
    QDBusInterface mgr(kConnman, QStringLiteral("/"), QStringLiteral("net.connman.Manager"),
                       QDBusConnection::systemBus());
    QDBusReply<ConnmanObjectList> services = mgr.call(QStringLiteral("GetServices"));
    if (!services.isValid())
        return QStringLiteral("connman GetServices failed (%1)").arg(services.error().message());
    int inRange = 0, hidden = 0;
    QString car;
    for (const ConnmanObject &s : services.value()) {
        if (s.props.value(QStringLiteral("Type")).toString() != QLatin1String("wifi"))
            continue;
        const int strength = s.props.value(QStringLiteral("Strength")).toInt();
        const QString name = s.props.value(QStringLiteral("Name")).toString();
        const QString bssid = s.props.value(QStringLiteral("BSSID")).toString().toLower();
        if (strength > 0)
            ++inRange;
        if (name.isEmpty() && strength > 0)
            ++hidden;
        if (name == m_ssid || (!m_bssid.isEmpty() && bssid == m_bssid))
            car = QStringLiteral("listed as \"%1\", strength %2, state %3, %4")
                      .arg(name.isEmpty() ? QStringLiteral("(hidden name)") : name)
                      .arg(strength)
                      .arg(s.props.value(QStringLiteral("State")).toString())
                      .arg(s.props.value(QStringLiteral("Favorite")).toBool() ? QStringLiteral("saved")
                                                                               : QStringLiteral("not saved"));
    }
    return QStringLiteral("car network %1; %2 WiFi networks in range (%3 with a hidden name)")
        .arg(car.isEmpty() ? QStringLiteral("NOT seen") : car)
        .arg(inRange)
        .arg(hidden);
}

void WifiHelper::stopWatching()
{
    if (m_servicePath.isEmpty())
        return;
    QDBusConnection::systemBus().disconnect(kConnman, m_servicePath, kServiceIface,
                                            QStringLiteral("PropertyChanged"), this,
                                            SLOT(onServicePropertyChanged(QString, QDBusVariant)));
}

// Make connman forget a service (disconnect + remove its saved profile). Remove
// only succeeds on a Favorite service; the error on a non-saved one is harmless.
void WifiHelper::forgetService(const QString &path)
{
    if (path.isEmpty())
        return;
    QDBusInterface svc(kConnman, path, kServiceIface, QDBusConnection::systemBus());
    svc.call(QStringLiteral("Disconnect"));
    svc.call(QStringLiteral("Remove"));
    emit log(QStringLiteral("helper: forgot the car WiFi service so the retry starts clean"));
}

void WifiHelper::onServicePropertyChanged(const QString &name, const QDBusVariant &value)
{
    if (name != QLatin1String("State"))
        return;
    const QString state = value.variant().toString();

    if (!m_ready) {
        if (state == QLatin1String("ready") || state == QLatin1String("online")) {
            QDBusInterface svc(kConnman, m_servicePath, kServiceIface, QDBusConnection::systemBus());
            QDBusReply<QVariantMap> props = svc.call(QStringLiteral("GetProperties"));
            const QVariantMap ipv4 = qdbus_cast<QVariantMap>(props.value().value(QStringLiteral("IPv4")));
            const QVariantMap eth = qdbus_cast<QVariantMap>(props.value().value(QStringLiteral("Ethernet")));
            m_wifiIface = eth.value(QStringLiteral("Interface")).toString();
            const QString addr = ipv4.value(QStringLiteral("Address")).toString();
            m_ready = true;
            m_retry.stop();
            applyRouting(ipv4);
            emit joined(addr);
        } else if (state == QLatin1String("failure")) {
            emit failed(QStringLiteral("association with \"%1\" failed").arg(m_ssid));
            // Forget the service: connman blacklists a saved service after
            // repeated association failures and keeps failing it, so drop its
            // stored profile. The app's retry re-scans and associates afresh,
            // re-supplying the passphrase from the next WifiInfoResponse.
            forgetService(m_servicePath);
            stopWatching();
            m_servicePath.clear();
        }
        return;
    }

    // Already joined: watch only for a real disconnect (not the transient
    // association/configuration flap that applying the routing change causes),
    // and revert the routing so the user's normal internet comes back.
    if (state == QLatin1String("idle") || state == QLatin1String("disconnect")) {
        emit log(QStringLiteral("helper: car WiFi dropped, reverting routing"));
        revertRouting();
        stopWatching();
        m_servicePath.clear();
        m_ready = false;
    }
}

void WifiHelper::applyRouting(const QVariantMap &ipv4)
{
    const QString addr = ipv4.value(QStringLiteral("Address")).toString();
    const QString mask = ipv4.value(QStringLiteral("Netmask")).toString();
    const QString gw = ipv4.value(QStringLiteral("Gateway")).toString();
    // We only need the address + netmask: connman assigns those as soon as the
    // service reaches "ready", but the DHCP gateway often lags behind by a moment.
    // The old guard also required the gateway and so bailed out ("nothing to drop")
    // on exactly the cars that need the fix — leaving the car WiFi as connman's
    // default service, owning the (dead) default route *and* the DNS servers in
    // resolv.conf, which is why name lookups failed even with live cellular data.
    if (addr.isEmpty() || mask.isEmpty()) {
        if (++m_routeAttempts <= 5) {
            emit log(QStringLiteral("helper: car WiFi IP not settled yet, retrying routing"));
            m_routeRetry.start();
        } else {
            emit log(QStringLiteral("helper: car WiFi never got an IPv4 address; routing unchanged"));
        }
        return;
    }
    m_routeAttempts = 0;
    // Manual IPv4 with the same address/netmask but NO gateway: connman keeps the
    // on-link subnet route (so the car's AAP endpoint stays reachable) but has no
    // default route via WiFi, so it can no longer be the default service. Mobile
    // data then serves both the default route and DNS (resolv.conf).
    QVariantMap cfg;
    cfg.insert(QStringLiteral("Method"), QStringLiteral("manual"));
    cfg.insert(QStringLiteral("Address"), addr);
    cfg.insert(QStringLiteral("Netmask"), mask);
    QDBusInterface svc(kConnman, m_servicePath, kServiceIface, QDBusConnection::systemBus());
    QDBusReply<void> r = svc.call(QStringLiteral("SetProperty"), QStringLiteral("IPv4.Configuration"),
                                  QVariant::fromValue(QDBusVariant(QVariant(cfg))));
    if (r.isValid()) {
        m_rerouted = true;
        saveState();
        emit log(QStringLiteral("helper: internet kept on cellular (car WiFi %1/%2, no default route)")
                     .arg(addr, mask));
    } else {
        emit log(QStringLiteral("helper: could not drop the WiFi default route: %1").arg(r.error().message()));
    }
    // connman still tends to make the (now gatewayless) car WiFi its default
    // service and install `default dev wlan0 scope link`, leaving cellular — which
    // is only "ready", not "online" — with NO default route, so nothing routes.
    // Pin the kernel default route to cellular ourselves, and keep re-asserting it
    // (m_enforce) so it recovers if cellular was briefly not ready at join time.
    m_cellularPinned = false;
    m_cellularWhy.clear();
    m_cellularError.clear();
    m_cellularChecks = 0;
    enforceCellularDefault();
    m_enforce.start();
    QTimer::singleShot(1500, this, &WifiHelper::logDiagnostics);
    QTimer::singleShot(5500, this, &WifiHelper::logDiagnostics);
}

// Find the active cellular service's interface and gateway from connman. When
// mobile data is not connected, `why` gets what connman shows instead (for the
// log) and `idlePath` a service that is merely idle and may be asked to connect.
bool WifiHelper::cellularRoute(QString &iface, QString &gw, QString *why, QString *idlePath)
{
    QDBusInterface mgr(kConnman, QStringLiteral("/"), QStringLiteral("net.connman.Manager"),
                       QDBusConnection::systemBus());
    QDBusReply<ConnmanObjectList> services = mgr.call(QStringLiteral("GetServices"));
    if (!services.isValid()) {
        if (why)
            *why = QStringLiteral("connman did not list its services (%1)").arg(services.error().message());
        return false;
    }
    QString seen; // the first mobile data service that cannot carry traffic
    for (const ConnmanObject &s : services.value()) {
        if (s.props.value(QStringLiteral("Type")).toString() != QLatin1String("cellular"))
            continue;
        const QString state = s.props.value(QStringLiteral("State")).toString();
        const QString name = s.props.value(QStringLiteral("Name")).toString();
        if (state == QLatin1String("ready") || state == QLatin1String("online")) {
            const QVariantMap ipv4 = qdbus_cast<QVariantMap>(s.props.value(QStringLiteral("IPv4")));
            const QVariantMap eth = qdbus_cast<QVariantMap>(s.props.value(QStringLiteral("Ethernet")));
            iface = eth.value(QStringLiteral("Interface")).toString();
            gw = ipv4.value(QStringLiteral("Gateway")).toString();
            if (!iface.isEmpty())
                return true;
            if (seen.isEmpty())
                seen = QStringLiteral("\"%1\" is %2 but connman names no interface for it").arg(name, state);
            continue;
        }
        if (!seen.isEmpty())
            continue;
        seen = QStringLiteral("\"%1\" is %2").arg(name, state.isEmpty() ? QStringLiteral("in no state") : state);
        const QString error = s.props.value(QStringLiteral("Error")).toString();
        if (!error.isEmpty())
            seen += QStringLiteral(" (error: %1)").arg(error);
        // Sailfish's mobile data switch is this service's AutoConnect: leave a
        // connection the user turned off alone.
        if (!s.props.value(QStringLiteral("AutoConnect")).toBool())
            seen += QStringLiteral(" and not set to connect (mobile data switched off?)");
        else if (idlePath && (state == QLatin1String("idle") || state == QLatin1String("failure")))
            *idlePath = s.path.path();
    }
    if (why)
        *why = seen.isEmpty()
                ? QStringLiteral("connman lists no mobile data service (no SIM, flight mode or modem off?)")
                : QStringLiteral("mobile data service ") + seen;
    return false;
}

// connman normally connects mobile data by itself; seen in the field: it sat
// unconnected for the whole 8 minutes the phone was on the car WiFi. Ask.
void WifiHelper::connectCellular(const QString &path)
{
    QDBusMessage msg = QDBusMessage::createMethodCall(kConnman, path, kServiceIface, QStringLiteral("Connect"));
    auto *w = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(msg, 60000), this);
    connect(w, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        QDBusPendingReply<> r = *w;
        if (!r.isError())
            return; // the next check pins the route and logs it
        const QString name = r.error().name();
        if (name == QLatin1String("net.connman.Error.InProgress")
                || name == QLatin1String("net.connman.Error.AlreadyConnected"))
            return;
        if (r.error().message() == m_cellularError)
            return; // asked again every 20 s: say each different answer once
        m_cellularError = r.error().message();
        emit log(QStringLiteral("helper: connman could not connect mobile data: %1").arg(m_cellularError));
    });
}

// Make cellular the kernel default route while we're on the car WiFi: delete any
// default route connman left on the WiFi interface, then install cellular's.
void WifiHelper::enforceCellularDefault()
{
    if (!m_rerouted) {
        m_enforce.stop();
        return; // only while the car WiFi routing override is active
    }
    QString cellIface, cellGw, why, idlePath;
    if (!cellularRoute(cellIface, cellGw, &why, &idlePath)) {
        // Say what connman shows, once per different answer (the re-check runs
        // every 4 s). Before this the missing pin left no trace in the log.
        if (why != m_cellularWhy) {
            m_cellularWhy = why;
            emit log(QStringLiteral("helper: no internet while on the car WiFi: %1; checking every %2 s")
                         .arg(why).arg(m_enforce.interval() / 1000));
        }
        m_cellularPinned = false;
        // Idle with nothing in its way: ask connman to connect it, now and on
        // every 5th check after (20 s).
        if (!idlePath.isEmpty() && m_cellularChecks++ % 5 == 0) {
            if (m_cellularChecks == 1)
                emit log(QStringLiteral("helper: asking connman to connect mobile data"));
            connectCellular(idlePath);
        }
        return;
    }
    m_cellularWhy.clear();
    m_cellularError.clear();
    m_cellularChecks = 0;
    const QString wifiIface = m_wifiIface.isEmpty() ? QStringLiteral("wlan0") : m_wifiIface;
    // Absolute path: the helper's systemd PATH may lack /usr/sbin, and a bare
    // "ip" that fails to launch would make this route pinning a silent no-op.
    auto ip = [](const QStringList &args) {
        QProcess p;
        p.start(QStringLiteral("/usr/sbin/ip"), args);
        p.waitForFinished(2000);
    };
    // Drop connman's gatewayless default via the car WiFi (repeat to clear dupes).
    ip({QStringLiteral("route"), QStringLiteral("del"), QStringLiteral("default"), QStringLiteral("dev"), wifiIface});
    ip({QStringLiteral("route"), QStringLiteral("del"), QStringLiteral("default"), QStringLiteral("dev"), wifiIface});
    // Install cellular as the default. Cellular links are point-to-point; add a
    // scope-link default if connman didn't expose a gateway.
    QStringList add = {QStringLiteral("route"), QStringLiteral("replace"), QStringLiteral("default")};
    if (!cellGw.isEmpty())
        add << QStringLiteral("via") << cellGw;
    add << QStringLiteral("dev") << cellIface;
    ip(add);
    if (!m_cellularPinned) // log only on transition (the 4 s re-check is quiet)
        emit log(QStringLiteral("helper: pinned default route to cellular (%1%2)")
                     .arg(cellIface, cellGw.isEmpty() ? QString() : QStringLiteral(" via ") + cellGw));
    m_cellularPinned = true;
}

void WifiHelper::logDiagnostics()
{
    QString dns;
    QFile resolv(QStringLiteral("/etc/resolv.conf"));
    if (resolv.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QList<QByteArray> lines = resolv.readAll().split('\n');
        for (const QByteArray &l : lines) {
            if (l.startsWith("nameserver"))
                dns += QString::fromUtf8(l.trimmed()) + QLatin1Char(' ');
        }
    }
    emit log(QStringLiteral("helper: resolv.conf -> %1").arg(dns.isEmpty() ? QStringLiteral("(no nameservers!)") : dns.trimmed()));

    QProcess ipr;
    ipr.start(QStringLiteral("/usr/sbin/ip"), {QStringLiteral("-4"), QStringLiteral("route"), QStringLiteral("show"),
                                               QStringLiteral("default")});
    if (ipr.waitForFinished(2000)) {
        const QString out = QString::fromUtf8(ipr.readAllStandardOutput()).trimmed().replace('\n', QLatin1Char(';'));
        emit log(QStringLiteral("helper: default route -> %1").arg(out.isEmpty() ? QStringLiteral("(none)") : out));
    }
}

void WifiHelper::revertRouting(bool leave)
{
    m_enforce.stop();
    m_cellularPinned = false;
    m_cellularWhy.clear();
    m_cellularError.clear();
    m_cellularChecks = 0;
    if (m_servicePath.isEmpty() || (!m_rerouted && !leave))
        return;

    // The car WiFi has no internet. If we just revert it to DHCP, connman
    // reinstalls its gatewayless default route and blackholes ALL traffic — the
    // "no phone data" symptom, which then persists across the reconnect storm.
    // So, in order, with no window where data is dark:
    //   1. pin cellular as the default route NOW (data works immediately);
    //   2. disconnect the car WiFi service so its dead default route is removed
    //      (cellular then stays the only default); connman keeps the saved config;
    //   3. restore the service's DHCP config for the next clean join.
    // Without our routing change (leave) there is nothing to pin: connman moves
    // the default route itself when the service disconnects.
    QString cellIface, cellGw;
    if (m_rerouted && cellularRoute(cellIface, cellGw)) {
        auto ip = [](const QStringList &args) {
            QProcess p;
            p.start(QStringLiteral("/usr/sbin/ip"), args);
            p.waitForFinished(2000);
        };
        QStringList add = {QStringLiteral("route"), QStringLiteral("replace"), QStringLiteral("default")};
        if (!cellGw.isEmpty())
            add << QStringLiteral("via") << cellGw;
        add << QStringLiteral("dev") << cellIface;
        ip(add);
    }
    QDBusInterface svc(kConnman, m_servicePath, kServiceIface, QDBusConnection::systemBus());
    svc.call(QStringLiteral("Disconnect"));
    QVariantMap cfg;
    cfg.insert(QStringLiteral("Method"), QStringLiteral("dhcp"));
    svc.call(QStringLiteral("SetProperty"), QStringLiteral("IPv4.Configuration"),
             QVariant::fromValue(QDBusVariant(QVariant(cfg))));
    emit log(m_rerouted ? QStringLiteral("helper: released car WiFi; internet stays on cellular")
                        : QStringLiteral("helper: left the car WiFi"));
    m_rerouted = false;
    clearState();
}

// ---------------------------------------------------------------- adaptor
WifiHelperAdaptor::WifiHelperAdaptor(WifiHelper *helper, const QDBusConnection &bus)
    : QDBusAbstractAdaptor(helper)
    , m_helper(helper)
    , m_bus(bus)
{
    connect(m_helper, &WifiHelper::joined, this, &WifiHelperAdaptor::Joined);
    connect(m_helper, &WifiHelper::failed, this, &WifiHelperAdaptor::Failed);
    connect(m_helper, &WifiHelper::log, this, &WifiHelperAdaptor::Log);
}

void WifiHelperAdaptor::Join(const QString &ssid, const QString &passphrase, const QString &bssid,
                             const QDBusMessage &message)
{
    if (!gadgetutil::callerAllowed(m_bus, message))
        return;
    m_helper->join(ssid, passphrase, bssid);
}

void WifiHelperAdaptor::Release(const QDBusMessage &message)
{
    if (!gadgetutil::callerAllowed(m_bus, message))
        return;
    m_helper->release();
}

} // namespace carfish
