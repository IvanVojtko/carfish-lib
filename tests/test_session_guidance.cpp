// Audio focus and navigation voice (docs/aap-services.md "Audio"), against the
// scripted head unit in headunit.h.
#include "headunit.h"

#include <QElapsedTimer>
#include <QSignalSpy>
#include <QtTest>

#include <cmath>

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

    // A guidance sink, but the application supplies no voice: not opened, so
    // whatever voice there is has to go with the media.
    void guidanceSinkWithoutStream()
    {
        Rig rig;
        QVERIFY(rig.up(true, false));
        QSignalSpy spy(rig.session, &Session::guidanceChannelKnown);
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(0).toBool(), false);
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
    // the music plays on, and after 3 s of silence the voice stream stops and
    // the music's GAIN is asked back.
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
        QElapsedTimer sincePush;
        sincePush.start();
        rig.voice->push(100, true);
        QTRY_COMPARE(rig.hu.focusRequests().size(), 2);
        QCOMPARE(rig.hu.focusRequests().last(), int(aap::AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK));
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 1);
        if (sincePush.elapsed() < 150) // (not if this machine stalled meanwhile)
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
        QVERIFY(rig.media->running);
        QCOMPARE(rig.media->stops, 0);
        QCOMPARE(rig.hu.count(HeadUnit::Media, aap::MEDIA_STOP), 0);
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

    // Whatever the car answers to the prompt, the music goes on: lowered while
    // the voice speaks, back a second after it, never stopped.
    void musicIsLoweredNotStopped_data()
    {
        QTest::addColumn<int>("answer");
        QTest::newRow("gain") << int(aap::AUDIO_FOCUS_STATE_GAIN);
        QTest::newRow("gain transient") << int(aap::AUDIO_FOCUS_STATE_GAIN_TRANSIENT);
        QTest::newRow("guidance only (VW MIB3)") << int(aap::AUDIO_FOCUS_STATE_GAIN_TRANSIENT_GUIDANCE_ONLY);
        QTest::newRow("loss (Ford SYNC 4)") << int(aap::AUDIO_FOCUS_STATE_LOSS);
    }
    void musicIsLoweredNotStopped()
    {
        QFETCH(int, answer);
        Rig rig;
        answerPromptsWith(rig, answer);
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.media->running);
        QTRY_VERIFY(rig.voice->running);
        // Music all along, the voice for the first part of it, until the prompt
        // is over and the music has been playing again for a bit.
        int after = 0;
        for (int tick = 0; tick < 2000 && after < 10; ++tick) {
            rig.media->push(100, true);
            if (tick >= 5 && tick < 25)
                rig.voice->push(20, true);
            QTest::qWait(10);
            if (rig.hu.count(HeadUnit::Guidance, aap::MEDIA_STOP))
                ++after;
        }
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_STOP), 1);
        QCOMPARE(rig.hu.focusRequests().last(), int(aap::AUDIO_FOCUS_GAIN));
        QCOMPARE(rig.media->starts, 1);
        QCOMPARE(rig.media->stops, 0);

        // What the car got, in order (by order, not by time: a test machine
        // may stall).
        const int voiceStart = rig.hu.lastIndex(HeadUnit::Guidance, aap::MEDIA_START);
        const int voiceStop = rig.hu.lastIndex(HeadUnit::Guidance, aap::MEDIA_STOP);
        int lowest = 6000, beforeStop = 0, last = 0, silent = 0;
        for (int i = 0; i < rig.hu.received.size(); ++i) {
            const Rx &r = rig.hu.received.at(i);
            if (r.channel != HeadUnit::Media || r.id != aap::MEDIA_DATA)
                continue;
            last = HeadUnit::peak(r.body);
            if (last == 0) {
                ++silent; // ahead of each stream
                continue;
            }
            if (i < voiceStart)
                QCOMPARE(last, 6000);
            else
                lowest = qMin(lowest, last);
            if (i < voiceStop)
                beforeStop = last;
        }
        QCOMPARE(lowest, 1200);
        QCOMPARE(beforeStop, 6000); // back up while the prompt was still open
        QCOMPARE(last, 6000);
        // One chunk each: a third of the rig's ACK window of 4.
        QCOMPARE(silent, rig.hu.count(HeadUnit::Media, aap::MEDIA_START));
        // A car that said LOSS may have closed the music's stream: a new one,
        // without the player noticing. Others are left alone.
        QCOMPARE(rig.hu.count(HeadUnit::Media, aap::MEDIA_START),
                 answer == aap::AUDIO_FOCUS_STATE_LOSS ? 2 : 1);
    }

    // Encoded music is lowered by the stream itself, before its encoder.
    void encodedMusicIsLoweredByItsStream()
    {
        Rig rig;
        rig.hu.mediaCodec = aap::CODEC_AAC_LC_ADTS;
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.media->running);
        QTRY_VERIFY(rig.voice->running);
        rig.voice->push(300, true);
        QTRY_COMPARE(rig.media->gain, double(float(0.2)));
        QTRY_COMPARE_WITH_TIMEOUT(rig.media->gain, 1.0, 2000);
        QVERIFY(rig.media->running);
    }

    // A call in the middle of a prompt the car had let through: both stop, and
    // nothing is asked for while it lasts. The car gives the music back.
    void callStopsVoiceAndMusic()
    {
        Rig rig;
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.media->running);
        QTRY_VERIFY(rig.voice->running);
        rig.voice->push(300, true);
        QTRY_COMPARE(rig.hu.pcmBytes(HeadUnit::Guidance), 300 * 32);
        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS_TRANSIENT, true);
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_STOP), 1);
        QVERIFY(!rig.media->running);
        rig.voice->push(300, true);
        QTest::qWait(3300);
        QCOMPARE(rig.hu.pcmBytes(HeadUnit::Guidance), 300 * 32);
        QCOMPARE(rig.hu.focusRequests().size(), 2); // GAIN, the prompt
        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_GAIN, true);
        QTRY_VERIFY(rig.media->running);
    }

    // A car that refuses the prompt itself: the music asks to come back after it.
    void refusedPromptGivesMusicBack()
    {
        Rig rig;
        answerPromptsWith(rig, aap::AUDIO_FOCUS_STATE_LOSS_TRANSIENT);
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.media->running);
        QTRY_VERIFY(rig.voice->running);
        rig.voice->push(300, true);
        QTRY_VERIFY(!rig.media->running);
        QTRY_VERIFY_WITH_TIMEOUT(rig.media->running, 5000);
        QCOMPARE(rig.hu.focusRequests().last(), int(aap::AUDIO_FOCUS_GAIN));
    }

    // The driver listens to the radio: the prompt plays over it and lets go of
    // the focus. A GAIN would switch the car to the phone's music.
    void promptLeavesTheRadioOn()
    {
        Rig rig;
        answerPromptsWith(rig, aap::AUDIO_FOCUS_STATE_GAIN_TRANSIENT_GUIDANCE_ONLY);
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.media->running);
        QTRY_VERIFY(rig.voice->running);
        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS, true);
        QTRY_VERIFY(!rig.media->running);
        rig.voice->push(300, true);
        QTRY_COMPARE(rig.hu.pcmBytes(HeadUnit::Guidance), 300 * 32);
        QVERIFY(!rig.media->running);
        QTRY_COMPARE_WITH_TIMEOUT(rig.hu.focusRequests(),
                                  (QVector<int>{ aap::AUDIO_FOCUS_GAIN, aap::AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK,
                                                 aap::AUDIO_FOCUS_RELEASE }), 5000);
        QTest::qWait(100);
        QVERIFY(!rig.media->running);
        // Back to Android Auto on the car's side.
        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_GAIN, true);
        QTRY_VERIFY(rig.media->running);
    }

    // The voice's own channel counts once it works: refused, not set up or
    // without a running stream, the application has to mix the voice in.
    void unusableGuidanceChannelIsReported_data()
    {
        QTest::addColumn<int>("refuse");
        QTest::addColumn<int>("silent");
        QTest::addColumn<bool>("failStart");
        QTest::newRow("works") << -1 << -1 << false;
        QTest::newRow("refused") << int(HeadUnit::Guidance) << -1 << false;
        QTest::newRow("setup unanswered") << -1 << int(HeadUnit::Guidance) << false;
        QTest::newRow("stream fails") << -1 << -1 << true;
    }
    void unusableGuidanceChannelIsReported()
    {
        QFETCH(int, refuse);
        QFETCH(int, silent);
        QFETCH(bool, failStart);
        const bool works = refuse < 0 && silent < 0 && !failStart;
        Rig rig;
        rig.hu.refuseChannel = refuse;
        rig.hu.silentChannel = silent;
        QVERIFY(rig.up(true, true));
        rig.voice->failStart = failStart;
        QSignalSpy spy(rig.session, &Session::guidanceChannelKnown);
        QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 7000);
        QCOMPARE(spy.at(0).at(0).toBool(), works);
        QCOMPARE(rig.session->hasGuidanceChannel(), works);
    }

    // A chime shorter than the lead, with nothing after it.
    void shortChimeIsPlayed()
    {
        Rig rig;
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.voice->running);
        QTRY_VERIFY(rig.media->running);
        rig.voice->push(150, true);
        QTRY_COMPARE_WITH_TIMEOUT(rig.hu.pcmBytes(HeadUnit::Guidance), 150 * 32, 2500);
    }

    // A pure 2 kHz beep at 16 kHz: every 4th sample is zero.
    void beepIsNotSilence()
    {
        Rig rig;
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.voice->running);
        QTRY_VERIFY(rig.media->running);
        QByteArray beep(3200 * 2, '\0');
        for (int i = 0; i < 3200; ++i)
            qToLittleEndian<qint16>(qint16(qRound(6000 * std::sin(2 * M_PI * 2000 * i / 16000.0))),
                                    reinterpret_cast<uchar *>(beep.data()) + 2 * i);
        emit rig.voice->pcm(beep, 0);
        QTRY_COMPARE(rig.hu.pcmBytes(HeadUnit::Guidance), beep.size());
    }

    // The LOSS that answers the last prompt's RELEASE is no grant for the next
    // prompt; the one after it (Ford SYNC) is.
    void lateAnswerIsNoGrant()
    {
        Rig rig;
        rig.hu.focusAnswer = [](int) { return -1; };
        QVERIFY(rig.up(false, true));
        QTRY_VERIFY(rig.voice->running);
        rig.voice->push(300, true);
        QTRY_COMPARE_WITH_TIMEOUT(rig.hu.focusRequests().size(), 2, 5000); // the prompt, RELEASE
        rig.voice->push(300, true);
        QTRY_COMPARE(rig.hu.focusRequests().size(), 3);
        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS, false);
        QTest::qWait(100);
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 0);
        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS, false);
        QTRY_COMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_START), 1);
    }

    // A car that never answered the music's request for focus: the answer to a
    // later prompt is still the prompt's.
    void unansweredRequestIsSkipped()
    {
        Rig rig;
        rig.hu.focusFirst = true;
        rig.hu.focusAnswer = [](int) { return -1; };
        QVERIFY(rig.up(true, true));
        QTRY_VERIFY(rig.voice->running);
        QTRY_VERIFY(rig.media->running);
        QTest::qWait(2200);
        rig.voice->push(300, true);
        QTRY_COMPARE(rig.hu.focusRequests().size(), 2);
        rig.hu.sendFocus(aap::AUDIO_FOCUS_STATE_LOSS, false);
        QTest::qWait(100);
        QVERIFY(rig.media->running);
        QCOMPARE(rig.hu.count(HeadUnit::Guidance, aap::MEDIA_STOP), 0);
    }

    // Focus given before the media channel is set up counts once it is.
    void focusBeforeSetupStartsMusic()
    {
        Rig rig;
        rig.hu.focusFirst = true;
        rig.hu.focusAnswer = [](int) { return -1; };
        QVERIFY(rig.up(true, false));
        QTRY_VERIFY(rig.media->running);
        QCOMPARE(rig.hu.count(HeadUnit::Media, aap::MEDIA_START), 1);
    }

private:
    static void answerPromptsWith(Rig &rig, int state)
    {
        rig.hu.focusAnswer = [state](int request) {
            return request == aap::AUDIO_FOCUS_GAIN ? int(aap::AUDIO_FOCUS_STATE_GAIN)
                 : request == aap::AUDIO_FOCUS_RELEASE ? int(aap::AUDIO_FOCUS_STATE_LOSS) : state;
        };
    }
};

QTEST_GUILESS_MAIN(TestSessionGuidance)
#include "test_session_guidance.moc"
