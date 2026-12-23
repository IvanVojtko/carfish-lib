// Audio focus and navigation voice (docs/aap-services.md "Audio"), against the
// scripted head unit in headunit.h.
#include "headunit.h"

#include <QSignalSpy>
#include <QtTest>

using namespace testhu;
using carfish::Session;

namespace {

TestCert *g_cert = nullptr; // one per run

struct Rig {
    const TestCert &cert = *g_cert;
    LoopTransport *transport = nullptr;
    HeadUnit hu;
    TestAudio *media = nullptr;
    TestAudio *voice = nullptr;
    Session *session = nullptr;

    // withMedia / withVoice: whether the phone supplies those streams.
    bool up(bool withMedia, bool withVoice)
    {
        transport = new LoopTransport;
        if (!hu.init(transport, cert))
            return false;
        Session::Config cfg;
        cfg.certPath = cert.cert;
        cfg.keyPath = cert.key;
        media = withMedia ? new TestAudio : nullptr;
        session = new Session(transport, cfg, new NullVideo, media);
        if (withVoice) {
            voice = new TestAudio;
            session->setGuidanceStream(voice);
        }
        session->start();
        return true;
    }
    ~Rig()
    {
        delete session;
        delete transport;
    }
};

} // namespace

class TestSessionGuidance : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase()
    {
        if (QStandardPaths::findExecutable(QStringLiteral("openssl")).isEmpty())
            QSKIP("needs the openssl tool for a test certificate");
        g_cert = new TestCert;
        QVERIFY(g_cert->make());
    }
    void cleanupTestCase() { delete g_cert; }

    // A car without a guidance sink: the application is told so (it mixes the
    // voice into media), and no guidance channel is opened.
    void noGuidanceChannel()
    {
        Rig rig;
        rig.hu.guidanceSink = false;
        QVERIFY(rig.up(true, true));
        QSignalSpy spy(rig.session, &Session::guidanceChannelKnown);
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).toBool(), false);
        QVERIFY(!rig.session->hasGuidanceChannel());
        QTRY_VERIFY(rig.media->running);
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MSG_CHANNEL_OPEN_REQUEST), 0);
        QCOMPARE(rig.voice->starts, 0);
    }

    // A guidance sink, but the application supplies no voice: reported, not opened.
    void guidanceSinkWithoutStream()
    {
        Rig rig;
        QVERIFY(rig.up(true, false));
        QSignalSpy spy(rig.session, &Session::guidanceChannelKnown);
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).toBool(), true);
        QTRY_VERIFY(rig.media->running);
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MSG_CHANNEL_OPEN_REQUEST), 0);
    }

    // Media focus: ducking and transient gains no longer stop the music; a
    // plain or transient loss does, and GAIN brings it back.
    void mediaFocusTransitions()
    {
        Rig rig;
        QVERIFY(rig.up(true, false));
        QTRY_VERIFY(rig.media->running);
        QCOMPARE(rig.hu.focusRequests(), QVector<int>{ aap::AUDIO_FOCUS_GAIN });
        QCOMPARE(rig.media->rate, 48000);
        QCOMPARE(rig.hu.count(HeadUnit::Media, aap::MEDIA_START), 1);

        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS_TRANSIENT_CAN_DUCK, true);
        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_GAIN_TRANSIENT, true);
        QTest::qWait(100);
        QVERIFY(rig.media->running);
        QCOMPARE(rig.hu.count(HeadUnit::Media, aap::MEDIA_STOP), 0);

        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS_TRANSIENT, true);
        QTRY_VERIFY(!rig.media->running);
        QTRY_COMPARE(rig.hu.count(HeadUnit::Media, aap::MEDIA_STOP), 1);

        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_GAIN, true);
        QTRY_VERIFY(rig.media->running);
        QCOMPARE(rig.hu.count(HeadUnit::Media, aap::MEDIA_START), 2);

        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS, true);
        QTRY_VERIFY(!rig.media->running);
    }

    // Shutdown hands the focus back before saying bye.
    void shutdownReleasesFocus()
    {
        Rig rig;
        QVERIFY(rig.up(true, false));
        QTRY_VERIFY(rig.media->running);
        rig.session->shutdown();
        QTRY_VERIFY(rig.hu.lastIndex(0, aap::MSG_BYEBYE_REQUEST) >= 0);
        const int release = rig.hu.lastIndex(0, aap::MSG_AUDIO_FOCUS_REQUEST);
        QVERIFY(release >= 0);
        QCOMPARE(rig.hu.focusRequests().last(), int(aap::AUDIO_FOCUS_RELEASE));
        QVERIFY(release < rig.hu.lastIndex(0, aap::MSG_BYEBYE_REQUEST));
    }

    // A prompt over playing music: may-duck request, voice stream with a lead,
    // the music pauses for a GAIN_TRANSIENT answer, and after 3 s of silence
    // the voice stream stops and the music's GAIN is asked back.
    void promptOverMusic()
    {
        Rig rig;
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.media->running);
        QTRY_VERIFY(rig.voice->running);
        QCOMPARE(rig.voice->rate, 16000);
        QCOMPARE(rig.voice->channels, 1);

        // Silence opens nothing.
        for (int i = 0; i < 5; ++i)
            rig.voice->push(100, false);
        QTest::qWait(100);
        QCOMPARE(rig.hu.focusRequests().size(), 1);
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 0);

        // Sound: ask for may-duck focus; music focus is held, so the stream
        // starts at once and data flows after the 200 ms lead.
        rig.voice->push(100, true);
        QTRY_COMPARE(rig.hu.focusRequests().size(), 2);
        QCOMPARE(rig.hu.focusRequests().last(), int(aap::AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK));
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 1);
        // The car answered GAIN_TRANSIENT: for the voice, the music waits.
        QTRY_VERIFY(!rig.media->running);
        QCOMPARE(rig.hu.pcmBytes(HeadUnit::Guidance), 0); // still building the lead
        rig.voice->push(100, true);
        rig.voice->push(100, true);
        QTRY_COMPARE(rig.hu.pcmBytes(HeadUnit::Guidance), 3 * 3200);

        // Silence keeps the stream (it is part of the prompt) until 3 s pass.
        rig.voice->push(100, false);
        QTRY_COMPARE(rig.hu.pcmBytes(HeadUnit::Guidance), 4 * 3200);
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_STOP), 0);
        QTRY_COMPARE_WITH_TIMEOUT(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_STOP), 1, 5000);
        QTRY_COMPARE(rig.hu.focusRequests().last(), int(aap::AUDIO_FOCUS_GAIN));
        QTRY_VERIFY(rig.media->running);
        QVERIFY(rig.hu.lastIndex(HeadUnit::Guidance, aap::MEDIA_STOP)
                < rig.hu.lastIndex(0, aap::MSG_AUDIO_FOCUS_REQUEST));

        // The next prompt is a new stream with a new session id.
        rig.voice->push(300, true);
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 2);
    }

    // Ford SYNC 4 answers the may-duck request with a plain LOSS: that is a
    // grant. Up to 1 s is held while waiting; without media, focus is released
    // after the prompt.
    void syncLossCountsAsGrant()
    {
        Rig rig;
        rig.hu.focusAnswer = [](int request) {
            return request == aap::AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK ? -1 : int(aap::AUDIO_FOCUS_STATE_LOSS);
        };
        QVERIFY(rig.up(false, true));
        QTRY_VERIFY(rig.voice->running);

        for (int i = 0; i < 20; ++i) // 2 s of voice before the car answers
            rig.voice->push(100, true);
        QTRY_COMPARE(rig.hu.focusRequests(), QVector<int>{ aap::AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK });
        QTest::qWait(100);
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 0);

        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS, false);
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 1);
        // The newest second, not all two.
        QTRY_COMPARE(rig.hu.pcmBytes(HeadUnit::Guidance), 10 * 3200);

        QTRY_COMPARE_WITH_TIMEOUT(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_STOP), 1, 5000);
        QTRY_COMPARE(rig.hu.focusRequests().last(), int(aap::AUDIO_FOCUS_RELEASE));
    }

    // LOSS_TRANSIENT (a call) answering the prompt is no grant; the car giving
    // focus back mid-prompt starts the stream.
    void lossTransientIsNoGrant()
    {
        Rig rig;
        rig.hu.focusAnswer = [](int request) {
            return request == aap::AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK ? int(aap::AUDIO_FOCUS_STATE_LOSS_TRANSIENT) : -1;
        };
        QVERIFY(rig.up(false, true));
        QTRY_VERIFY(rig.voice->running);
        rig.voice->push(300, true);
        QTRY_COMPARE(rig.hu.focusRequests().size(), 1);
        QTest::qWait(200);
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 0);

        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_GAIN_TRANSIENT_GUIDANCE_ONLY, true);
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 1);
        QTRY_COMPARE(rig.hu.pcmBytes(HeadUnit::Guidance), 300 * 32);

        // Lost mid-prompt: the stream closes; the queue does not grow stale.
        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS_TRANSIENT, true);
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_STOP), 1);
    }

    // Before protocol 5 the voice respects the car's window (+4 chunks) and
    // resumes on acks.
    void guidanceFlowControl()
    {
        Rig rig;
        rig.hu.autoAck = false;
        rig.hu.maxUnacked = 2;
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.media->running);
        QTRY_VERIFY(rig.voice->running);
        for (int i = 0; i < 10; ++i)
            rig.voice->push(100, true);
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_DATA), 6);
        QTest::qWait(100);
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_DATA), 6);
        aap::MediaAck ack;
        ack.set_ack(4);
        rig.hu.send(HeadUnit::Guidance, aap::MEDIA_ACK, ack.SerializeAsString());
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_DATA), 10);
    }
};

QTEST_GUILESS_MAIN(TestSessionGuidance)
#include "test_session_guidance.moc"
