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
        m_cert = m_dir.filePath(QStringLiteral("cert.pem"));
        m_key = m_dir.filePath(QStringLiteral("key.pem"));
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

private:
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

QTEST_GUILESS_MAIN(TestSessionBluetooth)
#include "test_session_bluetooth.moc"
