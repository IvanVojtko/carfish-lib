#include "carfish/bluetoothpairer.h"
#include "carfish/bluetooth.h"
#include "carfish/session.h"

#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDBusVariant>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcBtPair, "aap.bluetooth.pairing")

namespace carfish {

namespace {
const QString kBluez = QStringLiteral("org.bluez");
const QString kProps = QStringLiteral("org.freedesktop.DBus.Properties");
const QString kAdapter = QStringLiteral("org.bluez.Adapter1");
const QString kDevice = QStringLiteral("org.bluez.Device1");
const QString kAgentPath = QStringLiteral("/org/carfish/bluetoothagent");
const QString kRejected = QStringLiteral("org.bluez.Error.Rejected");
const QString kCanceled = QStringLiteral("org.bluez.Error.Canceled");
constexpr int kAuthWaitMs = 20000;  // how long BlueZ's ask waits for the car's passkey
constexpr int kDiscoverySec = 30;   // how long to look for the car
constexpr int kPairTimeoutMs = 90000;

QDBusConnection bus() { return QDBusConnection::systemBus(); }

QVariant adapterProperty(const QString &adapter, const QString &name)
{
    QDBusMessage call = QDBusMessage::createMethodCall(kBluez, adapter, kProps, QStringLiteral("Get"));
    call << kAdapter << name;
    const QDBusReply<QDBusVariant> reply = bus().call(call, QDBus::Block, 2000);
    return reply.isValid() ? reply.value().variant() : QVariant();
}
} // namespace

// org.bluez.Agent1 on the system bus, forwarding to BluetoothPairer. Slots
// taking the QDBusMessage may answer later (setDelayedReply) once the car's
// passkey is in.
class BluetoothAgentAdaptor : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.bluez.Agent1")
public:
    explicit BluetoothAgentAdaptor(BluetoothPairer *parent) : QDBusAbstractAdaptor(parent), m_p(parent) {}

public slots:
    void Release() { m_p->agentRelease(); }
    QString RequestPinCode(const QDBusObjectPath &device, const QDBusMessage &msg)
    {
        return m_p->agentRequestPinCode(device.path(), msg);
    }
    void DisplayPinCode(const QDBusObjectPath &, const QString &pincode)
    {
        emit m_p->log(QStringLiteral("car bluetooth: PIN %1").arg(pincode));
    }
    uint RequestPasskey(const QDBusObjectPath &device, const QDBusMessage &msg)
    {
        return m_p->agentRequestPasskey(device.path(), msg);
    }
    void DisplayPasskey(const QDBusObjectPath &, uint passkey, ushort)
    {
        emit m_p->log(QStringLiteral("car bluetooth: passkey %1").arg(pairingPasskeyText(passkey)));
    }
    void RequestConfirmation(const QDBusObjectPath &device, uint passkey, const QDBusMessage &msg)
    {
        m_p->agentRequestConfirmation(device.path(), passkey, msg);
    }
    void RequestAuthorization(const QDBusObjectPath &device, const QDBusMessage &msg)
    {
        m_p->agentAuthorize(device.path(), msg);
    }
    void AuthorizeService(const QDBusObjectPath &device, const QString &, const QDBusMessage &msg)
    {
        m_p->agentAuthorize(device.path(), msg);
    }
    void Cancel() { m_p->agentCancel(); }

private:
    BluetoothPairer *m_p;
};

BluetoothPairer::BluetoothPairer(QObject *parent)
    : QObject(parent)
{
    new BluetoothAgentAdaptor(this);
    connect(this, &BluetoothPairer::log, this, [](const QString &l) { qCInfo(lcBtPair).noquote() << l; });
    m_discoveryTimer.setInterval(1000);
    connect(&m_discoveryTimer, &QTimer::timeout, this, &BluetoothPairer::onDiscoveryTick);
    m_authTimer.setSingleShot(true);
    connect(&m_authTimer, &QTimer::timeout, this, &BluetoothPairer::onAuthTimeout);
}

BluetoothPairer::~BluetoothPairer()
{
    reset();
    if (m_agentRegistered) {
        QDBusMessage m = QDBusMessage::createMethodCall(kBluez, QStringLiteral("/org/bluez"),
                                                        QStringLiteral("org.bluez.AgentManager1"),
                                                        QStringLiteral("UnregisterAgent"));
        m << QVariant::fromValue(QDBusObjectPath(kAgentPath));
        bus().call(m, QDBus::Block, 2000);
    }
    if (bus().objectRegisteredAt(kAgentPath) == this)
        bus().unregisterObject(kAgentPath);
}

QString BluetoothPairer::adapterPath()
{
    for (int i = 0; i < 4; ++i) {
        const QString path = QStringLiteral("/org/bluez/hci%1").arg(i);
        if (adapterProperty(path, QStringLiteral("Address")).isValid())
            return path;
    }
    return QString();
}

QString BluetoothPairer::localAddress()
{
    const QString adapter = adapterPath();
    return adapter.isEmpty() ? QString()
                             : bluetoothAddressText(adapterProperty(adapter, QStringLiteral("Address")).toString());
}

void BluetoothPairer::attach(Session *session)
{
    for (auto &c : m_conns)
        disconnect(c);
    reset();
    m_session = session;
    if (!session)
        return;
    m_conns[0] = connect(session, &Session::bluetoothPairingResponse, this, &BluetoothPairer::pairingResponse);
    m_conns[1] = connect(session, &Session::bluetoothAuthenticationData, this, &BluetoothPairer::authenticationData);
    m_conns[2] = connect(this, &BluetoothPairer::authenticationResult, session, &Session::sendBluetoothAuthenticationResult);
    m_conns[3] = connect(session, &Session::finished, this, &BluetoothPairer::reset);
}

QString BluetoothPairer::devicePath() const
{
    return bluezDevicePath(m_adapter, m_car);
}

QVariant BluetoothPairer::deviceProperty(const QString &name) const
{
    QDBusMessage call = QDBusMessage::createMethodCall(kBluez, devicePath(), kProps, QStringLiteral("Get"));
    call << kDevice << name;
    const QDBusReply<QDBusVariant> reply = bus().call(call, QDBus::Block, 2000);
    return reply.isValid() ? reply.value().variant() : QVariant();
}

bool BluetoothPairer::deviceExists() const
{
    return deviceProperty(QStringLiteral("Address")).isValid();
}

bool BluetoothPairer::registerAgent()
{
    if (m_agentRegistered)
        return true;
    if (bus().objectRegisteredAt(kAgentPath) != this && !bus().registerObject(kAgentPath, this)) {
        emit log(QStringLiteral("car bluetooth: can't export the pairing agent at %1").arg(kAgentPath));
        return false;
    }
    QDBusMessage m = QDBusMessage::createMethodCall(kBluez, QStringLiteral("/org/bluez"),
                                                    QStringLiteral("org.bluez.AgentManager1"),
                                                    QStringLiteral("RegisterAgent"));
    m << QVariant::fromValue(QDBusObjectPath(kAgentPath)) << QStringLiteral("KeyboardDisplay");
    const QDBusMessage reply = bus().call(m, QDBus::Block, 5000);
    if (reply.type() == QDBusMessage::ErrorMessage && !reply.errorName().endsWith(QLatin1String("AlreadyExists"))) {
        // Sailfish OS: only the privileged group may (docs/integration.md).
        emit log(QStringLiteral("car bluetooth: BlueZ refused the pairing agent: %1").arg(reply.errorMessage()));
        return false;
    }
    m_agentRegistered = true;
    return true;
}

void BluetoothPairer::pairingResponse(bool ok, bool alreadyPaired, const QString &carAddress)
{
    const QString car = bluetoothAddressText(carAddress);
    // Some cars answer twice (a Honda: "accepted", then "already paired" a
    // second later). Carry on with what the first answer started; starting
    // over would cancel a pairing or a connection that is under way.
    if (ok && !car.isEmpty() && car == m_car && (m_busy || m_connected)) {
        m_carSaysPaired = alreadyPaired;
        return;
    }
    reset();
    if (!ok)
        return;
    m_car = car;
    m_carSaysPaired = alreadyPaired;
    if (m_car.isEmpty()) {
        emit log(QStringLiteral("car bluetooth: the car didn't give its address; pair it in the car's Bluetooth menu"));
        return;
    }
    m_adapter = adapterPath();
    if (m_adapter.isEmpty()) {
        emit log(QStringLiteral("car bluetooth: no Bluetooth adapter"));
        return;
    }
    if (!adapterProperty(m_adapter, QStringLiteral("Powered")).toBool()) {
        emit log(QStringLiteral("car bluetooth: Bluetooth is off; turn it on for calls through the car"));
        return;
    }
    switch (pairingStep(deviceProperty(QStringLiteral("Paired")).toBool())) {
    case PairingStep::Connect: connectCar(); break;
    case PairingStep::Pair: pair(); break;
    }
}

void BluetoothPairer::authenticationData(const QString &authData)
{
    m_authData = authData;
    answerPending();
}

void BluetoothPairer::reset()
{
    ++m_generation;
    m_discoveryTimer.stop();
    m_authTimer.stop();
    stopDiscovery();
    if (m_ask != Ask::None)
        bus().send(m_pendingReply.createErrorReply(kCanceled, QStringLiteral("the car disconnected")));
    m_ask = Ask::None;
    m_authData.clear();
    m_car.clear();
    m_busy = false;
    m_connected = false;
    m_carSaysPaired = false;
}

void BluetoothPairer::stopDiscovery()
{
    if (m_discovering && !m_adapter.isEmpty())
        bus().call(QDBusMessage::createMethodCall(kBluez, m_adapter, kAdapter, QStringLiteral("StopDiscovery")),
                   QDBus::Block, 2000);
    m_discovering = false;
}

void BluetoothPairer::connectCar()
{
    if (deviceProperty(QStringLiteral("Connected")).toBool()) {
        m_connected = true;
        emit log(QStringLiteral("car bluetooth: already connected to the car"));
        emit carConnected(m_car);
        return;
    }
    emit log(QStringLiteral("car bluetooth: connecting to the car"));
    const QDBusMessage m = QDBusMessage::createMethodCall(kBluez, devicePath(), kDevice, QStringLiteral("Connect"));
    auto *w = new QDBusPendingCallWatcher(bus().asyncCall(m, 30000), this);
    const int generation = m_generation;
    m_busy = true;
    connect(w, &QDBusPendingCallWatcher::finished, this, [this, w, generation] {
        w->deleteLater();
        if (generation != m_generation)
            return;
        m_busy = false;
        const QDBusPendingReply<> r = *w;
        if (!r.isError()) {
            m_connected = true;
            emit log(QStringLiteral("car bluetooth: connected to the car"));
            emit carConnected(m_car);
        } else if (r.error().message().contains(QLatin1String("key-missing"))) {
            // The one case where the old pairing is known to be dead.
            emit log(QStringLiteral("car bluetooth: the car has lost this phone's key; pairing again"));
            removeAndPair();
        } else {
            // Some profiles connect even when Connect reports an error.
            m_connected = deviceProperty(QStringLiteral("Connected")).toBool();
            emit log(QStringLiteral("car bluetooth: connecting: %1%2")
                         .arg(r.error().message(), m_connected ? QStringLiteral(" (connected anyway)") : QString()));
            if (m_connected)
                emit carConnected(m_car);
            else if (!m_carSaysPaired)
                emit log(QStringLiteral("car bluetooth: the car doesn't list this phone as paired; if calls don't "
                                        "come through, forget the car in the phone's Bluetooth settings and pair again"));
        }
    });
}

void BluetoothPairer::removeAndPair()
{
    QDBusMessage m = QDBusMessage::createMethodCall(kBluez, m_adapter, kAdapter, QStringLiteral("RemoveDevice"));
    m << QVariant::fromValue(QDBusObjectPath(devicePath()));
    const QDBusMessage reply = bus().call(m, QDBus::Block, 5000);
    if (reply.type() == QDBusMessage::ErrorMessage)
        emit log(QStringLiteral("car bluetooth: can't forget the old pairing: %1").arg(reply.errorMessage()));
    else
        emit log(QStringLiteral("car bluetooth: forgot the old pairing with the car"));
    pair();
}

void BluetoothPairer::pair()
{
    if (!registerAgent())
        return;
    if (deviceExists()) {
        startPairing();
        return;
    }
    // BlueZ only pairs with a device it has seen: look for the car (it is
    // discoverable while it waits for this phone).
    const QDBusMessage reply = bus().call(
        QDBusMessage::createMethodCall(kBluez, m_adapter, kAdapter, QStringLiteral("StartDiscovery")), QDBus::Block, 5000);
    if (reply.type() == QDBusMessage::ErrorMessage) {
        emit log(QStringLiteral("car bluetooth: can't look for the car: %1").arg(reply.errorMessage()));
        return;
    }
    emit log(QStringLiteral("car bluetooth: looking for the car"));
    m_busy = true;
    m_discovering = true;
    m_waited = 0;
    m_discoveryTimer.start();
}

void BluetoothPairer::onDiscoveryTick()
{
    if (deviceExists()) {
        m_discoveryTimer.stop();
        stopDiscovery();
        emit log(QStringLiteral("car bluetooth: found the car after %1 s").arg(m_waited));
        startPairing();
    } else if (++m_waited >= kDiscoverySec) {
        m_discoveryTimer.stop();
        stopDiscovery();
        m_busy = false;
        emit log(QStringLiteral("car bluetooth: the car didn't show up in %1 s; pair it in the car's Bluetooth menu")
                     .arg(kDiscoverySec));
    }
}

void BluetoothPairer::startPairing()
{
    emit log(QStringLiteral("car bluetooth: pairing with the car"));
    const QDBusMessage m = QDBusMessage::createMethodCall(kBluez, devicePath(), kDevice, QStringLiteral("Pair"));
    auto *w = new QDBusPendingCallWatcher(bus().asyncCall(m, kPairTimeoutMs), this);
    const int generation = m_generation;
    m_busy = true;
    connect(w, &QDBusPendingCallWatcher::finished, this, [this, w, generation] {
        w->deleteLater();
        if (generation != m_generation)
            return;
        m_busy = false;
        const QDBusPendingReply<> r = *w;
        if (r.isError()) {
            emit log(QStringLiteral("car bluetooth: pairing failed: %1").arg(r.error().message()));
            return;
        }
        emit log(QStringLiteral("car bluetooth: paired with the car"));
        QDBusMessage trust = QDBusMessage::createMethodCall(kBluez, devicePath(), kProps, QStringLiteral("Set"));
        trust << kDevice << QStringLiteral("Trusted") << QVariant::fromValue(QDBusVariant(true));
        bus().call(trust, QDBus::Block, 2000);
        connectCar();
    });
}

void BluetoothPairer::answerPending()
{
    if (m_ask == Ask::None || m_authData.isEmpty())
        return;
    m_authTimer.stop();
    bool match = true;
    switch (m_ask) {
    case Ask::Confirmation:
        if (pairingPasskeyMatches(m_authData, m_passkey)) {
            emit log(QStringLiteral("car bluetooth: the car's passkey matches"));
            bus().send(m_pendingReply.createReply());
        } else {
            emit log(QStringLiteral("car bluetooth: the car shows %1, BlueZ %2; refusing")
                         .arg(m_authData, pairingPasskeyText(m_passkey)));
            bus().send(m_pendingReply.createErrorReply(kRejected, QStringLiteral("passkey mismatch")));
            match = false;
        }
        break;
    case Ask::PinCode:
        bus().send(m_pendingReply.createReply(m_authData));
        break;
    case Ask::Passkey:
        bus().send(m_pendingReply.createReply(QVariant::fromValue(quint32(m_authData.toUInt()))));
        break;
    case Ask::None:
        break;
    }
    m_ask = Ask::None;
    emit authenticationResult(match);
}

void BluetoothPairer::onAuthTimeout()
{
    if (m_ask == Ask::None)
        return;
    if (m_ask == Ask::Confirmation) {
        // The car asked for this pairing over Android Auto, but sent no passkey to compare.
        emit log(QStringLiteral("car bluetooth: the car sent no passkey; accepting the pairing it asked for"));
        bus().send(m_pendingReply.createReply());
    } else {
        emit log(QStringLiteral("car bluetooth: the car sent no PIN; the pairing fails"));
        bus().send(m_pendingReply.createErrorReply(kCanceled, QStringLiteral("no PIN from the car")));
    }
    m_ask = Ask::None;
}

// ------------------------------------------------------------------ org.bluez.Agent1

bool BluetoothPairer::isCar(const QString &device, const QDBusMessage &msg)
{
    if (!m_car.isEmpty() && device == devicePath())
        return true;
    msg.setDelayedReply(true);
    bus().send(msg.createErrorReply(kRejected, QStringLiteral("not the car")));
    return false;
}

void BluetoothPairer::ask(Ask what, const QDBusMessage &msg)
{
    if (m_ask != Ask::None) // BlueZ asks one thing at a time; drop a stale one
        bus().send(m_pendingReply.createErrorReply(kCanceled, QStringLiteral("superseded")));
    msg.setDelayedReply(true);
    m_pendingReply = msg;
    m_ask = what;
    m_authTimer.start(kAuthWaitMs);
    answerPending();
}

void BluetoothPairer::agentRelease()
{
    m_agentRegistered = false;
}

QString BluetoothPairer::agentRequestPinCode(const QString &device, const QDBusMessage &msg)
{
    if (isCar(device, msg))
        ask(Ask::PinCode, msg);
    return QString();
}

quint32 BluetoothPairer::agentRequestPasskey(const QString &device, const QDBusMessage &msg)
{
    if (isCar(device, msg))
        ask(Ask::Passkey, msg);
    return 0;
}

void BluetoothPairer::agentRequestConfirmation(const QString &device, quint32 passkey, const QDBusMessage &msg)
{
    if (!isCar(device, msg))
        return;
    emit log(QStringLiteral("car bluetooth: BlueZ asks to confirm %1").arg(pairingPasskeyText(passkey)));
    m_passkey = passkey;
    ask(Ask::Confirmation, msg);
}

void BluetoothPairer::agentAuthorize(const QString &device, const QDBusMessage &msg)
{
    isCar(device, msg); // the car: an empty (success) reply; anything else: rejected
}

void BluetoothPairer::agentCancel()
{
    if (m_ask != Ask::None)
        emit log(QStringLiteral("car bluetooth: BlueZ cancelled the pairing"));
    m_authTimer.stop();
    m_ask = Ask::None;
}

} // namespace carfish

#include "bluetoothpairer.moc"
