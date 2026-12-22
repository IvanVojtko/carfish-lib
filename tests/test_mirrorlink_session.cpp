// A MirrorLinkSession against a scripted car on the loopback interface: the
// whole sequence a head unit runs (SSDP search, description, client profile,
// application list, event subscription, launch, VNC with the MirrorLink
// extension messages, touch and keys, goodbye), in the order and with the
// request shapes a VW MIB2 uses.
#include <carfish/mirrorlinksession.h>

#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QtEndian>
#include <QtTest>

using namespace carfish;
using namespace carfish::mirrorlink;

static const char *kAppServer = "urn:schemas-upnp-org:service:TmApplicationServer:1";
static const char *kClientProfile = "urn:schemas-upnp-org:service:TmClientProfile:1";

// Paints the whole picture in one colour; repaint() changes a part of it.
class TestScreen : public ScreenStream
{
public:
    using ScreenStream::ScreenStream;
    bool start(const ScreenFormat &f, QString *error) override
    {
        if (refuse) {
            *error = QStringLiteral("no renderer");
            return false;
        }
        format = f;
        ++starts;
        image = QImage(f.size, f.imageFormat);
        image.fill(QColor(255, 0, 0));
        QTimer::singleShot(0, this, [this] { emit frame(image, QRect()); });
        return true;
    }
    void stop() override { ++stops; }
    void repaint(const QRect &rect, const QColor &colour)
    {
        for (int y = rect.top(); y <= rect.bottom(); ++y) {
            for (int x = rect.left(); x <= rect.right(); ++x)
                image.setPixelColor(x, y, colour);
        }
        emit frame(image, rect);
    }
    ScreenFormat format;
    QImage image;
    int starts = 0;
    int stops = 0;
    bool refuse = false;
};

struct HttpReply {
    int status = 0;
    QHash<QByteArray, QByteArray> headers;
    QByteArray body;
    QString argument(const char *name) const
    {
        return xmlElementText(QString::fromUtf8(body), QString::fromLatin1(name));
    }
};

// The car's side of HTTP: one request per connection, as MiniUPnPc does it.
static HttpReply http(quint16 port, const QByteArray &method, const QByteArray &path,
                      const QVector<QPair<QByteArray, QByteArray>> &headers = {}, const QByteArray &body = QByteArray())
{
    HttpReply reply;
    QTcpSocket socket;
    socket.connectToHost(QHostAddress(QHostAddress::LocalHost), port);
    QByteArray request = method + ' ' + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                         "User-Agent: QNX/6.5.0, UPnP/1.0, MiniUPnPc/1.5\r\n";
    for (const auto &h : headers)
        request += h.first + ": " + h.second + "\r\n";
    if (!body.isEmpty())
        request += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    socket.write(request + "\r\n" + body);
    QElapsedTimer timer;
    timer.start();
    QByteArray data;
    while (timer.elapsed() < 3000) {
        QTest::qWait(2);
        data += socket.readAll();
        if (socket.state() == QAbstractSocket::UnconnectedState)
            break;
    }
    data += socket.readAll();
    const int headEnd = data.indexOf("\r\n\r\n");
    if (headEnd < 0)
        return reply;
    const QList<QByteArray> lines = data.left(headEnd).split('\n');
    reply.status = lines.value(0).split(' ').value(1).toInt();
    for (int i = 1; i < lines.size(); ++i) {
        const int colon = lines.at(i).indexOf(':');
        if (colon > 0)
            reply.headers.insert(lines.at(i).left(colon).trimmed().toLower(), lines.at(i).mid(colon + 1).trimmed());
    }
    reply.body = data.mid(headEnd + 4);
    return reply;
}

static HttpReply soap(quint16 port, const char *service, const QByteArray &action, const QByteArray &arguments)
{
    const QByteArray type = service;
    const QByteArray body = "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + action
                            + " xmlns:u=\"" + type + "\">" + arguments + "</u:" + action + "></s:Body></s:Envelope>\r\n";
    // URLBase plus the control URL: two slashes, as the car builds it.
    const QByteArray path = type.contains("TmClientProfile") ? "//ctrl/TmClientProfile" : "//ctrl/TmApplicationServer";
    return http(port, "POST", path, { { "Content-Type", "text/xml" }, { "SOAPAction", '"' + type + '#' + action + '"' } }, body);
}

// Receives the phone's event notifications, as the car's callback server.
class EventSink : public QObject
{
public:
    EventSink()
    {
        server.listen(QHostAddress(QHostAddress::LocalHost), 0);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                // One buffer per connection, gone with it: a later socket may
                // get the same address.
                auto buffer = std::make_shared<QByteArray>();
                connect(s, &QTcpSocket::readyRead, this, [this, s, buffer] {
                    buffer->append(s->readAll());
                    HttpRequest request;
                    if (parseHttpRequest(*buffer, &request) > 0) {
                        buffer->clear();
                        notifications << request;
                        s->write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
                        s->disconnectFromHost();
                    }
                });
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });
    }
    QByteArray callback() const { return "<http://127.0.0.1:" + QByteArray::number(server.serverPort()) + "/>"; }
    QTcpServer server;
    QVector<HttpRequest> notifications;
};

// The car's side of VNC.
class VncCar
{
public:
    bool connectTo(quint16 port)
    {
        socket.connectToHost(QHostAddress(QHostAddress::LocalHost), port);
        return socket.waitForConnected(3000);
    }
    QByteArray read(int n)
    {
        QElapsedTimer timer;
        timer.start();
        while (socket.bytesAvailable() < n && timer.elapsed() < 3000)
            QTest::qWait(2);
        return socket.bytesAvailable() >= n ? socket.read(n) : QByteArray();
    }
    bool quiet(int ms = 150)
    {
        QTest::qWait(ms);
        return socket.bytesAvailable() == 0;
    }
    void send(const QByteArray &bytes)
    {
        socket.write(bytes);
        socket.flush();
    }
    static QByteArray u16(quint16 v)
    {
        QByteArray b(2, '\0');
        qToBigEndian(v, reinterpret_cast<uchar *>(b.data()));
        return b;
    }
    static QByteArray u32(quint32 v)
    {
        QByteArray b(4, '\0');
        qToBigEndian(v, reinterpret_cast<uchar *>(b.data()));
        return b;
    }
    // RFB 3.8 with security type None; returns the framebuffer size.
    QSize handshake(QByteArray *name = nullptr)
    {
        if (read(12) != "RFB 003.008\n")
            return QSize();
        send("RFB 003.008\n");
        if (read(2) != QByteArray::fromHex("0101"))
            return QSize();
        send(QByteArray(1, 1));
        if (read(4) != QByteArray(4, '\0'))
            return QSize();
        send(QByteArray(1, 1)); // shared
        const QByteArray init = read(24);
        if (init.size() != 24)
            return QSize();
        const QByteArray n = read(int(qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(init.constData()) + 20)));
        if (name)
            *name = n;
        serverFormat = init.mid(4, 16);
        return QSize(qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(init.constData())),
                     qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(init.constData()) + 2));
    }
    void setEncodings(const QVector<qint32> &encodings)
    {
        QByteArray m = QByteArray::fromHex("0200") + u16(quint16(encodings.size()));
        for (qint32 e : encodings)
            m += u32(quint32(e));
        send(m);
    }
    void setPixelFormat(const PixelFormat &format) { send(QByteArray::fromHex("00000000") + format.serialize()); }
    void requestUpdate(bool incremental, const QRect &r)
    {
        send(QByteArray(1, 3) + QByteArray(1, incremental ? 1 : 0) + u16(quint16(r.x())) + u16(quint16(r.y()))
             + u16(quint16(r.width())) + u16(quint16(r.height())));
    }
    void pointer(quint8 mask, const QPoint &p) { send(QByteArray(1, 5) + QByteArray(1, char(mask)) + u16(quint16(p.x())) + u16(quint16(p.y()))); }
    void key(bool down, quint32 keysym) { send(QByteArray(1, 4) + QByteArray(1, down ? 1 : 0) + QByteArray(2, '\0') + u32(keysym)); }
    void extension(quint8 type, const QByteArray &payload = QByteArray()) { send(extensionMessage(type, payload)); }
    // One extension message from the phone: its type and payload.
    bool readExtension(quint8 *type, QByteArray *payload)
    {
        const QByteArray head = read(4);
        if (head.size() != 4 || quint8(head.at(0)) != MirrorLinkMessage)
            return false;
        *type = quint8(head.at(1));
        *payload = read(int(qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(head.constData()) + 2)));
        return true;
    }
    struct Rect {
        QRect rect;
        qint32 encoding = 0;
        QByteArray data;
    };
    // One FramebufferUpdate; pixels are bytesPerPixel wide.
    QVector<Rect> readUpdate(int bytesPerPixel, bool *ok)
    {
        QVector<Rect> rects;
        *ok = false;
        const QByteArray head = read(4);
        if (head.size() != 4 || head.at(0) != 0)
            return rects;
        const int count = qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(head.constData()) + 2);
        for (int i = 0; i < count; ++i) {
            const QByteArray h = read(12);
            if (h.size() != 12)
                return rects;
            const uchar *p = reinterpret_cast<const uchar *>(h.constData());
            Rect r;
            r.rect = QRect(qFromBigEndian<quint16>(p), qFromBigEndian<quint16>(p + 2), qFromBigEndian<quint16>(p + 4),
                           qFromBigEndian<quint16>(p + 6));
            r.encoding = qint32(qFromBigEndian<quint32>(p + 8));
            if (r.encoding == EncodingContextInformation)
                r.data = read(20);
            else if (r.encoding == EncodingRaw)
                r.data = read(r.rect.width() * r.rect.height() * bytesPerPixel);
            rects << r;
        }
        *ok = true;
        return rects;
    }
    QTcpSocket socket;
    QByteArray serverFormat;
};

static quint16 freeUdpPort()
{
    QUdpSocket s;
    s.bind(QHostAddress(QHostAddress::LocalHost), 0);
    return s.localPort();
}

static MirrorLinkSession::Config loopbackConfig()
{
    MirrorLinkSession::Config c;
    c.address = QStringLiteral("127.0.0.1");
    c.interface = QStringLiteral("lo");
    c.httpPort = 0;
    c.vncPort = 0;
    c.attestationPort = 0;
    c.ssdpPort = freeUdpPort();
    c.friendlyName = QStringLiteral("Test phone");
    c.uuid = QStringLiteral("11111111-2222-3333-4444-555555555555");
    return c;
}

// What a MIB2 sends as its client profile, entity-escaped once.
static const QByteArray kCarProfile =
    "&lt;clientProfile&gt;&lt;clientID&gt;VWAG_VOLKSWAGEN&lt;/clientID&gt;&lt;manufacturer&gt;VWAG_VOLKSWAGEN"
    "&lt;/manufacturer&gt;&lt;modelName&gt;VW-Mibstd2&lt;/modelName&gt;&lt;modelNumber&gt;0&lt;/modelNumber&gt;"
    "&lt;rtpStreaming&gt;&lt;payloadType&gt;98,99&lt;/payloadType&gt;&lt;/rtpStreaming&gt;&lt;/clientProfile&gt;";

class TestMirrorLinkSession : public QObject
{
    Q_OBJECT
private slots:
    void rejectsUnusableConfig()
    {
        QString error;
        MirrorLinkSession::Config c = loopbackConfig();
        c.address = QStringLiteral("::1");
        MirrorLinkSession v6(c, new TestScreen);
        QVERIFY(!v6.start(&error));
        QVERIFY(error.contains(QStringLiteral("IPv4")));

        c = loopbackConfig();
        c.framebufferSize = QSize(0, 480);
        MirrorLinkSession empty(c, new TestScreen);
        QVERIFY(!empty.start(&error));

        c = loopbackConfig();
        App reserved;
        reserved.id = kAppVncServer; // the library's own
        reserved.name = QStringLiteral("Mine");
        c.apps << reserved;
        MirrorLinkSession badApp(c, new TestScreen);
        QVERIFY(!badApp.start(&error));
        QVERIFY(error.contains(QStringLiteral("0x1")));
        QCOMPARE(badApp.stage(), MirrorLinkSession::Idle);
    }

    // Searches are answered on the car's network only (the SSDP socket hears
    // every interface): here the "car's network" is one loopback cannot be on.
    void answersSearchesFromTheCarsNetworkOnly()
    {
        MirrorLinkSession::Config c = loopbackConfig();
        MirrorLinkSession session(c, new TestScreen);
        QVERIFY(session.start());
        QUdpSocket search;
        QVERIFY(search.bind(QHostAddress(QStringLiteral("127.0.1.5")), 0)); // 127.0.1.0/24, not 127.0.0.0/24
        const QByteArray msearch = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
                                   "ST: ssdp:all\r\n\r\n";
        search.writeDatagram(msearch, QHostAddress(QHostAddress::LocalHost), c.ssdpPort);
        QTest::qWait(150);
        QVERIFY(!search.hasPendingDatagrams());
        QCOMPARE(session.stage(), MirrorLinkSession::Announced);

        // From the car's network, "ssdp:all" gets one answer per target.
        QUdpSocket car;
        QVERIFY(car.bind(QHostAddress(QHostAddress::LocalHost), 0));
        car.writeDatagram(msearch, QHostAddress(QHostAddress::LocalHost), c.ssdpPort);
        int answers = 0;
        QElapsedTimer timer;
        timer.start();
        while (answers < 6 && timer.elapsed() < 2000) {
            QTest::qWait(5);
            while (car.hasPendingDatagrams()) {
                QByteArray d(int(car.pendingDatagramSize()), '\0');
                car.readDatagram(d.data(), d.size());
                QVERIFY(d.startsWith("HTTP/1.1 200 OK"));
                ++answers;
            }
        }
        QCOMPARE(answers, 6);
        QCOMPARE(session.stage(), MirrorLinkSession::Searched);
        // A search for something else is not answered at all.
        car.writeDatagram("M-SEARCH * HTTP/1.1\r\nST: urn:schemas-upnp-org:device:MediaServer:1\r\n\r\n",
                          QHostAddress(QHostAddress::LocalHost), c.ssdpPort);
        QTest::qWait(100);
        QVERIFY(!car.hasPendingDatagrams());
    }

    void takesAnotherPortWhenOneIsTaken()
    {
        QTcpServer occupied;
        QVERIFY(occupied.listen(QHostAddress(QHostAddress::LocalHost), 0));
        MirrorLinkSession::Config c = loopbackConfig();
        c.httpPort = occupied.serverPort();
        MirrorLinkSession session(c, new TestScreen);
        QString error;
        QVERIFY2(session.start(&error), qPrintable(error));
        QVERIFY(session.httpPort() != 0);
        QVERIFY(session.httpPort() != occupied.serverPort());
        QVERIFY(session.descriptionUrl().contains(QString::number(session.httpPort())));
    }

    // Config::claimCertified reports the applications as certified; without
    // it the phone says what it is: uncertified.
    void claimCertified()
    {
        MirrorLinkSession::Config c = loopbackConfig();
        c.claimCertified = true;
        MirrorLinkSession session(c, new TestScreen);
        QString error;
        QVERIFY2(session.start(&error), qPrintable(error));
        const quint16 port = session.httpPort();

        QCOMPARE(soap(port, kAppServer, "GetAppCertificationStatus", "<AppID>0x2</AppID>").argument("AppCertified"),
                 QStringLiteral("true"));
        QVERIFY(!soap(port, kAppServer, "GetCertifiedApplicationsList", "").argument("CertifiedAppList").isEmpty());
        const QString listing = soap(port, kAppServer, "GetApplicationList", "").argument("AppListing");
        QVERIFY2(listing.contains(QStringLiteral("<trustLevel>0x00a0</trustLevel>")), qPrintable(listing));
        // no certificate configured: none is sent
        QVERIFY(soap(port, kAppServer, "GetApplicationCertificateInfo", "<AppID>0x2</AppID>")
                    .argument("AppCertification").isEmpty());
        session.shutdown();

        // A certificate of the operator's own goes out as it is, escaped once.
        MirrorLinkSession::Config withCert = loopbackConfig();
        withCert.appCertificate = "-----BEGIN CERTIFICATE-----\nMIIB<&>\n-----END CERTIFICATE-----\n";
        MirrorLinkSession certSession(withCert, new TestScreen);
        QVERIFY2(certSession.start(&error), qPrintable(error));
        QCOMPARE(soap(certSession.httpPort(), kAppServer, "GetApplicationCertificateInfo", "<AppID>0x2</AppID>")
                     .argument("AppCertification"),
                 QStringLiteral("-----BEGIN CERTIFICATE-----\nMIIB<&>\n-----END CERTIFICATE-----"));
        certSession.shutdown();

        // The default: uncertified, and the list says so.
        MirrorLinkSession other(loopbackConfig(), new TestScreen);
        QVERIFY(other.start(&error));
        QCOMPARE(soap(other.httpPort(), kAppServer, "GetAppCertificationStatus", "<AppID>0x2</AppID>").argument("AppCertified"),
                 QStringLiteral("false"));
        QVERIFY(soap(other.httpPort(), kAppServer, "GetApplicationList", "").argument("AppListing")
                    .contains(QStringLiteral("<trustLevel>0x0080</trustLevel>")));
        other.shutdown();
    }

    // The whole sequence, as one car does it.
    void carSession()
    {
        const MirrorLinkSession::Config config = loopbackConfig();
        auto *screen = new TestScreen;
        QStringList log; // before the session: it logs while it is destroyed
        MirrorLinkSession session(config, screen);
        QSignalSpy identified(&session, &MirrorLinkSession::headUnitIdentified);
        QSignalSpy launched(&session, &MirrorLinkSession::launchRequested);
        QSignalSpy touches(&session, &MirrorLinkSession::touch);
        QSignalSpy keys(&session, &MirrorLinkSession::key);
        QSignalSpy navKeys(&session, &MirrorLinkSession::navKey);
        QSignalSpy mediaKeys(&session, &MirrorLinkSession::mediaKey);
        QSignalSpy text(&session, &MirrorLinkSession::textInput);
        QSignalSpy night(&session, &MirrorLinkSession::nightMode);
        QSignalSpy driving(&session, &MirrorLinkSession::drivingMode);
        QSignalSpy blocked(&session, &MirrorLinkSession::blocked);
        QSignalSpy disconnected(&session, &MirrorLinkSession::screenDisconnected);
        connect(&session, &MirrorLinkSession::logMessage, &session, [&log](const QString &line) { log << line; });

        QString error;
        QVERIFY2(session.start(&error), qPrintable(error));
        QCOMPARE(session.stage(), MirrorLinkSession::Announced);
        const quint16 port = session.httpPort();
        QVERIFY(port != 0);

        // --- discovery: a unicast M-SEARCH is answered with the description's URL
        QUdpSocket search;
        QVERIFY(search.bind(QHostAddress(QHostAddress::LocalHost), 0));
        search.writeDatagram("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
                             "ST: urn:schemas-upnp-org:device:TmServerDevice:1\r\n\r\n",
                             QHostAddress(QHostAddress::LocalHost), config.ssdpPort);
        QTRY_VERIFY(search.hasPendingDatagrams());
        QByteArray answer(int(search.pendingDatagramSize()), '\0');
        search.readDatagram(answer.data(), answer.size());
        QVERIFY(answer.startsWith("HTTP/1.1 200 OK"));
        QVERIFY(answer.contains("LOCATION: " + session.descriptionUrl().toLatin1()));
        QVERIFY(answer.contains("ST: urn:schemas-upnp-org:device:TmServerDevice:1"));
        QCOMPARE(session.stage(), MirrorLinkSession::Searched);

        // --- description, service description, icon
        HttpReply reply = http(port, "GET", "/description.xml");
        QCOMPARE(reply.status, 200);
        QVERIFY(reply.body.contains("urn:schemas-upnp-org:device:TmServerDevice:1"));
        QVERIFY(reply.body.contains("<friendlyName>Test phone</friendlyName>"));
        QCOMPARE(reply.headers.value("content-length").toInt(), reply.body.size());
        QCOMPARE(session.stage(), MirrorLinkSession::Described);
        reply = http(port, "GET", "//scpd/TmApplicationServer.xml");
        QCOMPARE(reply.status, 200);
        QVERIFY(reply.body.contains("<name>LaunchApplication</name>"));
        QCOMPARE(http(port, "GET", "/scpd/Nonsense.xml").status, 404);
        QCOMPARE(http(port, "HEAD", "/description.xml").body.size(), 0);
        reply = http(port, "GET", "/icon/app.png");
        QCOMPARE(reply.status, 200);
        QCOMPARE(QImage::fromData(reply.body, "PNG").size(), QSize(128, 128));

        // --- client profile: the default first, then the car's own, echoed unchanged
        reply = soap(port, kClientProfile, "GetClientProfile", "<ProfileID>0</ProfileID>");
        QCOMPARE(reply.status, 200);
        QVERIFY(reply.argument("ClientProfile").contains(QStringLiteral("<clientID>default</clientID>")));
        reply = soap(port, kClientProfile, "SetClientProfile",
                     "<ProfileID>0</ProfileID><ClientProfile>" + kCarProfile + "</ClientProfile>");
        QCOMPARE(reply.status, 200);
        QVERIFY(reply.body.contains("<ResultProfile>" + kCarProfile + "</ResultProfile>"));
        QCOMPARE(identified.count(), 1);
        QCOMPARE(identified.at(0).at(1).toString(), QStringLiteral("VW-Mibstd2"));
        QCOMPARE(session.stage(), MirrorLinkSession::ProfileSet);
        QCOMPARE(soap(port, kClientProfile, "GetMaxNumProfiles", "").argument("NumProfilesAllowed"), QStringLiteral("1"));
        QCOMPARE(soap(port, kClientProfile, "SetClientProfile", "<ProfileID>7</ProfileID><ClientProfile>x</ClientProfile>").status, 500);

        // --- application list
        reply = soap(port, kAppServer, "GetApplicationList", "<AppListingFilter>*</AppListingFilter><ProfileID>0</ProfileID>");
        QCOMPARE(reply.status, 200);
        const QString list = reply.argument("AppListing");
        QVERIFY(list.contains(QStringLiteral("<appID>0x00000001</appID><name>Test phone VNC Server</name>")));
        QVERIFY(list.contains(QStringLiteral("<appID>0x00000002</appID><name>Test phone</name>")));
        QVERIFY(list.contains(QStringLiteral("<resourceStatus>free</resourceStatus>")));
        QCOMPARE(session.stage(), MirrorLinkSession::Listed);

        // --- events: the first one lists every application
        EventSink sink;
        reply = http(port, "SUBSCRIBE", "//evt/TmApplicationServer",
                     { { "CALLBACK", sink.callback() }, { "NT", "upnp:event" }, { "TIMEOUT", "Second-1800" } });
        QCOMPARE(reply.status, 200);
        const QByteArray sid = reply.headers.value("sid");
        QVERIFY(sid.startsWith("uuid:"));
        QCOMPARE(reply.headers.value("timeout"), QByteArray("Second-1800"));
        QTRY_COMPARE(sink.notifications.size(), 1);
        QCOMPARE(sink.notifications.at(0).method, QByteArray("NOTIFY"));
        QCOMPARE(sink.notifications.at(0).header("sid"), sid);
        QCOMPARE(sink.notifications.at(0).header("seq"), QByteArray("0"));
        QCOMPARE(sink.notifications.at(0).header("nts"), QByteArray("upnp:propchange"));
        QVERIFY(sink.notifications.at(0).body.contains(
            "<AppStatusUpdate>0x00000001,0x00000002,0x00000005,0x00000006,0x00000007,0x00000008</AppStatusUpdate>"));
        QVERIFY(sink.notifications.at(0).body.contains("<AppListUpdate>0x00000001,"));
        // A renewal names the subscription; an unknown one is refused.
        QCOMPARE(http(port, "SUBSCRIBE", "/evt/TmApplicationServer", { { "SID", sid } }).status, 200);
        QCOMPARE(http(port, "SUBSCRIBE", "/evt/TmApplicationServer", { { "SID", "uuid:unknown" } }).status, 412);

        // --- launch the home screen: the VNC address, then the status event
        reply = soap(port, kAppServer, "LaunchApplication", "<AppID>0x00000002</AppID><ProfileID>0</ProfileID>");
        QCOMPARE(reply.status, 200);
        QCOMPARE(reply.argument("AppURI"), QStringLiteral("VNC://127.0.0.1:%1").arg(session.vncPort()));
        QCOMPARE(launched.count(), 1);
        QCOMPARE(launched.at(0).at(0).toUInt(), 2u);
        QCOMPARE(session.stage(), MirrorLinkSession::Launched);
        QTRY_COMPARE(sink.notifications.size(), 2);
        QCOMPARE(sink.notifications.at(1).header("seq"), QByteArray("1"));
        QVERIFY(sink.notifications.at(1).body.contains("<AppStatusUpdate>0x00000002,0x00000001</AppStatusUpdate>"));
        // The car asks about "0x1" after launching "0x00000001": the id comes back as asked.
        reply = soap(port, kAppServer, "GetApplicationStatus", "<AppID>0x1</AppID>");
        QVERIFY(reply.argument("AppStatus").contains(QStringLiteral("<appID>0x1</appID><status><profileID>0</profileID>"
                                                                    "<statusType>Foreground</statusType>")));
        reply = soap(port, kAppServer, "GetApplicationStatus", "<AppID>*</AppID>");
        QCOMPARE(reply.argument("AppStatus").count(QStringLiteral("<appStatus>")), 6);
        QVERIFY(reply.argument("AppStatus").contains(QStringLiteral("<appID>0x00000005</appID><status><profileID>0</profileID>"
                                                                    "<statusType>Notrunning</statusType>")));
        // The list now shows the VNC server in use.
        QVERIFY(soap(port, kAppServer, "GetApplicationList", "").argument("AppListing")
                    .contains(QStringLiteral("<resourceStatus>busy</resourceStatus>")));
        // Unknown and malformed ids, unknown actions.
        reply = soap(port, kAppServer, "LaunchApplication", "<AppID>0x00000099</AppID><ProfileID>0</ProfileID>");
        QCOMPARE(reply.status, 500);
        QVERIFY(reply.body.contains("<errorCode>810</errorCode>"));
        QVERIFY(soap(port, kAppServer, "LaunchApplication", "<AppID>two</AppID>").body.contains("<errorCode>810</errorCode>"));
        QVERIFY(soap(port, kAppServer, "Reboot", "").body.contains("<errorCode>401</errorCode>"));
        // No application of this phone is certified, and it says so.
        QCOMPARE(soap(port, kAppServer, "GetAppCertificationStatus", "<AppID>0x2</AppID>").argument("AppCertified"),
                 QStringLiteral("false"));
        QCOMPARE(soap(port, kAppServer, "GetApplicationCertificateInfo", "<AppID>0x2</AppID>").status, 200);

        // --- VNC
        VncCar car;
        QVERIFY(car.connectTo(session.vncPort()));
        QByteArray name;
        QCOMPARE(car.handshake(&name), QSize(800, 480));
        QCOMPARE(name, QByteArray("Test phone"));
        QCOMPARE(car.serverFormat, PixelFormat::argb888().serialize());
        QCOMPARE(session.stage(), MirrorLinkSession::Connected);
        QCOMPARE(screen->starts, 0); // not before the car asks for a picture

        // Announcing the MirrorLink encoding is answered at once with the
        // display and then the event configuration.
        car.setEncodings({ EncodingRaw, EncodingMirrorLink, EncodingContextInformation, EncodingDesktopSize });
        quint8 type = 0;
        QByteArray payload;
        QVERIFY(car.readExtension(&type, &payload));
        QCOMPARE(int(type), int(ServerDisplayConfiguration));
        QCOMPARE(payload.toHex(), QByteArray("0100" "0000" "0001" "0001" "00010001"));
        QVERIFY(car.readExtension(&type, &payload));
        QCOMPARE(int(type), int(ServerEventConfiguration));
        const EventConfiguration events = EventConfiguration::parse(payload);
        QVERIFY(events.pointerEvents);
        QVERIFY(!events.touchEvents);
        QCOMPARE(events.knobKeys, kKnob0Required);
        car.extension(ClientDisplayConfiguration,
                      QByteArray::fromHex("0101" "0000" "0320" "01e0" "009b" "005d" "0000" "00010000" "00000000"));
        car.extension(ClientEventConfiguration,
                      QByteArray::fromHex("6465" "4445" "6465" "4445" "0000008b" "00001000" "00000000" "00000000" "00000101"));

        // Device status: parked, night mode on. The phone follows and says so.
        car.extension(DeviceStatusRequest, VncCar::u32(0x000200c0));
        QVERIFY(car.readExtension(&type, &payload));
        QCOMPARE(int(type), int(DeviceStatus));
        const DeviceStatusBits status = DeviceStatusBits::fromWire(qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(payload.constData())));
        QCOMPARE(status.driverDistraction, int(FeatureDisabled));
        QCOMPARE(status.nightMode, int(FeatureEnabled));
        QCOMPARE(status.orientation, 2);
        QCOMPARE(driving.count(), 1);
        QCOMPARE(driving.at(0).at(0).toBool(), false);
        QCOMPARE(night.count(), 1);
        QCOMPARE(night.at(0).at(0).toBool(), true);
        // An old head unit asking how a key is mapped.
        car.extension(EventMappingRequest, VncCar::u32(0x3000020c) + VncCar::u32(0));
        QVERIFY(car.readExtension(&type, &payload));
        QCOMPARE(int(type), int(EventMapping));
        QCOMPARE(payload.toHex(), QByteArray("3000020c" "3000020c"));

        // The first picture: context information, then all the pixels.
        car.setPixelFormat(PixelFormat::rgb565());
        car.requestUpdate(false, QRect(0, 0, 800, 480));
        bool ok = false;
        QVector<VncCar::Rect> rects = car.readUpdate(2, &ok);
        QVERIFY(ok);
        QCOMPARE(screen->starts, 1);
        QCOMPARE(screen->format.size, QSize(800, 480));
        QCOMPARE(screen->format.imageFormat, QImage::Format_RGB16);
        QCOMPARE(rects.size(), 2);
        QCOMPARE(rects.at(0).encoding, qint32(EncodingContextInformation));
        QCOMPARE(rects.at(0).rect, QRect(0, 0, 800, 480));
        QCOMPARE(rects.at(0).data.toHex(), QByteArray("00000002" "0080" "0080" "00010001" "00000000" "00000000"));
        QCOMPARE(rects.at(1).encoding, qint32(EncodingRaw));
        QCOMPARE(rects.at(1).rect, QRect(0, 0, 800, 480));
        QCOMPARE(rects.at(1).data.size(), 800 * 480 * 2);
        QCOMPARE(rects.at(1).data.left(2).toHex(), QByteArray("00f8"));  // red, RGB 565 little endian
        QCOMPARE(rects.at(1).data.right(2).toHex(), QByteArray("00f8"));
        QCOMPARE(session.stage(), MirrorLinkSession::Streaming);
        QVERIFY(session.reachedCar());

        // An incremental request waits for a change, then carries only the change.
        car.requestUpdate(true, QRect(0, 0, 800, 480));
        QVERIFY(car.quiet());
        screen->repaint(QRect(10, 20, 30, 40), QColor(0, 0, 255));
        rects = car.readUpdate(2, &ok);
        QVERIFY(ok);
        QCOMPARE(rects.size(), 1);
        QCOMPARE(rects.at(0).rect, QRect(10, 20, 30, 40));
        QCOMPARE(rects.at(0).data.size(), 30 * 40 * 2);
        QCOMPARE(rects.at(0).data.left(2).toHex(), QByteArray("1f00"));  // blue
        // Changes while the car is not asking are merged and sent with its next request.
        screen->repaint(QRect(0, 0, 4, 4), QColor(0, 255, 0));
        screen->repaint(QRect(6, 6, 2, 2), QColor(0, 255, 0));
        QVERIFY(car.quiet(50));
        car.requestUpdate(true, QRect(0, 0, 800, 480));
        rects = car.readUpdate(2, &ok);
        QVERIFY(ok);
        QCOMPARE(rects.size(), 1);
        QCOMPARE(rects.at(0).rect, QRect(0, 0, 8, 8));

        // --- input
        car.pointer(1, QPoint(400, 240));
        car.pointer(1, QPoint(410, 250));
        car.pointer(1, QPoint(410, 250)); // no movement: nothing
        car.pointer(0, QPoint(410, 250));
        car.pointer(0, QPoint(100, 100)); // hovering: nothing
        QTRY_COMPARE(touches.count(), 3);
        QCOMPARE(touches.at(0).at(0).value<MirrorLinkSession::TouchAction>(), MirrorLinkSession::TouchDown);
        QCOMPARE(touches.at(0).at(1).toPointF(), QPointF(400, 240));
        QCOMPARE(touches.at(1).at(0).value<MirrorLinkSession::TouchAction>(), MirrorLinkSession::TouchMove);
        QCOMPARE(touches.at(2).at(0).value<MirrorLinkSession::TouchAction>(), MirrorLinkSession::TouchUp);
        QCOMPARE(touches.at(2).at(1).toPointF(), QPointF(410, 250));

        car.key(true, 0x3000020c);  // Device_Backward
        car.key(true, 0x3000020c);  // held: repeated presses are one "back"
        car.key(false, 0x3000020c);
        car.key(false, 0x3000020d); // a release without a press is ignored
        car.key(true, 0x3000000e);  // knob, one click clockwise
        car.key(false, 0x3000000e);
        car.key(true, 0x30000405);  // Multimedia_Next
        car.key(false, 0x30000405);
        car.key(true, 'h');
        car.key(false, 'h');
        QTRY_COMPARE(text.count(), 1);
        QCOMPARE(text.at(0).at(0).toString(), QStringLiteral("h"));
        QCOMPARE(navKeys.count(), 2);
        QCOMPARE(navKeys.at(0).at(0).toString(), QStringLiteral("back"));
        QCOMPARE(navKeys.at(1).at(0).toString(), QStringLiteral("rotary-cw"));
        QCOMPARE(mediaKeys.count(), 1);
        QCOMPARE(mediaKeys.at(0).at(0).toString(), QStringLiteral("next"));
        QCOMPARE(keys.count(), 9); // every press and every matched release

        // --- the car hides the picture, then shows it again
        car.extension(FramebufferBlockingNotification, QByteArray::fromHex("0000" "0000" "0320" "01e0" "00000002" "0008"));
        car.extension(FramebufferBlockingNotification, QByteArray::fromHex("0000" "0000" "0320" "01e0" "00000002" "0008"));
        QTRY_COMPARE(blocked.count(), 1);
        QCOMPARE(blocked.at(0).at(0).toBool(), true);
        QVERIFY(blocked.at(0).at(1).toString().contains(QStringLiteral("driving mode")));
        for (int i = 0; i < 2; ++i) {
            car.requestUpdate(true, QRect(0, 0, 800, 480));
            screen->repaint(QRect(0, 0, 2, 2), QColor(i * 255, 255, 255));
            car.readUpdate(2, &ok);
            QVERIFY(ok);
        }
        QCOMPARE(blocked.count(), 2);
        QCOMPARE(blocked.at(1).at(0).toBool(), false);

        // --- the application says what it shows now: sent without waiting for pixels
        car.requestUpdate(true, QRect(0, 0, 800, 480));
        QVERIFY(car.quiet(50));
        ContextInformation navigation;
        navigation.appId = 2;
        navigation.appCategory = kCategoryNavigation;
        session.setContext(navigation);
        rects = car.readUpdate(2, &ok);
        QVERIFY(ok);
        QCOMPARE(rects.size(), 1);
        QCOMPARE(rects.at(0).encoding, qint32(EncodingContextInformation));
        QCOMPARE(rects.at(0).data.mid(8, 4).toHex(), QByteArray("00050000"));

        // --- unknown extension messages are read and ignored; the stream stays in step
        car.extension(99, QByteArray(7, 'x'));
        car.extension(DeviceStatusRequest, VncCar::u32(0x00030000)); // now driving
        QVERIFY(car.readExtension(&type, &payload));
        QCOMPARE(int(type), int(DeviceStatus));
        QCOMPARE(driving.count(), 2);
        QCOMPARE(driving.at(1).at(0).toBool(), true);

        // --- goodbye: answered with a goodbye, and the screen stream stops
        car.extension(ByeBye);
        QVERIFY(car.readExtension(&type, &payload));
        QCOMPARE(int(type), int(ByeBye));
        car.socket.disconnectFromHost();
        QTRY_COMPARE(disconnected.count(), 1);
        QCOMPARE(screen->stops, 1);
        QCOMPARE(session.stage(), MirrorLinkSession::Launched);
        QCOMPARE(session.furthestStage(), MirrorLinkSession::Streaming);

        // --- the car terminates the application
        reply = soap(port, kAppServer, "TerminateApplication", "<AppID>0x00000002</AppID><ProfileID>0</ProfileID>");
        QCOMPARE(reply.argument("TerminationResult"), QStringLiteral("true"));
        QVERIFY(soap(port, kAppServer, "GetApplicationStatus", "<AppID>0x2</AppID>").argument("AppStatus")
                    .contains(QStringLiteral("Notrunning")));
        QCOMPARE(http(port, "UNSUBSCRIBE", "/evt/TmApplicationServer", { { "SID", sid } }).status, 200);

        session.shutdown();
        QCOMPARE(session.stage(), MirrorLinkSession::Idle);
        QVERIFY(log.join(QLatin1Char('\n')).contains(QStringLiteral("the car is: VWAG_VOLKSWAGEN VW-Mibstd2")));
        QVERIFY(!log.join(QLatin1Char('\n')).contains(QStringLiteral("\"h\""))); // typed text is not logged
    }

    // A car that reconnects (same picture, new connection) gets a new stream
    // start; the old connection is dropped.
    void reconnectAndFullFormats()
    {
        auto *screen = new TestScreen;
        MirrorLinkSession session(loopbackConfig(), screen);
        QVERIFY(session.start());
        VncCar first;
        QVERIFY(first.connectTo(session.vncPort()));
        QCOMPARE(first.handshake(), QSize(800, 480));
        // A plain VNC viewer: no MirrorLink encodings, the server's own format.
        first.setEncodings({ EncodingRaw });
        first.requestUpdate(false, QRect(0, 0, 800, 480));
        bool ok = false;
        QVector<VncCar::Rect> rects = first.readUpdate(4, &ok);
        QVERIFY(ok);
        QCOMPARE(rects.size(), 1); // no context information unless asked for
        QCOMPARE(rects.at(0).data.left(4).toHex(), QByteArray("0000ff00")); // red, ARGB 888 little endian
        QCOMPARE(screen->format.imageFormat, QImage::Format_RGB32);

        VncCar second;
        QVERIFY(second.connectTo(session.vncPort()));
        QCOMPARE(second.handshake(), QSize(800, 480));
        QTRY_COMPARE(first.socket.state(), QAbstractSocket::UnconnectedState);
        QCOMPARE(screen->stops, 1);
        // A part of the picture only, big endian.
        PixelFormat big = PixelFormat::rgb565();
        big.bigEndian = true;
        second.setPixelFormat(big);
        second.requestUpdate(false, QRect(100, 100, 10, 10));
        rects = second.readUpdate(2, &ok);
        QVERIFY(ok);
        QCOMPARE(screen->starts, 2);
        QCOMPARE(rects.size(), 1);
        QCOMPARE(rects.at(0).rect, QRect(100, 100, 10, 10));
        QCOMPARE(rects.at(0).data.left(2).toHex(), QByteArray("f800"));

        // A request beyond the picture: told the size once, with no pixels.
        second.setEncodings({ EncodingRaw, EncodingDesktopSize });
        second.requestUpdate(false, QRect(0, 0, 1024, 600));
        rects = second.readUpdate(2, &ok);
        QVERIFY(ok);
        QCOMPARE(rects.size(), 1);
        QCOMPARE(rects.at(0).encoding, qint32(EncodingDesktopSize));
        QCOMPARE(rects.at(0).rect, QRect(0, 0, 800, 480));
        second.requestUpdate(false, QRect(0, 0, 1024, 600));
        rects = second.readUpdate(2, &ok);
        QVERIFY(ok);
        QCOMPARE(rects.at(0).rect, QRect(0, 0, 800, 480)); // clipped to what there is

        // Something that is not VNC ends the connection instead of confusing it.
        second.send(QByteArray(1, char(77)));
        QTRY_COMPARE(second.socket.state(), QAbstractSocket::UnconnectedState);
        QCOMPARE(screen->stops, 2);
    }

    void refusesOtherSecurityAndBadPixels()
    {
        MirrorLinkSession session(loopbackConfig(), new TestScreen);
        QVERIFY(session.start());
        VncCar car;
        QVERIFY(car.connectTo(session.vncPort()));
        QCOMPARE(car.read(12), QByteArray("RFB 003.008\n"));
        car.send("RFB 003.008\n");
        QCOMPARE(car.read(2), QByteArray::fromHex("0101"));
        car.send(QByteArray(1, 2)); // VNC authentication: not offered
        QCOMPARE(car.read(4), QByteArray::fromHex("00000001"));
        QTRY_COMPARE(car.socket.state(), QAbstractSocket::UnconnectedState);

        VncCar mapped;
        QVERIFY(mapped.connectTo(session.vncPort()));
        QCOMPARE(mapped.handshake(), QSize(800, 480));
        PixelFormat colourMap = PixelFormat::argb888();
        colourMap.bitsPerPixel = 8;
        colourMap.trueColour = false;
        mapped.setPixelFormat(colourMap);
        QTRY_COMPARE(mapped.socket.state(), QAbstractSocket::UnconnectedState);

        // RFB 3.3: the server names the security type, no result follows.
        VncCar old;
        QVERIFY(old.connectTo(session.vncPort()));
        QCOMPARE(old.read(12), QByteArray("RFB 003.008\n"));
        old.send("RFB 003.003\n");
        QCOMPARE(old.read(4), QByteArray::fromHex("00000001"));
        old.send(QByteArray(1, 1));
        QCOMPARE(old.read(24).left(4).toHex(), QByteArray("032001e0"));
    }

    void multiTouch()
    {
        MirrorLinkSession::Config config = loopbackConfig();
        config.touchPoints = 2;
        MirrorLinkSession session(config, new TestScreen);
        QSignalSpy touches(&session, &MirrorLinkSession::touch);
        QSignalSpy points(&session, &MirrorLinkSession::touchPoint);
        QVERIFY(session.start());
        VncCar car;
        QVERIFY(car.connectTo(session.vncPort()));
        QCOMPARE(car.handshake(), QSize(800, 480));
        car.setEncodings({ EncodingRaw, EncodingMirrorLink });
        quint8 type = 0;
        QByteArray payload;
        QVERIFY(car.readExtension(&type, &payload));
        QVERIFY(car.readExtension(&type, &payload));
        const EventConfiguration offered = EventConfiguration::parse(payload);
        QVERIFY(offered.touchEvents);
        QCOMPARE(offered.touchPoints, 2);
        // The car takes touch events too, with two pressure levels.
        car.extension(ClientEventConfiguration,
                      QByteArray::fromHex("656e" "5553" "656e" "5553" "00000000" "00000000" "00000000" "00000000" "01010103"));
        // Two fingers down, one moves, both up; a third finger is beyond what was agreed.
        car.extension(TouchEvent, QByteArray::fromHex("02" "0064" "0064" "00" "01" "00c8" "00c8" "01" "01"));
        car.extension(TouchEvent, QByteArray::fromHex("02" "0064" "0064" "00" "01" "00d2" "00c8" "01" "01"));
        car.extension(TouchEvent, QByteArray::fromHex("01" "0001" "0001" "02" "01"));
        car.pointer(1, QPoint(5, 5)); // pointer events are not mixed with touch events
        car.extension(TouchEvent, QByteArray::fromHex("02" "0064" "0064" "00" "00" "00d2" "00c8" "01" "00"));
        QTRY_COMPARE(points.count(), 5);
        QCOMPARE(points.at(0).at(0).toInt(), 0);
        QCOMPARE(points.at(0).at(1).value<MirrorLinkSession::TouchAction>(), MirrorLinkSession::TouchDown);
        QCOMPARE(points.at(0).at(3).toInt(), 255); // the car's full pressure
        QCOMPARE(points.at(1).at(0).toInt(), 1);
        QCOMPARE(points.at(2).at(0).toInt(), 1);
        QCOMPARE(points.at(2).at(1).value<MirrorLinkSession::TouchAction>(), MirrorLinkSession::TouchMove);
        QCOMPARE(points.at(2).at(2).toPointF(), QPointF(210, 200));
        QCOMPARE(points.at(4).at(1).value<MirrorLinkSession::TouchAction>(), MirrorLinkSession::TouchUp);
        // touch() follows the first finger only.
        QCOMPARE(touches.count(), 2);
        QCOMPARE(touches.at(0).at(1).toPointF(), QPointF(100, 100));
        QCOMPARE(touches.at(1).at(0).value<MirrorLinkSession::TouchAction>(), MirrorLinkSession::TouchUp);
    }

    // A finger still down when the car goes away is lifted.
    void liftsTouchWhenTheCarLeaves()
    {
        MirrorLinkSession session(loopbackConfig(), new TestScreen);
        QSignalSpy touches(&session, &MirrorLinkSession::touch);
        QVERIFY(session.start());
        VncCar car;
        QVERIFY(car.connectTo(session.vncPort()));
        QCOMPARE(car.handshake(), QSize(800, 480));
        car.pointer(1, QPoint(50, 60));
        QTRY_COMPARE(touches.count(), 1);
        car.socket.abort();
        QTRY_COMPARE(touches.count(), 2);
        QCOMPARE(touches.at(1).at(0).value<MirrorLinkSession::TouchAction>(), MirrorLinkSession::TouchUp);
        QCOMPARE(touches.at(1).at(1).toPointF(), QPointF(50, 60));
    }

    void attestationAndProfiles()
    {
        MirrorLinkSession::Config config = loopbackConfig();
        config.profile = Profile::specification11();
        MirrorLinkSession session(config, new TestScreen);
        QVERIFY(session.start());
        const quint16 port = session.httpPort();
        HttpReply reply = http(port, "GET", "/");
        QVERIFY(reply.body.contains("X_mirrorLinkVersion"));
        QVERIFY(!reply.body.contains("TmNotificationServer"));
        // What a MirrorLink 1.1 head unit does first: launch the attestation
        // server and ask. The answer is honest: not available.
        reply = soap(port, kAppServer, "LaunchApplication", "<AppID>0x00000003</AppID><ProfileID>0</ProfileID>");
        const QString uri = reply.argument("AppURI");
        QVERIFY2(uri.startsWith(QStringLiteral("DAP://127.0.0.1:")), qPrintable(uri));
        QTcpSocket dap;
        dap.connectToHost(QHostAddress(QHostAddress::LocalHost), quint16(uri.section(QLatin1Char(':'), -1).toUInt()));
        QVERIFY(dap.waitForConnected(3000));
        dap.write("<attestationRequest><version><majorVersion>1</majorVersion><minorVersion>1</minorVersion></version>"
                  "<trustRoot>c2ltdWxhdG9y</trustRoot><nonce>bm9uY2U=</nonce><componentID>*</componentID></attestationRequest>");
        QByteArray answer;
        QTRY_VERIFY((answer += dap.readAll()).contains("</attestationResponse>"));
        QVERIFY(answer.contains("<result>1</result>"));
        QVERIFY(answer.contains("<minorVersion>1</minorVersion>"));

        // Another profile takes effect when the car starts its next round.
        session.setProfile(Profile::phoneLike());
        QVERIFY(soap(port, kAppServer, "GetApplicationList", "").argument("AppListing").contains(QStringLiteral("DAP")));
        reply = http(port, "GET", "/description.xml");
        QVERIFY(!reply.body.contains("X_mirrorLinkVersion"));
        QVERIFY(reply.body.contains("TmNotificationServer"));
        const QString list = soap(port, kAppServer, "GetApplicationList", "").argument("AppListing");
        QVERIFY(!list.contains(QStringLiteral("DAP")));
        QVERIFY(list.contains(QStringLiteral("RTP Server 99")));
        // RTP entries can be launched (a head unit may insist); nothing streams.
        QVERIFY(soap(port, kAppServer, "LaunchApplication", "<AppID>0x5</AppID>").argument("AppURI")
                    .startsWith(QStringLiteral("RTP://127.0.0.1:")));
    }

    void ownApplications()
    {
        MirrorLinkSession::Config config = loopbackConfig();
        App maps;
        maps.id = kAppFirstCustom;
        maps.name = QStringLiteral("Maps");
        maps.category = kCategoryNavigation;
        App music;
        music.id = kAppFirstCustom + 1;
        music.name = QStringLiteral("Music");
        music.category = kCategoryMedia;
        config.apps = { maps, music };
        config.bluetoothAddress = QStringLiteral("AA:BB:CC:00:11:22");
        MirrorLinkSession session(config, new TestScreen);
        QSignalSpy launched(&session, &MirrorLinkSession::launchRequested);
        QSignalSpy terminated(&session, &MirrorLinkSession::terminateRequested);
        QVERIFY(session.start());
        const quint16 port = session.httpPort();
        const QString list = soap(port, kAppServer, "GetApplicationList", "").argument("AppListing");
        QVERIFY(list.contains(QStringLiteral("<appID>0x00000010</appID><name>Maps</name>")));
        QVERIFY(list.contains(QStringLiteral("<appCategory>0x00050000</appCategory>")));
        QVERIFY(!list.contains(QStringLiteral("<appID>0x00000002</appID>")));
        QVERIFY(list.contains(QStringLiteral("BTA2DP")));
        // The Bluetooth entries lead to the phone's Bluetooth address.
        QCOMPARE(soap(port, kAppServer, "LaunchApplication", "<AppID>0x9</AppID>").argument("AppURI"),
                 QStringLiteral("BTA2DP://AABBCC001122"));

        // Launching one application sends the other to the background.
        soap(port, kAppServer, "LaunchApplication", "<AppID>0x10</AppID>");
        soap(port, kAppServer, "LaunchApplication", "<AppID>0x11</AppID>");
        QCOMPARE(launched.count(), 2);
        QString status = soap(port, kAppServer, "GetApplicationStatus", "<AppID>*</AppID>").argument("AppStatus");
        QVERIFY(status.contains(QStringLiteral("<appID>0x00000010</appID><status><profileID>0</profileID><statusType>Background</statusType>")));
        QVERIFY(status.contains(QStringLiteral("<appID>0x00000011</appID><status><profileID>0</profileID><statusType>Foreground</statusType>")));
        // The phone itself switching back is reported the same way.
        session.setForegroundApp(kAppFirstCustom);
        status = soap(port, kAppServer, "GetApplicationStatus", "<AppID>*</AppID>").argument("AppStatus");
        QVERIFY(status.contains(QStringLiteral("<appID>0x00000010</appID><status><profileID>0</profileID><statusType>Foreground</statusType>")));
        QVERIFY(status.contains(QStringLiteral("<appID>0x00000011</appID><status><profileID>0</profileID><statusType>Background</statusType>")));
        soap(port, kAppServer, "TerminateApplication", "<AppID>0x10</AppID>");
        QCOMPARE(terminated.count(), 1);

        // The picture's context is the application in front.
        soap(port, kAppServer, "LaunchApplication", "<AppID>0x11</AppID>");
        VncCar car;
        QVERIFY(car.connectTo(session.vncPort()));
        QCOMPARE(car.handshake(), QSize(800, 480));
        car.setEncodings({ EncodingRaw, EncodingContextInformation });
        car.requestUpdate(false, QRect(0, 0, 800, 480));
        bool ok = false;
        const QVector<VncCar::Rect> rects = car.readUpdate(4, &ok);
        QVERIFY(ok);
        QCOMPARE(rects.size(), 2);
        QCOMPARE(rects.at(0).data.left(4).toHex(), QByteArray("00000011"));
        QCOMPARE(rects.at(0).data.mid(8, 4).toHex(), QByteArray("00030000"));
    }

    // A car that launches right after subscribing (a MIB2 takes a few
    // milliseconds) still gets the initial event before the launch's.
    void eventsStayInOrder()
    {
        MirrorLinkSession session(loopbackConfig(), new TestScreen);
        QVERIFY(session.start());
        const quint16 port = session.httpPort();
        EventSink sink;
        QCOMPARE(http(port, "SUBSCRIBE", "/evt/TmApplicationServer", { { "CALLBACK", sink.callback() }, { "NT", "upnp:event" } }).status, 200);
        soap(port, kAppServer, "LaunchApplication", "<AppID>0x2</AppID>");
        soap(port, kAppServer, "TerminateApplication", "<AppID>0x2</AppID>");
        soap(port, kAppServer, "LaunchApplication", "<AppID>0x1</AppID>");
        QTRY_COMPARE(sink.notifications.size(), 4);
        for (int i = 0; i < 4; ++i)
            QCOMPARE(sink.notifications.at(i).header("seq"), QByteArray::number(i));
        QVERIFY(sink.notifications.at(0).body.contains("AppListUpdate"));
        QVERIFY(sink.notifications.at(2).body.contains("<AppStatusUpdate>0x00000002</AppStatusUpdate>"));

        // A car that is gone does not hold up anything: events to it fail, the
        // session goes on answering.
        sink.server.close();
        soap(port, kAppServer, "LaunchApplication", "<AppID>0x2</AppID>");
        QCOMPARE(soap(port, kAppServer, "GetApplicationStatus", "<AppID>0x2</AppID>").status, 200);
    }

    void serverSaysGoodbye()
    {
        auto *screen = new TestScreen;
        screen->refuse = true;
        MirrorLinkSession session(loopbackConfig(), screen);
        QSignalSpy disconnected(&session, &MirrorLinkSession::screenDisconnected);
        QVERIFY(session.start());
        VncCar car;
        QVERIFY(car.connectTo(session.vncPort()));
        QCOMPARE(car.handshake(), QSize(800, 480));
        car.setEncodings({ EncodingRaw, EncodingMirrorLink });
        car.read(16 + 32);
        // No picture to give: the phone ends the connection the polite way.
        car.requestUpdate(false, QRect(0, 0, 800, 480));
        quint8 type = 0xff;
        QByteArray payload;
        QVERIFY(car.readExtension(&type, &payload));
        QCOMPARE(int(type), int(ByeBye));
        car.socket.disconnectFromHost();
        QTRY_COMPARE(disconnected.count(), 1);

        // shutdown() says goodbye too.
        screen->refuse = false;
        VncCar again;
        QVERIFY(again.connectTo(session.vncPort()));
        QCOMPARE(again.handshake(), QSize(800, 480));
        again.setEncodings({ EncodingRaw, EncodingMirrorLink });
        again.read(16 + 32);
        session.shutdown();
        QVERIFY(again.readExtension(&type, &payload));
        QCOMPARE(int(type), int(ByeBye));
        QTRY_COMPARE(again.socket.state(), QAbstractSocket::UnconnectedState);
    }
};

QTEST_GUILESS_MAIN(TestMirrorLinkSession)
#include "test_mirrorlink_session.moc"
