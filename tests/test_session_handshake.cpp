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
        LoopbackTransport transport;
        Session session;
        ScriptedHeadUnit hu;
    };

    QTemporaryDir m_dir;
    QString m_cert, m_key;
};

QTEST_GUILESS_MAIN(TestSessionHandshake)
#include "test_session_handshake.moc"
