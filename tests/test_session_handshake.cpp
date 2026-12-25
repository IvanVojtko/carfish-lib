// How a Session ends when the head unit misbehaves during the handshake or
// sends something that doesn't decrypt, against a scripted head unit.
#include "scriptedheadunit.h"

#include <carfish/session.h>

#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace carfish;
using namespace carfish::test;

class TestSessionHandshake : public QObject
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

    // The head unit asks for the version, gets the answer and says no more.
    void quietAfterVersionRequestEndsTheSession()
    {
        Fixture f(this, 100);
        QSignalSpy finished(&f.session, &Session::finished);
        f.session.start();
        f.hu.begin(1, 0);
        QVERIFY(finished.wait(2000));
        const QString reason = finished.first().first().toString();
        QVERIFY2(reason.contains(QStringLiteral("went quiet during the TLS handshake")), qPrintable(reason));
    }

    // ... or never answers the service discovery request.
    void quietInServiceDiscoveryEndsTheSession()
    {
        Fixture f(this, 100);
        QSignalSpy finished(&f.session, &Session::finished);
        f.session.start();
        f.hu.begin(1, 6);
        // Run the handshake up to AUTH_COMPLETE; the phone answers that with
        // its service discovery request, which is left unanswered.
        QVERIFY(f.hu.runUntil([&] { return f.hu.encrypting(); }));
        QVERIFY(!f.transport.written.isEmpty());
        QVERIFY(finished.wait(2000));
        const QString reason = finished.first().first().toString();
        QVERIFY2(reason.contains(QStringLiteral("went quiet during service discovery")), qPrintable(reason));
    }

    // Once the channels are open the head unit may be silent.
    void runningSessionMayBeQuiet()
    {
        Fixture f(this, 100);
        QSignalSpy finished(&f.session, &Session::finished);
        f.session.start();
        f.hu.begin(1, 6);
        QVERIFY(f.hu.runUntil([&] { return f.hu.channelOpened(1); }));
        QTest::qWait(400);
        QCOMPARE(finished.count(), 0);
    }

    void timeoutCanBeTurnedOff()
    {
        Fixture f(this, 0);
        QSignalSpy finished(&f.session, &Session::finished);
        f.session.start();
        f.hu.begin(1, 0);
        QTest::qWait(400);
        QCOMPARE(finished.count(), 0);
    }

    void tlsWithoutVersionRequestEndsTheSession()
    {
        Fixture f(this, 15000);
        QSignalSpy finished(&f.session, &Session::finished);
        f.session.start();
        f.hu.beginWithTls();
        QCOMPARE(finished.count(), 1);
        const QString reason = finished.first().first().toString();
        QVERIFY2(reason.contains(QStringLiteral("without asking for the protocol version")), qPrintable(reason));
    }

    // A record that doesn't verify: the reason says where and why.
    void undecryptableFrameIsDescribed()
    {
        Fixture f(this, 15000);
        QSignalSpy finished(&f.session, &Session::finished);
        f.session.start();
        f.hu.begin(1, 6);
        QVERIFY(f.hu.runUntil([&] { return f.hu.channelOpened(1); }));
        // TLS 1.2 application data, 32 bytes that were never encrypted.
        QByteArray record = QByteArray::fromHex("1703030020");
        record.append(QByteArray(32, '\x5a'));
        f.hu.sendRawFrame(3, 0x0b, record); // first | last | encrypted
        QCOMPARE(finished.count(), 1);
        const QString reason = finished.first().first().toString();
        QVERIFY2(reason.startsWith(QStringLiteral("can't decrypt a message from the head unit (channel 3, 37 B, "
                                                  "TLS application data 1703030020")), qPrintable(reason));
        // OpenSSL's own words follow the colon.
        QVERIFY2(reason.section(QStringLiteral("): "), 1).size() > 8, qPrintable(reason));
    }

    // A TLS alert in the frame is named as one.
    void alertRecordIsNamed()
    {
        Fixture f(this, 15000);
        QSignalSpy finished(&f.session, &Session::finished);
        f.session.start();
        f.hu.begin(1, 6);
        QVERIFY(f.hu.runUntil([&] { return f.hu.channelOpened(1); }));
        QByteArray record = QByteArray::fromHex("150303001a");
        record.append(QByteArray(26, '\x5a'));
        f.hu.sendRawFrame(0, 0x0b, record);
        QCOMPARE(finished.count(), 1);
        const QString reason = finished.first().first().toString();
        QVERIFY2(reason.contains(QStringLiteral("(channel 0, 31 B, TLS alert 150303001a")), qPrintable(reason));
    }

    // --- when a failed session blames the certificate ------------------------

    // The head unit goes quiet after TLS bytes went both ways and the session
    // gives up: that says nothing about the certificate.
    void givingUpOnAQuietHandshakeIsNotARefusal()
    {
        Fixture f(this, 100);
        QSignalSpy finished(&f.session, &Session::finished);
        QSignalSpy refused(&f.session, &Session::certificateRefused);
        f.startTls();
        QVERIFY(finished.wait(2000));
        QCOMPARE(refused.count(), 0);
    }

    // It hangs up at that point: the refusal rule ported from Autosail.
    void hangUpDuringTlsIsARefusal()
    {
        Fixture f(this, 15000);
        QSignalSpy finished(&f.session, &Session::finished);
        QSignalSpy refused(&f.session, &Session::certificateRefused);
        f.startTls();
        f.transport.hangUp();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(refused.count(), 1);
    }

    void hangUpBeforeTlsOrWhileRunningIsNotARefusal()
    {
        {
            Fixture f(this, 15000);
            QSignalSpy refused(&f.session, &Session::certificateRefused);
            f.session.start();
            f.transport.hangUp();
            QCOMPARE(refused.count(), 0);
        }
        Fixture f(this, 15000);
        QSignalSpy finished(&f.session, &Session::finished);
        QSignalSpy refused(&f.session, &Session::certificateRefused);
        f.session.start();
        f.hu.begin(1, 6);
        QVERIFY(f.hu.runUntil([&] { return f.hu.channelOpened(1); }));
        f.transport.hangUp();
        QCOMPARE(finished.count(), 1);
        QCOMPARE(refused.count(), 0);
    }

    void errorAuthCompleteIsARefusal()
    {
        Fixture f(this, 15000);
        QSignalSpy refused(&f.session, &Session::certificateRefused);
        f.startTls();
        ::aap::AuthComplete auth;
        auth.set_status(-3);
        f.hu.send(0, ::aap::MSG_AUTH_COMPLETE, auth.SerializeAsString());
        QCOMPARE(refused.count(), 1);
    }

    // A fatal TLS alert in answer to our certificate: only the ones about the
    // certificate count.
    void tlsAlert_data()
    {
        QTest::addColumn<int>("alert");
        QTest::addColumn<bool>("refusal");
        QTest::newRow("bad_certificate") << 42 << true;
        QTest::newRow("certificate_expired") << 45 << true;
        QTest::newRow("certificate_unknown") << 46 << true;
        QTest::newRow("unknown_ca") << 48 << true;
        QTest::newRow("access_denied") << 49 << true;
        QTest::newRow("handshake_failure") << 40 << false;
        QTest::newRow("internal_error") << 80 << false;
    }
    void tlsAlert()
    {
        QFETCH(int, alert);
        QFETCH(bool, refusal);
        Fixture f(this, 15000);
        QSignalSpy finished(&f.session, &Session::finished);
        QSignalSpy refused(&f.session, &Session::certificateRefused);
        f.startTls();
        QByteArray record = QByteArray::fromHex("1503030002"); // alert, TLS 1.2, 2 bytes
        record.append(char(2));                                 // fatal
        record.append(char(alert));
        f.hu.send(0, ::aap::MSG_ENCAPSULATED_SSL, record);
        QCOMPARE(finished.count(), 1);
        QVERIFY2(finished.first().first().toString().contains(QStringLiteral("alert")),
                 qPrintable(finished.first().first().toString()));
        QCOMPARE(refused.count(), refusal ? 1 : 0);
    }

    // What the car runs on is told once, before its channels open.
    void energySource_data()
    {
        QTest::addColumn<QVector<int>>("fuels");
        QTest::addColumn<bool>("electric");
        QTest::addColumn<bool>("combustion");
        QTest::newRow("not said") << QVector<int>() << false << false;
        QTest::newRow("electric") << QVector<int>{10} << true << false;
        QTest::newRow("petrol") << QVector<int>{1} << false << true;
        QTest::newRow("diesel") << QVector<int>{3, 4} << false << true;
        QTest::newRow("plug-in hybrid") << QVector<int>{1, 10} << true << true;
    }
    void energySource()
    {
        QFETCH(QVector<int>, fuels);
        QFETCH(bool, electric);
        QFETCH(bool, combustion);
        Fixture f(this, 15000);
        f.hu.services = [&](::aap::ServiceDiscoveryResponse &r) {
            auto *s = r.add_services();
            s->set_id(2);
            for (int fuel : fuels)
                s->mutable_sensor_source_service()->add_supported_fuel_types(fuel);
            s->mutable_sensor_source_service()->add_sensors()->set_sensor_type(::aap::SENSOR_NIGHT_MODE);
        };
        QSignalSpy source(&f.session, &Session::energySource);
        f.session.start();
        f.hu.begin(1, 6);
        QVERIFY(f.hu.runUntil([&] { return f.hu.channelOpened(2); }));
        QCOMPARE(source.count(), 1);
        QCOMPARE(source.first().at(0).toBool(), electric);
        QCOMPARE(source.first().at(1).toBool(), combustion);
    }

private:
    struct Fixture {
        Fixture(TestSessionHandshake *t, int timeoutMs)
            : session(&transport, config(t, timeoutMs), new NullVideo)
            , hu(&transport, t->m_cert, t->m_key)
        {
        }
        static Session::Config config(TestSessionHandshake *t, int timeoutMs)
        {
            Session::Config c;
            c.certPath = t->m_cert;
            c.keyPath = t->m_key;
            c.bluetoothPairing = false;
            c.handshakeTimeoutMs = timeoutMs;
            return c;
        }
        // Up to the point where TLS bytes went both ways: the head unit's
        // ClientHello is in, the phone's ServerHello and certificate are
        // written and left unanswered.
        void startTls()
        {
            session.start();
            hu.begin(1, 0);
            QVERIFY(hu.step()); // the version response -> ClientHello
            QVERIFY(!transport.written.isEmpty());
        }
        LoopbackTransport transport;
        Session session;
        ScriptedHeadUnit hu;
    };

    QTemporaryDir m_dir;
    QString m_cert, m_key;
};

QTEST_GUILESS_MAIN(TestSessionHandshake)
#include "test_session_handshake.moc"
