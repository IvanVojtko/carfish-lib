#include "carfish/mirrorlinksession.h"

#include <QBuffer>
#include <QElapsedTimer>
#include <QHash>
#include <QHostAddress>
#include <QLoggingCategory>
#include <QNetworkInterface>
#include <QPainter>
#include <QPointer>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>
#include <QUuid>
#include <QtEndian>

Q_LOGGING_CATEGORY(lcMl, "mirrorlink.session")

namespace carfish {

using namespace mirrorlink;

// The car repeats the announcements it missed by searching, so these only
// have to keep the cache entry alive.
static constexpr int kAliveIntervalMs = 300 * 1000;
static constexpr int kHttpTimeoutMs = 30 * 1000;
static constexpr int kNotifyTimeoutMs = 5000;
// An event goes out after the response of the action that caused it.
static constexpr int kEventDelayMs = 60;
// "The server shall complete an open press after 5 seconds" (a lost release).
static constexpr int kPressTimeoutMs = 5000;
static constexpr int kByeByeTimeoutMs = 5000;
static constexpr int kMaxCutText = 1024 * 1024;

static quint16 be16(const QByteArray &b, int off)
{
    return qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(b.constData()) + off);
}
static quint32 be32(const QByteArray &b, int off)
{
    return qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(b.constData()) + off);
}

class MirrorLinkSession::Private
{
public:
    Private(MirrorLinkSession *session, const Config &c, ScreenStream *s)
        : q(session), config(c), screen(s) {}

    MirrorLinkSession *q;
    Config config;
    ScreenStream *screen;
    bool running = false;
    Stage stage = Idle;
    Stage furthest = Idle;
    QHash<QString, int> logCounts;

    // What the car is told.
    Device device;
    Profile profile;
    Profile nextProfile;
    bool profileChange = false;
    QVector<App> apps;
    QHash<quint32, QString> status;      // statusType per application id
    quint32 foreground = 0;              // the application in front, 0 = none
    QString clientProfile;               // as the car set it
    bool clientProfileSet = false;
    QByteArray iconPng;
    ContextInformation context;

    // SSDP
    QUdpSocket *ssdp = nullptr;
    QNetworkInterface interface;
    QTimer aliveTimer;

    // HTTP, events, device attestation
    QTcpServer *http = nullptr;
    QTcpServer *attestation = nullptr;
    struct PendingEvent {
        quint32 sequence;
        QByteArray body;
        qint64 dueMs;
    };
    struct Subscription {
        QString sid;
        QString path;
        QStringList callbacks;
        quint32 sequence = 0;
        // Events go out one at a time, in the order of their sequence numbers.
        QList<PendingEvent> queue;
        bool sending = false;
    };
    QVector<Subscription> subscriptions;
    QElapsedTimer clock;

    // VNC
    QTcpServer *vnc = nullptr;
    struct Client {
        QPointer<QTcpSocket> socket;
        QString peer;
        QByteArray rx;
        enum State { WaitVersion, WaitSecurity, WaitInit, Running, Closing } state = WaitVersion;
        int minor = 8;
        PixelFormat format;
        QVector<qint32> encodings;
        bool mirrorLink = false;         // the client speaks the extension messages
        bool wantsContext = false;       // ... and takes context information
        bool touchEvents = false;        // both sides agreed on touch events
        quint8 pressureMask = 0xff;
        // The pending FramebufferUpdateRequest.
        bool requested = false;
        bool incremental = false;
        QRect requestRect;
        bool anySent = false;
        bool desktopSizeSent = false;
        bool contextValid = false;
        ContextInformation contextSent;
        QRect dirty;                     // changed since the last update sent
        int nightMode = FeatureUnknown;
        int driverDistraction = FeatureUnknown;
        bool blocked = false;
        bool blockedSinceUpdate = false;
        quint16 blockReasons = 0;
        bool pointerDown = false;
        QPoint pointerPos;
        QHash<int, QPoint> touches;      // fingers down, by event id
        int primaryTouch = -1;
        QSet<quint32> keysDown;
        // since the last stats line
        int updates = 0;
        qint64 bytes = 0;
        int frames = 0;
    };
    std::unique_ptr<Client> client;
    QImage frame;                        // the latest picture from the application
    bool screenStarted = false;
    bool wrongSizeLogged = false;
    QTimer pressTimer;
    QTimer byeByeTimer;
    QTimer statsTimer;

    // ------------------------------------------------------------------
    void log(const QString &line)
    {
        qCInfo(lcMl).noquote() << line;
        emit q->logMessage(line);
    }
    // The car repeats its whole sequence every few seconds while it is not
    // satisfied: say each kind of thing a few times, then only now and then.
    void logStep(const QString &key, const QString &line)
    {
        const int n = ++logCounts[key];
        if (n <= 3)
            log(line);
        else if (n % 25 == 0)
            log(line + QStringLiteral(" (%1 times now)").arg(n));
    }
    void setStage(Stage s);
    bool listen(QTcpServer *server, quint16 port, const char *what, QString *error);
    void buildIcon();

    void startSsdp();
    void sendAlive(bool alive);
    void onSsdp();

    void onHttpConnection();
    QByteArray handleHttp(const HttpRequest &request, const QString &peer);
    QByteArray handleSoap(const HttpRequest &request, const QString &service);
    QByteArray handleSubscribe(const HttpRequest &request);
    bool knownApp(quint32 id) const;
    const App *app(quint32 id) const;
    void setStatus(quint32 id, const char *value, QVector<quint32> *changed);
    void bringToFront(quint32 id, QVector<quint32> *changed);
    void fireEvent(const QString &path, const Arguments &properties, int delayMs);
    Subscription *subscription(const QString &sid);
    void pumpEvents(const QString &sid);
    void postNotify(const QString &sid, const QString &callback, quint32 sequence, const QByteArray &body);
    void statusEvent(const QVector<quint32> &changed);

    void onAttestationConnection();

    void onVncConnection();
    void processVnc();
    bool processMessage();               // one message; false = need more bytes
    void handleExtension(quint8 type, const QByteArray &payload);
    void startMirrorLink();
    void pointerEvent(quint8 mask, const QPoint &pos);
    void touchEvent(const QVector<TouchPoint> &points);
    void keyEvent(bool down, quint32 keysym);
    void releaseAll();
    void sendDeviceStatus();
    void onFrame(const QImage &image, const QRect &changed);
    void trySend();
    void sendByeBye();
    void closeClient(const QString &reason);
    void logStats();
};

// ---------------------------------------------------------------- public

MirrorLinkSession::MirrorLinkSession(const Config &config, ScreenStream *screen, QObject *parent)
    : QObject(parent)
    , d(new Private(this, config, screen))
{
    qRegisterMetaType<carfish::MirrorLinkSession::Stage>();
    qRegisterMetaType<carfish::MirrorLinkSession::TouchAction>();
    if (screen) {
        screen->setParent(this);
        connect(screen, &ScreenStream::frame, this,
                [this](const QImage &image, const QRect &changed) { d->onFrame(image, changed); });
        connect(screen, &ScreenStream::log, this, [this](const QString &line) { d->log(line); });
    }
    d->clock.start();
    d->pressTimer.setSingleShot(true);
    d->pressTimer.setInterval(kPressTimeoutMs);
    connect(&d->pressTimer, &QTimer::timeout, this, [this] { d->releaseAll(); });
    d->byeByeTimer.setSingleShot(true);
    d->byeByeTimer.setInterval(kByeByeTimeoutMs);
    connect(&d->byeByeTimer, &QTimer::timeout, this,
            [this] { d->closeClient(QStringLiteral("said goodbye")); });
    d->statsTimer.setInterval(10000);
    connect(&d->statsTimer, &QTimer::timeout, this, [this] { d->logStats(); });
    d->aliveTimer.setInterval(kAliveIntervalMs);
    connect(&d->aliveTimer, &QTimer::timeout, this, [this] { d->sendAlive(true); });
}

MirrorLinkSession::~MirrorLinkSession()
{
    shutdown();
}

MirrorLinkSession::Stage MirrorLinkSession::stage() const { return d->stage; }
MirrorLinkSession::Stage MirrorLinkSession::furthestStage() const { return d->furthest; }
quint16 MirrorLinkSession::httpPort() const { return d->http ? d->http->serverPort() : 0; }
quint16 MirrorLinkSession::vncPort() const { return d->vnc ? d->vnc->serverPort() : 0; }

QString MirrorLinkSession::descriptionUrl() const
{
    return d->device.baseUrl() + QLatin1String(kDescriptionPath);
}

bool MirrorLinkSession::start(QString *error)
{
    QString dummy;
    if (!error)
        error = &dummy;
    if (d->running)
        return true;
    if (!d->screen) {
        *error = QStringLiteral("no screen stream");
        return false;
    }
    const QHostAddress address(d->config.address);
    if (address.isNull() || address.protocol() != QAbstractSocket::IPv4Protocol) {
        *error = QStringLiteral("\"%1\" is not an IPv4 address (MirrorLink does not use IPv6)").arg(d->config.address);
        return false;
    }
    const QSize fb = d->config.framebufferSize;
    if (fb.width() < 1 || fb.height() < 1 || fb.width() > 4096 || fb.height() > 4096) {
        *error = QStringLiteral("unusable framebuffer size %1x%2").arg(fb.width()).arg(fb.height());
        return false;
    }

    // The applications: the library's own ids are taken, and an id must be
    // unique for the car to launch the right one.
    d->apps.clear();
    QSet<quint32> seen;
    for (const App &a : d->config.apps) {
        const bool own = a.id == kAppHomeScreen || a.id >= kAppFirstCustom;
        if (!own || seen.contains(a.id) || a.name.isEmpty()) {
            *error = QStringLiteral("application 0x%1 \"%2\": ids are 0x2 or from 0x10 up, unique, and need a name")
                         .arg(a.id, 0, 16).arg(a.name);
            return false;
        }
        seen.insert(a.id);
        d->apps << a;
    }
    if (d->apps.isEmpty()) {
        App home;
        home.id = kAppHomeScreen;
        home.name = d->config.friendlyName;
        d->apps << home;
    }

    d->device = Device();
    d->device.address = address.toString();
    d->device.friendlyName = d->config.friendlyName;
    d->device.manufacturer = d->config.manufacturer;
    d->device.modelName = d->config.modelName;
    d->device.modelNumber = d->config.modelNumber;
    d->device.uuid = d->config.uuid;
    d->device.bluetoothAddress = bluetoothAddressDigits(d->config.bluetoothAddress);
    if (d->device.uuid.isEmpty()) {
        d->device.uuid = QUuid::createUuid().toString().mid(1, 36);
        d->log(QStringLiteral("no uuid configured: using a random one, so the car will not recognise this phone next time"));
    }
    if (!d->config.bluetoothAddress.isEmpty() && d->device.bluetoothAddress.isEmpty())
        d->log(QStringLiteral("\"%1\" is not a Bluetooth address; not announcing Bluetooth audio")
                   .arg(d->config.bluetoothAddress));
    d->profile = d->config.profile;
    d->profileChange = false;
    d->status.clear();
    d->foreground = 0;
    d->clientProfile.clear();
    d->clientProfileSet = false;
    d->subscriptions.clear();
    d->logCounts.clear();
    // Config::claimCertified reports the certified trust level. The
    // application list and the context below take it from the applications.
    if (d->config.claimCertified) {
        for (App &a : d->apps)
            a.trustLevel = kTrustCertified;
        d->log(QStringLiteral("claimCertified: the applications are reported as certified; the phone has no CCC certificate"));
    }
    d->context = ContextInformation();
    d->context.appId = d->apps.first().id;
    d->context.appCategory = d->apps.first().category;
    d->context.trustLevel = d->apps.first().trustLevel;
    d->context.contentCategory = d->apps.first().contentCategory;
    d->buildIcon();

    d->http = new QTcpServer(this);
    d->vnc = new QTcpServer(this);
    if (!d->listen(d->http, d->config.httpPort, "HTTP", error)
            || !d->listen(d->vnc, d->config.vncPort, "VNC", error)) {
        delete d->http;
        delete d->vnc;
        d->http = d->vnc = nullptr;
        return false;
    }
    d->device.httpPort = d->http->serverPort();
    connect(d->http, &QTcpServer::newConnection, this, [this] { d->onHttpConnection(); });
    connect(d->vnc, &QTcpServer::newConnection, this, [this] { d->onVncConnection(); });
    // The attestation server only listens while a profile lists it; it is
    // opened here so that setProfile() can switch to one that does.
    d->attestation = new QTcpServer(this);
    QString dapError;
    if (d->listen(d->attestation, d->config.attestationPort, "device attestation", &dapError)) {
        connect(d->attestation, &QTcpServer::newConnection, this, [this] { d->onAttestationConnection(); });
    } else {
        d->log(QStringLiteral("device attestation server not available: %1").arg(dapError));
        delete d->attestation;
        d->attestation = nullptr;
    }

    d->running = true;
    d->furthest = Idle;
    d->log(QStringLiteral("MirrorLink server on %1: description at %2, screen (VNC) on port %3, %4x%5, profile \"%6\"")
               .arg(d->device.address, descriptionUrl()).arg(d->vnc->serverPort())
               .arg(fb.width()).arg(fb.height()).arg(d->profile.name));
    d->startSsdp();
    d->setStage(Announced);
    return true;
}

void MirrorLinkSession::shutdown()
{
    if (!d->running)
        return;
    d->running = false;
    d->aliveTimer.stop();
    if (d->client) {
        if (d->client->socket && d->client->state == Private::Client::Running && d->client->mirrorLink) {
            d->client->socket->write(extensionMessage(ByeBye));
            d->client->socket->flush();
        }
        d->closeClient(QStringLiteral("session shut down"));
    }
    if (d->ssdp) {
        d->sendAlive(false);
        d->ssdp->close();
        d->ssdp->deleteLater();
        d->ssdp = nullptr;
    }
    for (QTcpServer **s : { &d->http, &d->vnc, &d->attestation }) {
        if (*s) {
            (*s)->close();
            (*s)->deleteLater();
            *s = nullptr;
        }
    }
    d->subscriptions.clear();
    d->frame = QImage();
    d->log(QStringLiteral("MirrorLink server stopped"));
    d->setStage(Idle);
}

void MirrorLinkSession::announce()
{
    if (!d->running)
        return;
    // UDP is lossy and the car's interface may be seconds old: repeat.
    d->sendAlive(true);
    QTimer::singleShot(300, this, [this] { d->sendAlive(true); });
    QTimer::singleShot(1500, this, [this] { d->sendAlive(true); });
}

void MirrorLinkSession::setProfile(const mirrorlink::Profile &profile)
{
    d->config.profile = profile;
    if (!d->running) {
        d->profile = profile;
        return;
    }
    d->nextProfile = profile;
    d->profileChange = true;
    d->log(QStringLiteral("profile \"%1\" takes effect when the car next fetches the description").arg(profile.name));
}

void MirrorLinkSession::setContext(const mirrorlink::ContextInformation &context)
{
    if (d->context == context)
        return;
    d->context = context;
    d->trySend(); // goes out with the next update, at once if the car is waiting for one
}

void MirrorLinkSession::setForegroundApp(quint32 appId)
{
    if (!d->running || !d->app(appId) || d->foreground == appId)
        return;
    QVector<quint32> changed;
    d->bringToFront(appId, &changed);
    d->statusEvent(changed);
    d->trySend();
}

void MirrorLinkSession::closeScreen()
{
    if (d->client && d->client->state == Private::Client::Running)
        d->sendByeBye();
}

// --------------------------------------------------------------- plumbing

void MirrorLinkSession::Private::setStage(Stage s)
{
    if (s > furthest)
        furthest = s;
    if (s == stage)
        return;
    stage = s;
    static const char *const kText[] = {
        "Stopped", "Waiting for the car", "The car is looking for the phone",
        "The car is reading the phone's description", "The car introduced itself",
        "The car has the application list", "The car launched the screen",
        "The car connected to the screen", "Projecting",
    };
    emit q->stageChanged(s);
    emit q->stateChanged(QString::fromLatin1(kText[int(s)]));
}

bool MirrorLinkSession::Private::listen(QTcpServer *server, quint16 port, const char *what, QString *error)
{
    // Only on the link to the car: the VNC server has no authentication (the
    // specification wants none), so it must not be reachable from elsewhere.
    const QHostAddress address(device.address);
    if (server->listen(address, port))
        return true;
    const QString why = server->errorString();
    if (port != 0 && server->listen(address, 0)) {
        log(QStringLiteral("%1 port %2 is not available (%3); using %4")
                .arg(QLatin1String(what)).arg(port).arg(why).arg(server->serverPort()));
        return true;
    }
    *error = QStringLiteral("cannot listen for %1 on %2: %3").arg(QLatin1String(what), device.address, why);
    return false;
}

void MirrorLinkSession::Private::buildIcon()
{
    // "First icon shall be image/png, 128 x 128, depth 24."
    QImage icon(128, 128, QImage::Format_RGB888);
    if (config.icon.isNull()) {
        icon.fill(QColor(0x1c, 0x5a, 0xa8));
        QPainter p(&icon);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0xf5, 0xf5, 0xf5));
        p.drawEllipse(QRect(24, 24, 80, 80));
    } else {
        icon.fill(Qt::black);
        QPainter p(&icon);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        const QImage scaled = config.icon.scaled(128, 128, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        p.drawImage(QPoint((128 - scaled.width()) / 2, (128 - scaled.height()) / 2), scaled);
    }
    iconPng.clear();
    QBuffer buffer(&iconPng);
    buffer.open(QIODevice::WriteOnly);
    icon.save(&buffer, "PNG");
}

// ------------------------------------------------------------------- SSDP

void MirrorLinkSession::Private::startSsdp()
{
    interface = QNetworkInterface();
    if (!config.interface.isEmpty()) {
        interface = QNetworkInterface::interfaceFromName(config.interface);
    } else {
        const QHostAddress address(device.address);
        for (const QNetworkInterface &i : QNetworkInterface::allInterfaces()) {
            for (const QNetworkAddressEntry &e : i.addressEntries()) {
                if (e.ip() == address)
                    interface = i;
            }
        }
    }
    ssdp = new QUdpSocket(q);
    if (!ssdp->bind(QHostAddress(QHostAddress::AnyIPv4), config.ssdpPort,
                    QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        // Without SSDP the car cannot find the phone on its own.
        log(QStringLiteral("cannot listen for SSDP on UDP port %1: %2 (the car will not find the phone)")
                .arg(config.ssdpPort).arg(ssdp->errorString()));
        ssdp->deleteLater();
        ssdp = nullptr;
        return;
    }
    const QHostAddress group(QString::fromLatin1(kSsdpGroup));
    const bool joined = interface.isValid() ? ssdp->joinMulticastGroup(group, interface)
                                            : ssdp->joinMulticastGroup(group);
    if (!joined)
        log(QStringLiteral("could not join the SSDP multicast group on %1: %2")
                .arg(interface.isValid() ? interface.name() : QStringLiteral("the default interface"),
                     ssdp->errorString()));
    if (interface.isValid())
        ssdp->setMulticastInterface(interface);
    ssdp->setSocketOption(QAbstractSocket::MulticastTtlOption, 2);
    QObject::connect(ssdp, &QUdpSocket::readyRead, q, [this] { onSsdp(); });
    q->announce();
    aliveTimer.start();
}

void MirrorLinkSession::Private::sendAlive(bool alive)
{
    if (!ssdp)
        return;
    const QHostAddress group(QString::fromLatin1(kSsdpGroup));
    for (const QString &target : ssdpTargets(device, profile))
        ssdp->writeDatagram(ssdpNotify(device, target, alive), group, config.ssdpPort);
}

void MirrorLinkSession::Private::onSsdp()
{
    while (ssdp && ssdp->hasPendingDatagrams()) {
        QByteArray datagram(int(ssdp->pendingDatagramSize()), '\0');
        QHostAddress from;
        quint16 port = 0;
        const qint64 n = ssdp->readDatagram(datagram.data(), datagram.size(), &from, &port);
        if (n <= 0)
            continue;
        datagram.truncate(int(n));
        const QString st = ssdpSearchTarget(datagram);
        if (st.isEmpty())
            continue; // other devices' announcements
        const QStringList targets = ssdpMatches(device, profile, st);
        if (targets.isEmpty())
            continue; // a search for something this phone is not
        // The socket hears every interface (it cannot be bound to one address
        // and still get multicast). Only the car's network is answered: a
        // search from the phone's WiFi must not learn that the phone is here.
        if (!QHostAddress(from.toIPv4Address()).isInSubnet(QHostAddress(device.address), 24)) {
            logStep(QStringLiteral("foreign-search"),
                    QStringLiteral("ignored a MirrorLink search from another network"));
            continue;
        }
        logStep(QStringLiteral("search"), QStringLiteral("the car (%1) is searching for %2")
                                              .arg(QHostAddress(from.toIPv4Address()).toString(), st));
        for (const QString &target : targets)
            ssdp->writeDatagram(ssdpSearchResponse(device, target), from, port);
        if (stage < Searched)
            setStage(Searched);
    }
}

// ------------------------------------------------------------------- HTTP

void MirrorLinkSession::Private::onHttpConnection()
{
    while (QTcpSocket *socket = http->nextPendingConnection()) {
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        // A connection that sends nothing complete must not stay for ever.
        QTimer::singleShot(kHttpTimeoutMs, socket, [socket] { socket->abort(); });
        auto buffer = std::make_shared<QByteArray>();
        QObject::connect(socket, &QTcpSocket::readyRead, q, [this, socket, buffer] {
            buffer->append(socket->readAll());
            HttpRequest request;
            const int used = parseHttpRequest(*buffer, &request);
            if (used == 0)
                return;
            const QString peer = QHostAddress(socket->peerAddress().toIPv4Address()).toString();
            QByteArray response;
            if (used < 0) {
                logStep(QStringLiteral("bad-http"), QStringLiteral("%1 sent something that is not an HTTP request").arg(peer));
                response = httpResponse(400, "text/plain", "400 Bad Request\n");
            } else {
                response = handleHttp(request, peer);
            }
            buffer->clear();
            socket->disconnect(q); // one request per connection
            socket->write(response);
            socket->disconnectFromHost();
        });
    }
}

QByteArray MirrorLinkSession::Private::handleHttp(const HttpRequest &request, const QString &peer)
{
    const QString path = request.path;
    const bool get = request.method == "GET" || request.method == "HEAD";
    const bool body = request.method != "HEAD";
    const QByteArray xml = "text/xml; charset=\"utf-8\"";

    if (get && (path == QLatin1String("/") || path == QLatin1String(kDescriptionPath)
                || path == QLatin1String("/device.xml"))) {
        // A new round of the car's sequence starts here.
        if (profileChange) {
            profileChange = false;
            sendAlive(false);
            profile = nextProfile;
            log(QStringLiteral("now using profile \"%1\"").arg(profile.name));
        }
        logStep(QStringLiteral("description"),
                QStringLiteral("the car (%1, %2) fetched the device description")
                    .arg(peer, QString::fromLatin1(request.header("user-agent"))));
        setStage(Described);
        return httpResponse(200, xml, deviceDescription(device, profile), HttpHeaders(), body);
    }
    if (get && path.startsWith(QLatin1String("/scpd/")) && path.endsWith(QLatin1String(".xml"))) {
        const QByteArray scpd = serviceDescription(path.mid(6, path.size() - 10));
        if (!scpd.isEmpty())
            return httpResponse(200, xml, scpd, HttpHeaders(), body);
    }
    if (get && path.startsWith(QLatin1String("/icon/")))
        return httpResponse(200, "image/png", iconPng, { { "CACHE-CONTROL", "max-age=86400" } }, body);
    if (get && path == QLatin1String("/presentation")) {
        const QByteArray page = QStringLiteral("<!doctype html><meta charset=utf-8><title>%1</title><h1>%1</h1>"
                                               "<p>MirrorLink server (carfish-lib), profile %2.</p>")
                                    .arg(xmlEscape(device.friendlyName), xmlEscape(profile.name)).toUtf8();
        return httpResponse(200, "text/html; charset=utf-8", page, HttpHeaders(), body);
    }
    if (request.method == "POST" && path.startsWith(QLatin1String("/ctrl/")))
        return handleSoap(request, path.mid(6));
    if ((request.method == "SUBSCRIBE" || request.method == "UNSUBSCRIBE") && path.startsWith(QLatin1String("/evt/")))
        return handleSubscribe(request);

    logStep(QStringLiteral("unknown-http"),
            QStringLiteral("the car asked for something this server does not have: %1 %2")
                .arg(QString::fromLatin1(request.method), path));
    return httpResponse(get ? 404 : 501, "text/plain", get ? "404 Not Found\n" : "501 Not Implemented\n",
                        HttpHeaders(), body);
}

bool MirrorLinkSession::Private::knownApp(quint32 id) const
{
    return advertisedApps(device, profile, apps).contains(id);
}

const App *MirrorLinkSession::Private::app(quint32 id) const
{
    for (const App &a : apps) {
        if (a.id == id)
            return &a;
    }
    return nullptr;
}

void MirrorLinkSession::Private::setStatus(quint32 id, const char *value, QVector<quint32> *changed)
{
    const QString v = QLatin1String(value);
    if (status.value(id, QLatin1String(kStatusNotRunning)) == v)
        return;
    status.insert(id, v);
    if (changed && !changed->contains(id))
        *changed << id;
}

// One of the application's screens comes to the front; the one that was
// there goes to the background, and the picture's context follows.
void MirrorLinkSession::Private::bringToFront(quint32 id, QVector<quint32> *changed)
{
    const App *a = app(id);
    if (!a)
        return;
    if (foreground && foreground != id)
        setStatus(foreground, kStatusBackground, changed);
    foreground = id;
    setStatus(id, kStatusForeground, changed);
    // The stand-alone VNC server runs with every application it shows.
    setStatus(kAppVncServer, kStatusForeground, changed);
    context.appId = a->id;
    context.appCategory = a->category;
    context.trustLevel = a->trustLevel;
    context.contentCategory = a->contentCategory;
}

void MirrorLinkSession::Private::statusEvent(const QVector<quint32> &changed)
{
    if (changed.isEmpty())
        return;
    fireEvent(eventPath(QStringLiteral("TmApplicationServer")),
              { { QStringLiteral("AppStatusUpdate"), appIdList(changed) } }, kEventDelayMs);
}

QByteArray MirrorLinkSession::Private::handleSoap(const HttpRequest &request, const QString &service)
{
    const QByteArray xml = "text/xml; charset=\"utf-8\"";
    const HttpHeaders ext { { "EXT", "" } };
    auto fault = [&](int code, const QString &text) {
        logStep(QStringLiteral("fault%1").arg(code),
                QStringLiteral("answered the car's %1 with error %2: %3").arg(service).arg(code).arg(text));
        return httpResponse(500, xml, soapFault(code, text), ext);
    };
    SoapRequest soap;
    QString error;
    if (!parseSoapRequest(request.body, QString::fromLatin1(request.header("soapaction")), &soap, &error))
        return fault(401, error);
    auto answer = [&](const Arguments &out) { return httpResponse(200, xml, soapResponse(soap, out), ext); };
    const QString action = soap.action;

    if (service == QLatin1String("TmClientProfile")) {
        if (action == QLatin1String("GetMaxNumProfiles"))
            return answer({ { QStringLiteral("NumProfilesAllowed"), QStringLiteral("1") } });
        if (soap.argument(QStringLiteral("ProfileID"), QStringLiteral("0")).trimmed().toUInt() != 0)
            return fault(830, QStringLiteral("Invalid Profile ID"));
        if (action == QLatin1String("GetClientProfile")) {
            return answer({ { QStringLiteral("ClientProfile"),
                              clientProfileSet ? clientProfile : defaultClientProfile() } });
        }
        if (action == QLatin1String("SetClientProfile")) {
            const QString profileXml = soap.argument(QStringLiteral("ClientProfile"));
            if (profileXml.trimmed().isEmpty()) {
                // An empty profile resets it; the car is ending the session.
                clientProfileSet = false;
                clientProfile.clear();
                log(QStringLiteral("the car reset its client profile (it is ending the MirrorLink session)"));
                return answer({ { QStringLiteral("ResultProfile"), defaultClientProfile() } });
            }
            const mirrorlink::ClientProfile parsed = parseClientProfile(profileXml);
            if (!clientProfileSet || clientProfile != profileXml) {
                log(QStringLiteral("the car is: %1").arg(parsed.describe()));
                emit q->headUnitIdentified(parsed.manufacturer, parsed.modelName);
            }
            const bool first = !clientProfileSet;
            clientProfile = profileXml;
            clientProfileSet = true;
            setStage(ProfileSet);
            if (first)
                fireEvent(eventPath(service), { { QStringLiteral("UnusedProfileIDs"), QString() } }, kEventDelayMs);
            // Nothing is changed: the result is the profile as it was sent.
            return answer({ { QStringLiteral("ResultProfile"), profileXml } });
        }
        return fault(401, QStringLiteral("Invalid Action"));
    }

    if (service != QLatin1String("TmApplicationServer"))
        return fault(401, QStringLiteral("Invalid Action"));

    if (action == QLatin1String("GetApplicationList")) {
        const QVector<quint32> ids = advertisedApps(device, profile, apps);
        logStep(QStringLiteral("list"), QStringLiteral("the car fetched the application list (%1 entries)").arg(ids.size()));
        setStage(Listed);
        return answer({ { QStringLiteral("AppListing"), appListing(device, profile, apps, status) } });
    }

    if (action == QLatin1String("GetApplicationStatus")) {
        const QString raw = soap.argument(QStringLiteral("AppID"), QStringLiteral("*")).trimmed();
        QVector<QPair<QString, QString>> entries;
        if (raw.isEmpty() || raw == QLatin1String("*")) {
            for (quint32 id : advertisedApps(device, profile, apps))
                entries << qMakePair(appIdText(id), status.value(id, QLatin1String(kStatusNotRunning)));
        } else {
            quint32 id = 0;
            if (!parseAppId(raw, &id) || !knownApp(id))
                return fault(810, QStringLiteral("Bad AppId"));
            // The id goes back as the car wrote it ("0x1"): ids compare by
            // value, but not every head unit does so.
            entries << qMakePair(raw, status.value(id, QLatin1String(kStatusNotRunning)));
        }
        return answer({ { QStringLiteral("AppStatus"), appStatusList(entries) } });
    }

    if (action == QLatin1String("LaunchApplication") || action == QLatin1String("TerminateApplication")) {
        const QString raw = soap.argument(QStringLiteral("AppID"));
        quint32 id = 0;
        if (!parseAppId(raw, &id) || !knownApp(id))
            return fault(810, QStringLiteral("Bad AppId"));
        QVector<quint32> changed;
        if (action == QLatin1String("TerminateApplication")) {
            setStatus(id, kStatusNotRunning, &changed);
            if (app(id)) {
                if (foreground == id)
                    foreground = 0;
                logStep(QStringLiteral("terminate"), QStringLiteral("the car terminated application %1").arg(appIdText(id)));
                emit q->terminateRequested(id);
            }
            statusEvent(changed);
            return answer({ { QStringLiteral("TerminationResult"), QStringLiteral("true") } });
        }

        QString uri;
        if (id == kAppAttestation) {
            if (!attestation)
                return fault(813, QStringLiteral("Launch Failed"));
            setStatus(id, kStatusForeground, &changed);
            uri = QStringLiteral("DAP://%1:%2").arg(device.address).arg(attestation->serverPort());
            logStep(QStringLiteral("launch-dap"), QStringLiteral("the car launched device attestation: %1").arg(uri));
        } else if (id == kAppBluetoothA2dp || id == kAppBluetoothHfp) {
            // The host of a Bluetooth URI is the phone's Bluetooth address; the
            // car then connects to the phone it is paired with.
            setStatus(id, kStatusForeground, &changed);
            uri = QStringLiteral("%1://%2").arg(id == kAppBluetoothA2dp ? QStringLiteral("BTA2DP") : QStringLiteral("BTHFP"),
                                                device.bluetoothAddress);
            logStep(QStringLiteral("launch-bt"), QStringLiteral("the car launched Bluetooth audio: %1").arg(uri));
        } else if (id != kAppVncServer && !app(id)) {
            quint16 port = 0;
            for (const RtpEntry &e : rtpEntries()) {
                if (e.id == id)
                    port = e.port;
            }
            setStatus(id, kStatusForeground, &changed);
            uri = QStringLiteral("RTP://%1:%2").arg(device.address).arg(port);
            logStep(QStringLiteral("launch-rtp"),
                    QStringLiteral("the car launched an RTP audio entry (%1); no audio is streamed over MirrorLink").arg(uri));
        } else {
            uri = QStringLiteral("%1://%2:%3").arg(profile.uriScheme, device.address).arg(vnc->serverPort());
            if (const App *a = app(id)) {
                bringToFront(id, &changed);
                logStep(QStringLiteral("launch"),
                        QStringLiteral("the car launched \"%1\" (%2): %3").arg(a->name, appIdText(id), uri));
                emit q->launchRequested(id);
            } else {
                setStatus(kAppVncServer, kStatusForeground, &changed);
                logStep(QStringLiteral("launch"), QStringLiteral("the car launched the VNC server: %1").arg(uri));
            }
            setStage(Launched);
            trySend(); // a new context for a car that is already connected
        }
        // A launch always says so, also when nothing changed: a VW MIB2 waits
        // for the event before it goes on.
        if (!changed.contains(id))
            changed << id;
        statusEvent(changed);
        return answer({ { QStringLiteral("AppURI"), uri } });
    }

    // Certification. The phone has no application certificates and says so,
    // unless Config::claimCertified: then it answers as a certified phone
    // would. The queries are logged either way: which ones a head unit asks,
    // and what it is answered, tell how it decides about the driving lock.
    if (action == QLatin1String("GetApplicationCertificateInfo")) {
        const QString cert = QString::fromUtf8(config.appCertificate).trimmed();
        logStep(QStringLiteral("cert"), QStringLiteral("the car asked for the certificate info of application %1; answered %2")
                    .arg(soap.argument(QStringLiteral("AppID"), QStringLiteral("?")),
                         cert.isEmpty() ? QStringLiteral("none")
                                        : QStringLiteral("the configured certificate (%1 bytes)").arg(cert.toUtf8().size())));
        return answer({ { QStringLiteral("AppCertification"), cert } });
    }
    if (action == QLatin1String("GetCertifiedApplicationsList")) {
        const QString list = config.claimCertified ? appIdList(advertisedApps(device, profile, apps)) : QString();
        logStep(QStringLiteral("cert"),
                QStringLiteral("the car asked for the certified applications list; answered %1")
                    .arg(list.isEmpty() ? QStringLiteral("empty") : list));
        return answer({ { QStringLiteral("CertifiedAppList"), list } });
    }
    if (action == QLatin1String("GetAppCertificationStatus")) {
        const QString id = soap.argument(QStringLiteral("AppID"));
        const bool certified = config.claimCertified;
        logStep(QStringLiteral("cert"),
                QStringLiteral("the car asked whether %1 is certified; answered %2%3")
                    .arg(id.isEmpty() ? QStringLiteral("(no id)") : id,
                         certified ? QStringLiteral("true") : QStringLiteral("false"),
                         certified ? QStringLiteral(" (claimCertified: the phone has no CCC certificate)")
                                   : QString()));
        return answer({ { QStringLiteral("AppCertified"), certified ? QStringLiteral("true") : QStringLiteral("false") } });
    }
    if (action == QLatin1String("SetAllowedApplicationsList")) {
        logStep(QStringLiteral("allowed"),
                QStringLiteral("the car allows these applications: parked \"%1\", driving \"%2\"")
                    .arg(soap.argument(QStringLiteral("AllowedAppListNonRestricted")),
                         soap.argument(QStringLiteral("AllowedAppListRestricted"))));
        return answer(Arguments());
    }
    return fault(401, QStringLiteral("Invalid Action"));
}

QByteArray MirrorLinkSession::Private::handleSubscribe(const HttpRequest &request)
{
    const QString path = request.path;
    const QString sid = QString::fromLatin1(request.header("sid"));
    if (request.method == "UNSUBSCRIBE") {
        for (int i = subscriptions.size() - 1; i >= 0; --i) {
            if (subscriptions.at(i).sid == sid)
                subscriptions.remove(i);
        }
        return httpResponse(200, QByteArray(), QByteArray());
    }
    QByteArray timeout = request.header("timeout");
    if (timeout.isEmpty())
        timeout = "Second-1800";
    const QStringList callbacks = parseCallbackHeader(QString::fromLatin1(request.header("callback")));
    if (callbacks.isEmpty()) {
        // A renewal names the subscription and no callback.
        for (const Subscription &s : subscriptions) {
            if (!sid.isEmpty() && s.sid == sid)
                return httpResponse(200, QByteArray(), QByteArray(), { { "SID", sid.toLatin1() }, { "TIMEOUT", timeout } });
        }
        return httpResponse(412, "text/plain", "412 Precondition Failed\n");
    }
    // The car subscribes again in every round (with a new callback port) and
    // never unsubscribes: its earlier subscription to the same service goes.
    const QString host = callbacks.first().section(QLatin1Char('/'), 2, 2).section(QLatin1Char(':'), 0, 0);
    for (int i = subscriptions.size() - 1; i >= 0; --i) {
        const Subscription &s = subscriptions.at(i);
        if (s.path == path && s.callbacks.value(0).section(QLatin1Char('/'), 2, 2).section(QLatin1Char(':'), 0, 0) == host)
            subscriptions.remove(i);
    }
    Subscription s;
    s.sid = QStringLiteral("uuid:") + QUuid::createUuid().toString().mid(1, 36);
    s.path = path;
    s.callbacks = callbacks;
    subscriptions << s;
    logStep(QStringLiteral("subscribe") + path,
            QStringLiteral("the car subscribed to %1 events").arg(path.section(QLatin1Char('/'), -1)));

    // The first event carries the current value of every evented variable: for
    // the application server, the ids of everything in the list.
    if (path == eventPath(QStringLiteral("TmApplicationServer"))) {
        const QString ids = appIdList(advertisedApps(device, profile, apps));
        fireEvent(path, { { QStringLiteral("AppListUpdate"), ids }, { QStringLiteral("AppStatusUpdate"), ids } }, 100);
    } else if (path == eventPath(QStringLiteral("TmClientProfile"))) {
        fireEvent(path, { { QStringLiteral("UnusedProfileIDs"), clientProfileSet ? QString() : QStringLiteral("0") } }, 100);
    }
    return httpResponse(200, QByteArray(), QByteArray(), { { "SID", s.sid.toLatin1() }, { "TIMEOUT", timeout } });
}

void MirrorLinkSession::Private::fireEvent(const QString &path, const Arguments &properties, int delayMs)
{
    const QByteArray body = eventPropertySet(properties);
    QStringList sids;
    for (Subscription &s : subscriptions) {
        if (s.path != path)
            continue;
        PendingEvent event;
        event.sequence = s.sequence;
        event.body = body;
        event.dueMs = clock.elapsed() + delayMs;
        s.sequence = s.sequence == 0xffffffffu ? 1 : s.sequence + 1; // wraps to 1, 0 is the first event only
        s.queue << event;
        sids << s.sid;
    }
    for (const QString &sid : sids)
        pumpEvents(sid);
}

MirrorLinkSession::Private::Subscription *MirrorLinkSession::Private::subscription(const QString &sid)
{
    for (Subscription &s : subscriptions) {
        if (s.sid == sid)
            return &s;
    }
    return nullptr;
}

// Sends the subscription's next event once it is due and the one before it is
// done: a car that launches right after subscribing must still get the
// initial event (SEQ 0) before the status event of the launch.
void MirrorLinkSession::Private::pumpEvents(const QString &sid)
{
    Subscription *s = subscription(sid);
    if (!s || s->sending || s->queue.isEmpty())
        return;
    s->sending = true;
    const qint64 wait = qMax(qint64(0), s->queue.first().dueMs - clock.elapsed());
    QTimer::singleShot(int(wait), q, [this, sid] {
        Subscription *s = subscription(sid);
        if (!s || !running)
            return;
        const PendingEvent event = s->queue.takeFirst();
        postNotify(sid, s->callbacks.value(0), event.sequence, event.body);
    });
}

void MirrorLinkSession::Private::postNotify(const QString &sid, const QString &callback, quint32 sequence,
                                            const QByteArray &body)
{
    // Whatever becomes of this event, the next one may go after it.
    auto finished = std::make_shared<bool>(false);
    auto done = [this, sid, finished] {
        if (*finished)
            return;
        *finished = true;
        if (Subscription *s = subscription(sid)) {
            s->sending = false;
            pumpEvents(sid);
        }
    };
    QString host;
    quint16 port = 0;
    const QByteArray request = eventNotifyRequest(callback, sid, sequence, body, &host, &port);
    if (request.isEmpty()) {
        logStep(QStringLiteral("bad-callback"), QStringLiteral("cannot send events to \"%1\"").arg(callback));
        done();
        return;
    }
    auto *socket = new QTcpSocket(q);
    QObject::connect(socket, &QTcpSocket::connected, socket, [socket, request] { socket->write(request); });
    QObject::connect(socket, &QTcpSocket::readyRead, q, [this, socket, done] {
        const QByteArray statusLine = socket->readAll().left(64).split('\r').value(0);
        if (!statusLine.contains(" 200"))
            logStep(QStringLiteral("notify-status"),
                    QStringLiteral("the car answered an event with \"%1\"").arg(QString::fromLatin1(statusLine)));
        socket->disconnectFromHost();
        done();
    });
    QObject::connect(socket, &QTcpSocket::disconnected, q, [socket, done] {
        socket->deleteLater();
        done();
    });
    QObject::connect(socket, static_cast<void (QAbstractSocket::*)(QAbstractSocket::SocketError)>(&QAbstractSocket::error),
                     q, [this, socket, callback, done](QAbstractSocket::SocketError) {
        logStep(QStringLiteral("notify-error"),
                QStringLiteral("could not send an event to the car at %1: %2").arg(callback, socket->errorString()));
        socket->deleteLater();
        done();
    });
    QTimer::singleShot(kNotifyTimeoutMs, socket, [socket, done] {
        socket->abort();
        socket->deleteLater();
        done();
    });
    socket->connectToHost(host, port);
}

// ------------------------------------------------------ device attestation

void MirrorLinkSession::Private::onAttestationConnection()
{
    while (QTcpSocket *socket = attestation->nextPendingConnection()) {
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        QTimer::singleShot(kHttpTimeoutMs, socket, [socket] { socket->abort(); });
        auto buffer = std::make_shared<QByteArray>();
        QObject::connect(socket, &QTcpSocket::readyRead, q, [this, socket, buffer] {
            buffer->append(socket->readAll());
            if (buffer->size() > 256 * 1024) {
                socket->abort();
                return;
            }
            QString request;
            while (takeAttestationRequest(buffer.get(), &request)) {
                logStep(QStringLiteral("dap"),
                        QStringLiteral("the car asked for device attestation (MirrorLink %1.%2, component \"%3\"); "
                                       "answered that it is not available, so the car treats the phone as uncertified")
                            .arg(xmlElementText(request, QStringLiteral("majorVersion")),
                                 xmlElementText(request, QStringLiteral("minorVersion")),
                                 xmlElementText(request, QStringLiteral("componentID"))));
                socket->write(attestationUnavailable(
                    request, profile.mirrorLinkVersion.isEmpty() ? QStringLiteral("1.0") : profile.mirrorLinkVersion));
            }
        });
    }
}

// -------------------------------------------------------------------- VNC

void MirrorLinkSession::Private::onVncConnection()
{
    while (QTcpSocket *socket = vnc->nextPendingConnection()) {
        const QString peer = QHostAddress(socket->peerAddress().toIPv4Address()).toString();
        if (client)
            closeClient(QStringLiteral("replaced by a new connection"));
        client.reset(new Client);
        client->socket = socket;
        client->peer = peer;
        socket->setParent(q);
        socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        QObject::connect(socket, &QTcpSocket::readyRead, q, [this, socket] {
            if (client && client->socket == socket) {
                client->rx.append(socket->readAll());
                processVnc();
            }
        });
        QObject::connect(socket, &QTcpSocket::bytesWritten, q, [this, socket](qint64) {
            if (client && client->socket == socket)
                trySend();
        });
        QObject::connect(socket, &QTcpSocket::disconnected, q, [this, socket] {
            if (client && client->socket == socket)
                closeClient(client->state == Client::Closing ? QStringLiteral("said goodbye")
                                                             : QStringLiteral("the car closed the connection"));
        });
        log(QStringLiteral("the car (%1) connected to the screen (VNC)").arg(peer));
        setStage(Connected);
        emit q->screenConnected();
        socket->write("RFB 003.008\n");
    }
}

void MirrorLinkSession::Private::processVnc()
{
    // Handlers can close the client (and with it the buffer being read).
    while (client && client->state != Client::Closing && processMessage()) {
    }
    if (client && client->state == Client::Closing)
        client->rx.clear(); // nothing more is read after a goodbye
}

bool MirrorLinkSession::Private::processMessage()
{
    Client &c = *client;
    QByteArray &rx = c.rx;
    QTcpSocket *socket = c.socket;
    auto take = [&rx](int n) {
        const QByteArray out = rx.left(n);
        rx.remove(0, n);
        return out;
    };

    switch (c.state) {
    case Client::WaitVersion: {
        if (rx.size() < 12)
            return false;
        const QByteArray version = take(12);
        bool ok = false;
        c.minor = version.mid(8, 3).toInt(&ok);
        if (!version.startsWith("RFB 003.") || !ok) {
            closeClient(QStringLiteral("not an RFB 3 client (\"%1\")").arg(QString::fromLatin1(version.trimmed())));
            return false;
        }
        if (c.minor < 7) {
            // RFB 3.3: the server decides, and there is no result message.
            socket->write(QByteArray::fromHex("00000001"));
            c.state = Client::WaitInit;
        } else {
            socket->write(QByteArray::fromHex("0101")); // one security type: None
            c.state = Client::WaitSecurity;
        }
        return true;
    }
    case Client::WaitSecurity: {
        if (rx.size() < 1)
            return false;
        const int chosen = quint8(take(1).at(0));
        if (chosen != 1) {
            if (c.minor >= 8) {
                const QByteArray reason = "only security type None is offered";
                QByteArray failure = QByteArray::fromHex("00000001");
                failure += char(0);
                failure += char(0);
                failure += char(0);
                failure += char(reason.size());
                socket->write(failure + reason);
                socket->flush();
            }
            closeClient(QStringLiteral("the client chose security type %1").arg(chosen));
            return false;
        }
        if (c.minor >= 8)
            socket->write(QByteArray::fromHex("00000000")); // SecurityResult: ok
        c.state = Client::WaitInit;
        return true;
    }
    case Client::WaitInit: {
        if (rx.size() < 1)
            return false;
        take(1); // shared flag
        const QSize fb = config.framebufferSize;
        const QByteArray name = device.friendlyName.toUtf8();
        QByteArray init(4, '\0');
        qToBigEndian(quint16(fb.width()), reinterpret_cast<uchar *>(init.data()));
        qToBigEndian(quint16(fb.height()), reinterpret_cast<uchar *>(init.data()) + 2);
        init += c.format.serialize();
        QByteArray length(4, '\0');
        qToBigEndian(quint32(name.size()), reinterpret_cast<uchar *>(length.data()));
        socket->write(init + length + name);
        c.state = Client::Running;
        statsTimer.start();
        return true;
    }
    case Client::Closing:
        return false;
    case Client::Running:
        break;
    }

    if (rx.isEmpty())
        return false;
    switch (quint8(rx.at(0))) {
    case SetPixelFormat: {
        if (rx.size() < 20)
            return false;
        const QByteArray m = take(20);
        PixelFormat f;
        PixelFormat::parse(m.mid(4), &f);
        if (!f.supported()) {
            closeClient(QStringLiteral("the car asked for a pixel format this server cannot write: %1").arg(f.describe()));
            return false;
        }
        if (f != c.format)
            log(QStringLiteral("the car chose pixel format %1").arg(f.describe()));
        c.format = f;
        c.anySent = false; // everything again, in the new format
        return true;
    }
    case SetEncodings: {
        if (rx.size() < 4)
            return false;
        const int count = be16(rx, 2);
        if (rx.size() < 4 + 4 * count)
            return false;
        const QByteArray m = take(4 + 4 * count);
        QStringList names;
        // Later messages add to earlier ones; they never take an encoding back.
        for (int i = 0; i < count; ++i) {
            const qint32 e = qint32(be32(m, 4 + 4 * i));
            names << encodingName(e);
            if (!c.encodings.contains(e))
                c.encodings << e;
        }
        log(QStringLiteral("the car takes these encodings: %1").arg(names.join(QStringLiteral(", "))));
        if (c.encodings.contains(EncodingContextInformation))
            c.wantsContext = true;
        if (c.encodings.contains(EncodingMirrorLink) && !c.mirrorLink)
            startMirrorLink();
        return true;
    }
    case FramebufferUpdateRequest: {
        if (rx.size() < 10)
            return false;
        const QByteArray m = take(10);
        c.requested = true;
        c.incremental = m.at(1) != 0;
        c.requestRect = QRect(be16(m, 2), be16(m, 4), be16(m, 6), be16(m, 8));
        if (!screenStarted) {
            // By now the car has said what its display is and which pixels it wants.
            ScreenFormat format;
            format.size = config.framebufferSize;
            format.imageFormat = c.format.imageFormat();
            QString error;
            screenStarted = true;
            if (!screen->start(format, &error)) {
                screenStarted = false;
                log(QStringLiteral("the screen stream did not start: %1").arg(error));
                sendByeBye();
                return false;
            }
        }
        trySend();
        return true;
    }
    case KeyEvent: {
        if (rx.size() < 8)
            return false;
        const QByteArray m = take(8);
        keyEvent(m.at(1) != 0, be32(m, 4));
        return true;
    }
    case PointerEvent: {
        if (rx.size() < 6)
            return false;
        const QByteArray m = take(6);
        // "Touch and pointer events shall not be mixed."
        if (!c.touchEvents)
            pointerEvent(quint8(m.at(1)), QPoint(be16(m, 2), be16(m, 4)));
        return true;
    }
    case ClientCutText: {
        if (rx.size() < 8)
            return false;
        const quint32 length = be32(rx, 4);
        if (length > quint32(kMaxCutText)) {
            closeClient(QStringLiteral("the car sent %1 bytes of clipboard text").arg(length));
            return false;
        }
        if (rx.size() < 8 + int(length))
            return false;
        take(8 + int(length)); // the car's clipboard is not used
        return true;
    }
    case MirrorLinkMessage: {
        if (rx.size() < 4)
            return false;
        const int length = be16(rx, 2);
        if (rx.size() < 4 + length)
            return false;
        const QByteArray m = take(4 + length);
        handleExtension(quint8(m.at(1)), m.mid(4));
        return true;
    }
    default:
        // RFB messages carry no length: after an unknown one the stream cannot
        // be followed any further.
        closeClient(QStringLiteral("the car sent an unknown VNC message (type %1)").arg(quint8(rx.at(0))));
        return false;
    }
}

void MirrorLinkSession::Private::startMirrorLink()
{
    Client &c = *client;
    c.mirrorLink = true;
    const QStringList v = (profile.mirrorLinkVersion.isEmpty() ? QStringLiteral("1.0") : profile.mirrorLinkVersion)
                              .split(QLatin1Char('.'));
    // Both at once, in this order, before anything else.
    EventConfiguration events = serverEventConfiguration(config.touchPoints);
    events.keyboardLanguage = events.uiLanguage = config.language;
    events.keyboardCountry = events.uiCountry = config.country;
    c.socket->write(serverDisplayConfiguration(v.value(0).toInt(), v.value(1).toInt())
                    + extensionMessage(ServerEventConfiguration, events.serialize()));
}

void MirrorLinkSession::Private::handleExtension(quint8 type, const QByteArray &payload)
{
    Client &c = *client;
    switch (type) {
    case ByeBye:
        log(QStringLiteral("the car said goodbye to the screen (VNC ByeBye)"));
        sendByeBye(); // the answer; the car then disconnects
        return;
    case ClientDisplayConfiguration: {
        const ClientDisplay display = parseClientDisplayConfiguration(payload);
        log(QStringLiteral("the car's display: %1x%2 pixels, %3x%4 mm, MirrorLink %5.%6, pixel formats 0x%7")
                .arg(display.pixels.width()).arg(display.pixels.height())
                .arg(display.millimetres.width()).arg(display.millimetres.height())
                .arg(display.majorVersion).arg(display.minorVersion)
                .arg(display.pixelFormats, 8, 16, QLatin1Char('0')));
        const QSize fb = config.framebufferSize;
        if (!display.pixels.isEmpty() && (display.pixels.width() < fb.width() || display.pixels.height() < fb.height()))
            log(QStringLiteral("the car's display is smaller than the %1x%2 picture; it may refuse or crop it")
                    .arg(fb.width()).arg(fb.height()));
        return;
    }
    case ClientEventConfiguration: {
        const EventConfiguration events = EventConfiguration::parse(payload);
        log(QStringLiteral("the car's controls: %1").arg(events.describe()));
        c.touchEvents = events.touchEvents && config.touchPoints > 1;
        c.pressureMask = events.pressureMask ? events.pressureMask : quint8(0xff);
        return;
    }
    case EventMappingRequest: {
        if (payload.size() < 4)
            return;
        const quint32 key = be32(payload, 0);
        c.socket->write(eventMapping(key, keyAction(key).kind == KeyAction::None ? 0 : key));
        return;
    }
    case DeviceStatusRequest: {
        const DeviceStatusBits wish = DeviceStatusBits::fromWire(payload.size() >= 4 ? be32(payload, 0) : 0);
        // The driving mode is the car's to say; the phone follows.
        if ((wish.driverDistraction == FeatureEnabled || wish.driverDistraction == FeatureDisabled)
                && wish.driverDistraction != c.driverDistraction) {
            c.driverDistraction = wish.driverDistraction;
            const bool restricted = wish.driverDistraction == FeatureEnabled;
            log(restricted ? QStringLiteral("the car is in its restricted driving mode")
                           : QStringLiteral("the car is in its unrestricted (parked) mode"));
            emit q->drivingMode(restricted);
        }
        if ((wish.nightMode == FeatureEnabled || wish.nightMode == FeatureDisabled) && wish.nightMode != c.nightMode) {
            c.nightMode = wish.nightMode;
            emit q->nightMode(wish.nightMode == FeatureEnabled);
        }
        sendDeviceStatus();
        return;
    }
    case FramebufferBlockingNotification: {
        const FramebufferBlocking blocking = parseFramebufferBlocking(payload);
        c.blockedSinceUpdate = true;
        if (c.blocked && c.blockReasons == blocking.reasons)
            return; // the car repeats it for every update it hides
        c.blocked = true;
        c.blockReasons = blocking.reasons;
        const QString reason = blocking.reasonTexts().join(QStringLiteral("; "));
        log(QStringLiteral("the car hides the picture: %1 (reason bits 0x%2)")
                .arg(reason.isEmpty() ? QStringLiteral("no reason given") : reason)
                .arg(blocking.reasons, 4, 16, QLatin1Char('0')));
        emit q->blocked(true, reason);
        return;
    }
    case TouchEvent:
        if (c.touchEvents)
            touchEvent(parseTouchEvent(payload));
        return;
    default:
        // Unknown and unsupported extension messages are read and ignored.
        logStep(QStringLiteral("extension%1").arg(type),
                QStringLiteral("the car sent %1 (%2 bytes), which is not handled")
                    .arg(extensionName(type)).arg(payload.size()));
        return;
    }
}

void MirrorLinkSession::Private::sendDeviceStatus()
{
    Client &c = *client;
    DeviceStatusBits s;
    s.deviceLock = FeatureDisabled;
    s.nightMode = c.nightMode;
    s.driverDistraction = c.driverDistraction;
    QByteArray payload(4, '\0');
    qToBigEndian(s.toWire(), reinterpret_cast<uchar *>(payload.data()));
    c.socket->write(extensionMessage(DeviceStatus, payload));
}

void MirrorLinkSession::Private::pointerEvent(quint8 mask, const QPoint &pos)
{
    Client &c = *client;
    const bool down = (mask & 1) != 0;
    if (down && !c.pointerDown) {
        c.pointerDown = true;
        emit q->touch(TouchDown, pos);
    } else if (down && pos != c.pointerPos) {
        emit q->touch(TouchMove, pos);
    } else if (!down && c.pointerDown) {
        c.pointerDown = false;
        emit q->touch(TouchUp, pos);
    }
    c.pointerPos = pos;
    if (c.pointerDown)
        pressTimer.start();
    else if (c.touches.isEmpty())
        pressTimer.stop();
}

void MirrorLinkSession::Private::touchEvent(const QVector<TouchPoint> &points)
{
    Client &c = *client;
    for (const TouchPoint &t : points) {
        if (t.id >= config.touchPoints)
            continue;
        const bool wasDown = c.touches.contains(t.id);
        TouchAction action;
        if (t.pressure > 0) {
            if (wasDown && c.touches.value(t.id) == t.pos)
                continue;
            action = wasDown ? TouchMove : TouchDown;
            c.touches.insert(t.id, t.pos);
            if (c.primaryTouch < 0)
                c.primaryTouch = t.id;
        } else {
            if (!wasDown)
                continue; // a release without a press
            action = TouchUp;
            c.touches.remove(t.id);
        }
        // The car's pressure scale is its pressure mask; report 0..255.
        const int pressure = t.pressure > 0 ? qMax(1, qMin(int(t.pressure), int(c.pressureMask)) * 255 / c.pressureMask) : 0;
        emit q->touchPoint(t.id, action, t.pos, pressure);
        if (t.id == c.primaryTouch) {
            emit q->touch(action, t.pos);
            if (action == TouchUp)
                c.primaryTouch = -1;
        }
    }
    if (c.touches.isEmpty() && !c.pointerDown)
        pressTimer.stop();
    else
        pressTimer.start();
}

// Ends presses whose release never came (and those of a car that left).
void MirrorLinkSession::Private::releaseAll()
{
    if (!client)
        return;
    Client &c = *client;
    if (c.pointerDown) {
        c.pointerDown = false;
        emit q->touch(TouchUp, c.pointerPos);
    }
    const QHash<int, QPoint> touches = c.touches;
    c.touches.clear();
    for (auto it = touches.constBegin(); it != touches.constEnd(); ++it) {
        emit q->touchPoint(it.key(), TouchUp, it.value(), 0);
        if (it.key() == c.primaryTouch)
            emit q->touch(TouchUp, it.value());
    }
    c.primaryTouch = -1;
    for (quint32 keysym : c.keysDown)
        emit q->key(keysym, false);
    c.keysDown.clear();
    pressTimer.stop();
}

void MirrorLinkSession::Private::keyEvent(bool down, quint32 keysym)
{
    Client &c = *client;
    if (!down) {
        // "The server shall ignore a key-release without a key-press."
        if (c.keysDown.remove(keysym))
            emit q->key(keysym, false);
        return;
    }
    const bool repeat = c.keysDown.contains(keysym);
    c.keysDown.insert(keysym);
    emit q->key(keysym, true);
    const KeyAction a = keyAction(keysym);
    // A held key arrives as repeated presses. Only text and the rotary knob
    // (one press per click) repeat.
    if (repeat && a.kind != KeyAction::Text && !a.action.startsWith(QLatin1String("rotary")))
        return;
    switch (a.kind) {
    case KeyAction::None:
        logStep(QStringLiteral("key%1").arg(keysym),
                QStringLiteral("unmapped key 0x%1").arg(keysym, 8, 16, QLatin1Char('0')));
        break;
    case KeyAction::Navigation:
        logStep(QStringLiteral("nav") + a.action, QStringLiteral("nav key: %1").arg(a.action));
        emit q->navKey(a.action);
        break;
    case KeyAction::Media:
        logStep(QStringLiteral("media") + a.action, QStringLiteral("media key: %1").arg(a.action));
        emit q->mediaKey(a.action);
        break;
    case KeyAction::Phone:
        log(QStringLiteral("phone key: %1").arg(a.action));
        if (a.action == QLatin1String("answer"))
            emit q->phoneAnswer();
        else
            emit q->phoneReject();
        break;
    case KeyAction::Text:
        // What the user types is not logged.
        emit q->textInput(a.action);
        break;
    }
}

void MirrorLinkSession::Private::onFrame(const QImage &image, const QRect &changed)
{
    if (!screenStarted || image.isNull())
        return;
    if (image.size() != config.framebufferSize) {
        if (!wrongSizeLogged) {
            wrongSizeLogged = true;
            log(QStringLiteral("the screen stream delivers %1x%2 images, not %3x%4: ignored")
                    .arg(image.width()).arg(image.height())
                    .arg(config.framebufferSize.width()).arg(config.framebufferSize.height()));
        }
        return;
    }
    frame = image;
    if (client) {
        const QRect all(QPoint(0, 0), config.framebufferSize);
        client->dirty |= changed.isNull() ? all : (changed & all);
        ++client->frames;
    }
    trySend();
}

// Sends one FramebufferUpdate if the car asked for one and there is something
// to send. The server only ever answers requests, so the car sets the pace.
void MirrorLinkSession::Private::trySend()
{
    if (!client || client->state != Client::Running || !client->requested || !client->socket)
        return;
    Client &c = *client;
    if (c.socket->bytesToWrite() > 0 || frame.isNull())
        return; // the previous update is still on its way / no picture yet
    const QRect all(QPoint(0, 0), config.framebufferSize);

    // A request beyond the framebuffer comes from a car that assumes another
    // size: tell it the size once, with no pixels, and it asks again.
    if (!all.contains(c.requestRect) && !c.desktopSizeSent && c.encodings.contains(EncodingDesktopSize)) {
        c.desktopSizeSent = true;
        c.requested = false;
        c.socket->write(framebufferUpdateHeader(1) + rectangleHeader(all, EncodingDesktopSize));
        return;
    }

    const bool full = !c.incremental || !c.anySent;
    const QRect area = (full ? all : c.dirty) & c.requestRect;
    // Context information leads the first update, every non-incremental one
    // and the first one after it changed.
    const bool sendContext = c.wantsContext && (full || !c.contextValid || c.contextSent != context);
    if (area.isEmpty() && !sendContext && !full)
        return; // nothing changed: the request stays open

    QByteArray update = framebufferUpdateHeader((sendContext ? 1 : 0) + (area.isEmpty() ? 0 : 1));
    if (sendContext) {
        update += contextInformationRectangle(all, context);
        c.contextSent = context;
        c.contextValid = true;
    }
    if (!area.isEmpty()) {
        update += rectangleHeader(area, EncodingRaw);
        update += encodeRaw(frame, area, c.format);
    }
    c.socket->write(update);
    c.requested = false;
    c.anySent = true;
    if (c.requestRect.contains(c.dirty) || full)
        c.dirty = QRect();
    ++c.updates;
    c.bytes += update.size();
    // An update the car took without complaining, followed by a request for
    // the next one: it shows the picture again.
    if (c.blocked && !c.blockedSinceUpdate) {
        c.blocked = false;
        c.blockReasons = 0;
        log(QStringLiteral("the car shows the picture again"));
        emit q->blocked(false, QString());
    }
    c.blockedSinceUpdate = false;
    if (stage != Streaming) {
        log(QStringLiteral("first picture sent to the car (%1x%2, %3)")
                .arg(all.width()).arg(all.height()).arg(c.format.describe()));
        setStage(Streaming);
    }
}

void MirrorLinkSession::Private::sendByeBye()
{
    if (!client || client->state == Client::Closing || !client->socket)
        return;
    // After a ByeBye nothing more is sent; the car disconnects, or we do
    // after five seconds.
    client->socket->write(extensionMessage(ByeBye));
    client->socket->flush();
    client->state = Client::Closing;
    byeByeTimer.start();
}

void MirrorLinkSession::Private::closeClient(const QString &reason)
{
    if (!client)
        return;
    releaseAll();
    logStats();
    statsTimer.stop();
    byeByeTimer.stop();
    const bool wasBlocked = client->blocked;
    if (QTcpSocket *socket = client->socket) {
        // Close in the orderly way, so that what was just written (a goodbye,
        // the reason of a refusal) still arrives; give up after a while.
        socket->disconnect(q);
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        QTimer::singleShot(kByeByeTimeoutMs, socket, [socket] {
            socket->abort();
            socket->deleteLater();
        });
        socket->disconnectFromHost();
        if (socket->state() == QAbstractSocket::UnconnectedState)
            socket->deleteLater();
    }
    client.reset();
    if (screenStarted) {
        screenStarted = false;
        screen->stop();
    }
    frame = QImage();
    wrongSizeLogged = false;
    log(QStringLiteral("screen connection ended: %1").arg(reason));
    if (wasBlocked)
        emit q->blocked(false, QString());
    emit q->screenDisconnected(reason);
    if (running && stage >= Connected)
        setStage(Launched);
}

void MirrorLinkSession::Private::logStats()
{
    if (!client || (client->updates == 0 && client->frames == 0))
        return;
    Client &c = *client;
    log(QStringLiteral("stats: %1 updates sent (%2 kB), %3 frames from the application%4%5")
            .arg(c.updates).arg(c.bytes / 1024).arg(c.frames)
            .arg(c.requested ? QStringLiteral(", the car is waiting for a change") : QString())
            .arg(c.blocked ? QStringLiteral(", picture hidden by the car") : QString()));
    c.updates = 0;
    c.bytes = 0;
    c.frames = 0;
}

} // namespace carfish
