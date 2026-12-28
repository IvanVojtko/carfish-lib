// The car's microphone in a Session, against a scripted head unit: the voice
// button opens it only when the application wants that, a held button does not
// close it again, and it never stays open for longer than the limit.
#include "scriptedheadunit.h"

#include <carfish/session.h>

#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace carfish;
using namespace carfish::test;

namespace {
constexpr quint8 kInputChannel = 3;
constexpr quint8 kMicChannel = 5;
constexpr int kVoiceKey = 231;
} // namespace

class TestSessionMicrophone : public QObject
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

    void voiceKeyOpensAndCloses()
    {
        Fixture f(this, true, 30000);
        QVERIFY(f.ready());
        QSignalSpy voice(&f.session, &Session::voiceRequested), started(&f.session, &Session::microphoneStarted),
                stopped(&f.session, &Session::microphoneStopped);
        f.press();
        QCOMPARE(f.requests(), (QList<bool>{true}));
        f.answer();
        QCOMPARE(started.size(), 1);
        f.press(true); // still held: the same press, not a second one
        QCOMPARE(f.requests(), (QList<bool>{true}));
        QCOMPARE(voice.size(), 1);
        f.press();
        QCOMPARE(f.requests(), (QList<bool>{true, false}));
        QCOMPARE(stopped.size(), 1);
        QCOMPARE(voice.last().first().toBool(), false);
    }

    void closedAfterTheLimit()
    {
        Fixture f(this, true, 400);
        QVERIFY(f.ready());
        QSignalSpy voice(&f.session, &Session::voiceRequested), stopped(&f.session, &Session::microphoneStopped);
        f.press();
        f.answer();
        QVERIFY(stopped.wait(3000));
        QCOMPARE(f.requests(), (QList<bool>{true, false}));
        QCOMPARE(voice.last().first().toBool(), false);
        // And the button works as before.
        f.press();
        QCOMPARE(f.requests(), (QList<bool>{true, false, true}));
    }

    void staysClosedWhenNotWanted()
    {
        Fixture f(this, false, 30000);
        QVERIFY(f.ready());
        QSignalSpy voice(&f.session, &Session::voiceRequested);
        f.press();
        f.press();
        QVERIFY(f.requests().isEmpty());
        QCOMPARE(voice.size(), 2);
        QCOMPARE(voice.last().first().toBool(), true);
    }

    // An assistant opens and closes the microphone itself; the button, left
    // to the application, changes nothing on its own.
    void applicationOpensAndCloses()
    {
        Fixture f(this, false, 30000);
        QVERIFY(f.ready());
        QSignalSpy voice(&f.session, &Session::voiceRequested), started(&f.session, &Session::microphoneStarted),
                stopped(&f.session, &Session::microphoneStopped);
        QVERIFY(f.session.hasMicrophone());
        f.press();
        QCOMPARE(voice.size(), 1);
        QVERIFY(f.requests().isEmpty());
        QVERIFY(f.session.setMicrophone(true));
        QVERIFY(f.session.setMicrophone(true)); // already open: nothing more is sent
        QCOMPARE(f.requests(), (QList<bool>{true}));
        f.answer();
        QCOMPARE(started.size(), 1);
        f.press();
        QCOMPARE(f.requests(), (QList<bool>{true}));
        QVERIFY(f.session.setMicrophone(false));
        QCOMPARE(f.requests(), (QList<bool>{true, false}));
        QCOMPARE(stopped.size(), 1);
    }

    void applicationMicrophoneIsLimitedToo()
    {
        Fixture f(this, false, 400);
        QVERIFY(f.ready());
        QSignalSpy stopped(&f.session, &Session::microphoneStopped);
        QVERIFY(f.session.setMicrophone(true));
        f.answer();
        QVERIFY(stopped.wait(3000));
        QCOMPARE(f.requests(), (QList<bool>{true, false}));
    }

private:
    struct Fixture {
        Fixture(TestSessionMicrophone *t, bool opens, int maxMs)
            : session(&transport, config(t, opens, maxMs), new NullVideo)
            , hu(&transport, t->m_cert, t->m_key)
        {
            hu.services = [](::aap::ServiceDiscoveryResponse &r) {
                auto *input = r.add_services();
                input->set_id(kInputChannel);
                input->mutable_input_source_service()->add_keycodes_supported(kVoiceKey);
                auto *mic = r.add_services();
                mic->set_id(kMicChannel);
                auto *cfg = mic->mutable_media_source_service()->mutable_audio_config();
                cfg->set_sample_rate(16000);
                cfg->set_bits_per_sample(16);
                cfg->set_channels(1);
            };
        }
        static Session::Config config(TestSessionMicrophone *t, bool opens, int maxMs)
        {
            Session::Config c;
            c.certPath = t->m_cert;
            c.keyPath = t->m_key;
            c.voiceKeyOpensMicrophone = opens;
            c.microphoneMaxMs = maxMs;
            return c;
        }
        bool ready()
        {
            session.start();
            hu.begin(1, 6);
            return hu.runUntil([this] { return hu.channelOpened(kMicChannel) && hu.channelOpened(kInputChannel); });
        }
        void press(bool longpress = false)
        {
            for (bool down : {true, false}) {
                if (longpress && !down)
                    break;
                ::aap::InputReport r;
                r.set_timestamp(1);
                auto *key = r.mutable_key_event()->add_keys();
                key->set_keycode(kVoiceKey);
                key->set_down(down);
                key->set_longpress(longpress);
                hu.send(kInputChannel, ::aap::INPUT_REPORT, r.SerializeAsString());
            }
        }
        void answer()
        {
            ::aap::MicrophoneResponse r;
            r.set_status(0);
            r.set_session_id(1);
            hu.send(kMicChannel, ::aap::MEDIA_MICROPHONE_RESPONSE, r.SerializeAsString());
        }
        // What the phone asked for so far: open or close.
        QList<bool> requests()
        {
            while (hu.step()) {}
            QList<bool> out;
            for (const auto &m : hu.received(kMicChannel, ::aap::MEDIA_MICROPHONE_REQUEST)) {
                ::aap::MicrophoneRequest req;
                req.ParseFromArray(m.body.constData(), m.body.size());
                out << req.open();
            }
            return out;
        }

        LoopbackTransport transport;
        Session session;
        ScriptedHeadUnit hu;
    };

    QTemporaryDir m_dir;
    QString m_cert, m_key;
};

QTEST_GUILESS_MAIN(TestSessionMicrophone)
#include "test_session_microphone.moc"
