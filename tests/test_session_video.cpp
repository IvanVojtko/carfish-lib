// Video flow control in a Session, against a scripted head unit that takes
// two unacknowledged frames (as an older one does): frames it has no room for
// wait and go out in order as its acks come, the stream is told to stop
// encoding meanwhile, and only a queue that keeps growing is dropped for a key
// frame. Dropping at once cost a car on the phone's hardware encoder all but
// 2 frames a second.
#include "scriptedheadunit.h"

#include <carfish/session.h>

#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

using namespace carfish;
using namespace carfish::test;

namespace {
constexpr quint8 kVideoChannel = 1;

class FakeVideo : public VideoStream
{
public:
    using VideoStream::VideoStream;
    bool start(const VideoFormat &, QString *) override
    {
        ++starts;
        return true;
    }
    void stop() override { ++stops; }
    void requestKeyFrame() override { ++keyRequests; }
    void setHeadUnitBusy(bool b) override { busy = b; }
    void emitFrame(const QByteArray &au, bool key) { emit frame(au, 0, key); }

    int starts = 0;
    int stops = 0;
    int keyRequests = 0;
    bool busy = false;
};
} // namespace

class TestSessionVideo : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_cert = m_dir.path() + QStringLiteral("/cert.pem");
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

    // The car is slow to ack: nothing is lost and nothing asks for a key frame.
    void slowCarGetsEveryFrameInOrder()
    {
        Fixture f(this);
        QVERIFY(f.shown());
        const int keys = f.video->keyRequests; // the one for being shown
        f.video->emitFrame("I0", true);
        f.video->emitFrame("P1", false);
        QCOMPARE(f.sent(), (QStringList{"I0", "P1"}));
        QVERIFY(f.video->busy);
        f.video->emitFrame("P2", false); // already in the encoder
        f.video->emitFrame("P3", false);
        QCOMPARE(f.sent().size(), 2);
        f.ack(1);
        QCOMPARE(f.sent(), (QStringList{"I0", "P1", "P2"}));
        QVERIFY(f.video->busy);
        f.ack(1);
        QCOMPARE(f.sent(), (QStringList{"I0", "P1", "P2", "P3"}));
        f.ack(2);
        QVERIFY(!f.video->busy);
        f.video->emitFrame("P4", false);
        QCOMPARE(f.sent().last(), QStringLiteral("P4"));
        QCOMPARE(f.video->keyRequests, keys);
    }

    // A key frame makes what still waits useless: it goes out in its place.
    void keyFrameReplacesWaitingFrames()
    {
        Fixture f(this);
        QVERIFY(f.shown());
        f.video->emitFrame("I0", true);
        f.video->emitFrame("P1", false);
        f.video->emitFrame("P2", false);
        f.video->emitFrame("I3", true);
        f.ack(1);
        f.ack(1);
        QCOMPARE(f.sent(), (QStringList{"I0", "P1", "I3"}));
    }

    // A stream that goes on encoding while told the car is busy: past the
    // queue limit everything waiting is dropped and the next key frame sent.
    void runawayStreamFallsBackToKeyFrame()
    {
        Fixture f(this);
        QVERIFY(f.shown());
        const int keys = f.video->keyRequests;
        f.video->emitFrame("I0", true);
        f.video->emitFrame("P1", false);
        for (int i = 2; i < 30; ++i)
            f.video->emitFrame(QByteArray("P") + QByteArray::number(i), false);
        QCOMPARE(f.video->keyRequests, keys + 1);
        f.ack(2);
        QCOMPARE(f.sent(), (QStringList{"I0", "P1"})); // P frames after the drop are of no use
        f.video->emitFrame("I9", true);
        QCOMPARE(f.sent(), (QStringList{"I0", "P1", "I9"}));
    }

    // Under a car overlay nothing goes out, nothing waits, and the stream may draw.
    void transientOverlayReleasesTheStream()
    {
        Fixture f(this);
        QVERIFY(f.shown());
        f.video->emitFrame("I0", true);
        f.video->emitFrame("P1", false);
        f.video->emitFrame("P2", false);
        QVERIFY(f.video->busy);
        f.focus(::aap::FOCUS_NATIVE_TRANSIENT);
        QVERIFY(!f.video->busy);
        f.ack(2);
        QCOMPARE(f.sent(), (QStringList{"I0", "P1"}));
    }

    // A record that doesn't verify while the picture is up. TLS is broken from
    // then on, so the MEDIA_STOP for the running stream can't be encrypted;
    // sending it from fail() failed again and never ended. The session ends
    // once, for the first reason.
    void brokenTlsWhileShownEndsTheSessionOnce()
    {
        Fixture f(this);
        QVERIFY(f.shown());
        f.video->emitFrame("I0", true);
        QSignalSpy finished(&f.session, &Session::finished);
        QByteArray record = QByteArray::fromHex("1703030020");
        record.append(QByteArray(32, '\x5a'));
        f.hu.sendRawFrame(kVideoChannel, 0x0b, record); // first | last | encrypted
        QCOMPARE(finished.count(), 1);
        const QString reason = finished.first().first().toString();
        QVERIFY2(reason.startsWith(QStringLiteral("can't decrypt a message from the head unit")), qPrintable(reason));
        QCOMPARE(f.video->stops, 1);
    }

private:
    struct Fixture {
        explicit Fixture(TestSessionVideo *t)
            : video(new FakeVideo)
            , session(&transport, config(t), video)
            , hu(&transport, t->m_cert, t->m_key)
        {
            session.start();
            hu.begin(1, 6);
        }
        static Session::Config config(TestSessionVideo *t)
        {
            Session::Config c;
            c.certPath = t->m_cert;
            c.keyPath = t->m_key;
            c.bluetoothPairing = false;
            c.bluetoothAddress = QStringLiteral("DE:AD:BE:EF:00:00");
            return c;
        }
        // Answers the video setup with room for two frames, then shows us.
        bool shown()
        {
            if (!hu.runUntil([&] { return !hu.received(kVideoChannel, ::aap::MEDIA_SETUP).isEmpty(); }))
                return false;
            ::aap::MediaConfig cfg;
            cfg.set_status(2);
            cfg.set_max_unacked(2);
            cfg.add_configuration_indices(0);
            hu.send(kVideoChannel, ::aap::MEDIA_CONFIG, cfg.SerializeAsString());
            if (!hu.runUntil([&] { return !hu.received(kVideoChannel, ::aap::MEDIA_START).isEmpty(); }))
                return false;
            focus(::aap::FOCUS_PROJECTED);
            return video->starts == 1;
        }
        void focus(int mode)
        {
            ::aap::VideoFocusNotification n;
            n.set_mode(mode);
            n.set_unsolicited(false);
            hu.send(kVideoChannel, ::aap::MEDIA_VIDEO_FOCUS_NOTIFICATION, n.SerializeAsString());
            hu.runUntil([] { return false; });
        }
        void ack(int n)
        {
            ::aap::MediaAck a;
            a.set_session_id(0);
            a.set_ack(quint32(n));
            hu.send(kVideoChannel, ::aap::MEDIA_ACK, a.SerializeAsString());
            hu.runUntil([] { return false; });
        }
        // The frames on the wire so far, timestamps cut off.
        QStringList sent()
        {
            hu.runUntil([] { return false; });
            QStringList out;
            for (const auto &r : hu.received(kVideoChannel, ::aap::MEDIA_DATA))
                out << QString::fromLatin1(r.body.mid(8));
            return out;
        }
        LoopbackTransport transport;
        FakeVideo *video; // owned by the session
        Session session;
        ScriptedHeadUnit hu;
    };

    QTemporaryDir m_dir;
    QString m_cert, m_key;
};

QTEST_GUILESS_MAIN(TestSessionVideo)
#include "test_session_video.moc"
