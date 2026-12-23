// The car's Bluetooth channel in a Session, against a scripted head unit:
// the pairing request, the car's answers, and the authentication result rules.
#include "scriptedheadunit.h"

#include <carfish/session.h>

#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace carfish;
using namespace carfish::test;

namespace {
constexpr quint8 kBtChannel = 5;
const char *const kCar = "00:11:22:AA:BB:CC";
}

class TestSessionBluetooth : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase()
    {
        // A throwaway identity for both ends of the TLS handshake.
        QVERIFY(m_dir.isValid());
        m_cert = m_dir.path() + QStringLiteral("/cert.pem"); // filePath() is Qt 5.9: Sailfish has 5.6
        m_key = m_dir.path() + QStringLiteral("/key.pem");
        QProcess openssl;
        openssl.start(QStringLiteral("openssl"),
                      QStringList{QStringLiteral("req"), QStringLiteral("-x509"), QStringLiteral("-newkey"),
                                  QStringLiteral("rsa:2048"), QStringLiteral("-nodes"), QStringLiteral("-days"),
                                  QStringLiteral("1"), QStringLiteral("-subj"), QStringLiteral("/CN=carfish-test"),
                                  QStringLiteral("-keyout"), m_key, QStringLiteral("-out"), m_cert});
        if (!openssl.waitForFinished(30000) || openssl.exitCode() != 0)
            QSKIP("openssl can't make a test certificate");
    }

    void noBluetoothServiceOpensNothing()
    {
        Fixture f(this, QString());
        QVERIFY(f.hu.runUntil([&] { return f.hu.channelOpened(1); }));
        f.hu.runUntil([] { return false; }); // drain
        QVERIFY(!f.hu.channelOpened(kBtChannel));
    }

    void pairingRequestCarriesAddressAndMethod()
    {
        Fixture f(this, QStringLiteral("de:ad:be:ef:00:01"));
        f.hu.services = [](::aap::ServiceDiscoveryResponse &r) { addBluetooth(r, {4, 3}); };
        f.start(1, 6);
        QVERIFY(f.hu.runUntil([&] { return !f.hu.received(kBtChannel, ::aap::BLUETOOTH_PAIRING_REQUEST).isEmpty(); }));
        ::aap::BluetoothPairingRequest req;
        const QByteArray body = f.hu.received(kBtChannel, ::aap::BLUETOOTH_PAIRING_REQUEST).first().body;
        QVERIFY(req.ParseFromArray(body.constData(), body.size()));
        QCOMPARE(QString::fromStdString(req.phone_address()), QStringLiteral("DE:AD:BE:EF:00:01"));
        QCOMPARE(req.pairing_method(), int(::aap::BLUETOOTH_PAIRING_PIN));
    }

    void bluetoothCanBeTurnedOff()
    {
        Fixture f(this, QStringLiteral("DE:AD:BE:EF:00:01"), false);
        f.hu.services = [](::aap::ServiceDiscoveryResponse &r) { addBluetooth(r, {2}); };
        f.start(1, 6);
        QVERIFY(f.hu.runUntil([&] { return f.hu.channelOpened(1); }));
        f.hu.runUntil([] { return false; });
        QVERIFY(!f.hu.channelOpened(kBtChannel));
    }

    void responseAndAuthenticationData()
    {
        Fixture f(this, QStringLiteral("DE:AD:BE:EF:00:01"));
        f.hu.services = [](::aap::ServiceDiscoveryResponse &r) { addBluetooth(r, {2}); };
        f.start(1, 6);
        QVERIFY(f.hu.runUntil([&] { return !f.hu.received(kBtChannel, ::aap::BLUETOOTH_PAIRING_REQUEST).isEmpty(); }));
        QSignalSpy response(&f.session, &Session::bluetoothPairingResponse);
        QSignalSpy auth(&f.session, &Session::bluetoothAuthenticationData);

        // Unasked: nothing goes to the car.
        QVERIFY(!f.session.sendBluetoothAuthenticationResult(true));

        ::aap::BluetoothPairingResponse r;
        r.set_status(0);
        r.set_already_paired(true);
        f.hu.send(kBtChannel, ::aap::BLUETOOTH_PAIRING_RESPONSE, r.SerializeAsString());
        QCOMPARE(response.count(), 1);
        QCOMPARE(response.first().at(0).toBool(), true);
        QCOMPARE(response.first().at(1).toBool(), true);
        QCOMPARE(response.first().at(2).toString(), QString::fromLatin1(kCar));

        ::aap::BluetoothAuthenticationData d;
        d.set_auth_data("012345");
        f.hu.send(kBtChannel, ::aap::BLUETOOTH_AUTHENTICATION_DATA, d.SerializeAsString());
        QCOMPARE(auth.count(), 1);
        QCOMPARE(auth.first().at(0).toString(), QStringLiteral("012345"));

        QVERIFY(f.session.sendBluetoothAuthenticationResult(false));
        QVERIFY(!f.session.sendBluetoothAuthenticationResult(true)); // once per authentication data
        f.hu.step();
        const auto results = f.hu.received(kBtChannel, ::aap::BLUETOOTH_AUTHENTICATION_RESULT);
        QCOMPARE(results.size(), 1);
        ::aap::BluetoothAuthenticationResult res;
        QVERIFY(res.ParseFromArray(results.first().body.constData(), results.first().body.size()));
        QCOMPARE(res.status(), int(::aap::STATUS_BLUETOOTH_AUTH_DATA_MISMATCH));
    }

    void noAuthenticationResultBefore15()
    {
        Fixture f(this, QStringLiteral("DE:AD:BE:EF:00:01"));
        f.hu.services = [](::aap::ServiceDiscoveryResponse &r) { addBluetooth(r, {2}); };
        f.start(1, 4);
        QVERIFY(f.hu.runUntil([&] { return !f.hu.received(kBtChannel, ::aap::BLUETOOTH_PAIRING_REQUEST).isEmpty(); }));
        ::aap::BluetoothAuthenticationData d;
        d.set_auth_data("012345");
        f.hu.send(kBtChannel, ::aap::BLUETOOTH_AUTHENTICATION_DATA, d.SerializeAsString());
        QVERIFY(!f.session.sendBluetoothAuthenticationResult(true));
    }

    // A head unit that keeps its own screen until it knows the phone (a Honda at
    // protocol 1.0 answered NATIVE to the first request and never showed us):
    // the phone asks for video focus again once the car answers the pairing.
    void focusAskedAgainAfterPairingResponse()
    {
        Fixture f(this, QStringLiteral("DE:AD:BE:EF:00:01"));
        f.hu.services = [](::aap::ServiceDiscoveryResponse &r) { addBluetooth(r, {2}); };
        f.start(1, 0);
        QVERIFY(f.hu.runUntil([&] { return !f.hu.received(1, ::aap::MEDIA_SETUP).isEmpty()
                                        && !f.hu.received(kBtChannel, ::aap::BLUETOOTH_PAIRING_REQUEST).isEmpty(); }));
        videoConfig(f);
        QVERIFY(f.hu.runUntil([&] { return f.hu.received(1, ::aap::MEDIA_VIDEO_FOCUS_REQUEST).size() == 1; }));
        // Older head units get the stock phone's request: mode and reason both written.
        ::aap::VideoFocusRequest req;
        const QByteArray body = f.hu.received(1, ::aap::MEDIA_VIDEO_FOCUS_REQUEST).first().body;
        QVERIFY(req.ParseFromArray(body.constData(), body.size()));
        QCOMPARE(req.mode(), int(::aap::FOCUS_PROJECTED));
        QVERIFY(req.has_reason());

        videoFocus(f, ::aap::FOCUS_NATIVE);
        f.hu.runUntil([] { return false; });
        QCOMPARE(f.hu.received(1, ::aap::MEDIA_VIDEO_FOCUS_REQUEST).size(), 1); // no nagging on its own

        ::aap::BluetoothPairingResponse r;
        r.set_status(0);
        r.set_already_paired(true);
        f.hu.send(kBtChannel, ::aap::BLUETOOTH_PAIRING_RESPONSE, r.SerializeAsString());
        f.hu.runUntil([] { return false; });
        QCOMPARE(f.hu.received(1, ::aap::MEDIA_VIDEO_FOCUS_REQUEST).size(), 2);

        // Shown now: the stream starts again (NATIVE had stopped it).
        const int starts = f.hu.received(1, ::aap::MEDIA_START).size();
        videoFocus(f, ::aap::FOCUS_PROJECTED);
        f.hu.runUntil([] { return false; });
        QCOMPARE(f.hu.received(1, ::aap::MEDIA_START).size(), starts + 1);
    }

    // A car that showed us right away is not asked again.
    void focusNotAskedAgainOnceShown()
    {
        Fixture f(this, QStringLiteral("DE:AD:BE:EF:00:01"));
        f.hu.services = [](::aap::ServiceDiscoveryResponse &r) { addBluetooth(r, {2}); };
        f.start(1, 0);
        QVERIFY(f.hu.runUntil([&] { return !f.hu.received(1, ::aap::MEDIA_SETUP).isEmpty()
                                        && !f.hu.received(kBtChannel, ::aap::BLUETOOTH_PAIRING_REQUEST).isEmpty(); }));
        videoConfig(f);
        QVERIFY(f.hu.runUntil([&] { return f.hu.received(1, ::aap::MEDIA_VIDEO_FOCUS_REQUEST).size() == 1; }));
        videoFocus(f, ::aap::FOCUS_PROJECTED);
        ::aap::BluetoothPairingResponse r;
        r.set_status(0);
        r.set_already_paired(true);
        f.hu.send(kBtChannel, ::aap::BLUETOOTH_PAIRING_RESPONSE, r.SerializeAsString());
        // Later the driver goes to the car's own screen: still not asked.
        videoFocus(f, ::aap::FOCUS_NATIVE);
        QTest::qWait(50);
        f.hu.runUntil([] { return false; });
        QCOMPARE(f.hu.received(1, ::aap::MEDIA_VIDEO_FOCUS_REQUEST).size(), 1);
    }

    // Head units >= 1.6 keep the focus request they were verified with (mode only).
    void modernFocusRequestUnchanged()
    {
        Fixture f(this, QStringLiteral("DE:AD:BE:EF:00:01"));
        f.start(1, 6);
        QVERIFY(f.hu.runUntil([&] { return !f.hu.received(1, ::aap::MEDIA_SETUP).isEmpty(); }));
        videoConfig(f);
        QVERIFY(f.hu.runUntil([&] { return f.hu.received(1, ::aap::MEDIA_VIDEO_FOCUS_REQUEST).size() == 1; }));
        QCOMPARE(f.hu.received(1, ::aap::MEDIA_VIDEO_FOCUS_REQUEST).first().body, QByteArray::fromHex("1001"));
    }

private:
    struct Fixture;
    static void videoConfig(Fixture &f);
    static void videoFocus(Fixture &f, int mode);

    static void addBluetooth(::aap::ServiceDiscoveryResponse &r, std::initializer_list<int> methods)
    {
        auto *bt = r.add_services();
        bt->set_id(kBtChannel);
        bt->mutable_bluetooth_service()->set_car_address("00:11:22:aa:bb:cc");
        for (int m : methods)
            bt->mutable_bluetooth_service()->add_supported_pairing_methods(m);
    }

    struct Fixture {
        Fixture(TestSessionBluetooth *t, const QString &address, bool pairing = true)
            : session(&transport, config(t, address, pairing), new NullVideo)
            , hu(&transport, t->m_cert, t->m_key)
        {
            if (address.isEmpty())
                start(1, 6);
        }
        static Session::Config config(TestSessionBluetooth *t, const QString &address, bool pairing)
        {
            Session::Config c;
            c.certPath = t->m_cert;
            c.keyPath = t->m_key;
            c.bluetoothPairing = pairing;
            // Never fall back to the test machine's BlueZ.
            c.bluetoothAddress = address.isEmpty() ? QStringLiteral("DE:AD:BE:EF:00:00") : address;
            return c;
        }
        void start(int major, int minor)
        {
            QVERIFY(hu.ok());
            session.start();
            hu.begin(major, minor);
        }
        LoopbackTransport transport;
        Session session;
        ScriptedHeadUnit hu;
    };

    QTemporaryDir m_dir;
    QString m_cert, m_key;
};

void TestSessionBluetooth::videoConfig(Fixture &f)
{
    ::aap::MediaConfig cfg;
    cfg.set_status(2);
    cfg.set_max_unacked(30);
    cfg.add_configuration_indices(0);
    f.hu.send(1, ::aap::MEDIA_CONFIG, cfg.SerializeAsString());
}

void TestSessionBluetooth::videoFocus(Fixture &f, int mode)
{
    ::aap::VideoFocusNotification n;
    n.set_mode(mode);
    n.set_unsolicited(false);
    f.hu.send(1, ::aap::MEDIA_VIDEO_FOCUS_NOTIFICATION, n.SerializeAsString());
}

QTEST_GUILESS_MAIN(TestSessionBluetooth)
#include "test_session_bluetooth.moc"
