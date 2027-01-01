// Media audio in a Session, against a scripted head unit: the codec asked for
// in MEDIA_SETUP follows the car's media sink (PCM, or AAC when the stream can
// encode it), AAC goes out with the config or ADTS header the car needs, and
// the log says where the setup stalls when the car never answers.
#include "scriptedheadunit.h"

#include <carfish/session.h>

#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace carfish;
using namespace carfish::test;

namespace {
constexpr quint8 kAudioChannel = 4;

class FakeAudio : public AudioStream
{
public:
    explicit FakeAudio(bool aac) : m_aac(aac) {}
    bool start(int sampleRate, int channels, QString *) override
    {
        started = true;
        rate = sampleRate;
        chans = channels;
        return true;
    }
    void stop() override { started = false; ++stops; }
    void prepare(int sampleRate, int channels) override
    {
        ++prepares;
        preparedBeforeStart = !started;
        rate = sampleRate;
        chans = channels;
    }
    bool setCodec(AudioCodec c) override
    {
        if (c == AudioCodec::Aac && !m_aac)
            return false;
        codec = c;
        return true;
    }
    void emitData(const QByteArray &d) { emit pcm(d, 0); }

    bool started = false;
    bool preparedBeforeStart = false;
    int prepares = 0, stops = 0;
    int rate = 0, chans = 0;
    AudioCodec codec = AudioCodec::Pcm;

private:
    bool m_aac;
};
} // namespace

class TestSessionAudio : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        // QTemporaryDir::filePath() is Qt 5.9: Sailfish has 5.6.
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

    void pcmSinkGetsPcm()
    {
        Fixture f(this, ::aap::CODEC_PCM, true);
        QCOMPARE(setupType(f), int(::aap::CODEC_PCM));
        configureAndFocus(f);
        QVERIFY(f.hu.received(kAudioChannel, ::aap::MEDIA_CODEC_CONFIG).isEmpty());
        QVERIFY(f.audio->started);
        QCOMPARE(f.audio->rate, 48000);
        QCOMPARE(f.audio->chans, 2);
        const QByteArray pcm(8192, '\x01');
        f.audio->emitData(pcm);
        QCOMPARE(lastData(f), pcm);
    }

    void aacSinkGetsAacWithConfig()
    {
        Fixture f(this, ::aap::CODEC_AAC_LC, true);
        QCOMPARE(setupType(f), int(::aap::CODEC_AAC_LC));
        QVERIFY(f.audio->codec == AudioCodec::Aac);
        configureAndFocus(f);
        const auto cfg = f.hu.received(kAudioChannel, ::aap::MEDIA_CODEC_CONFIG);
        QCOMPARE(cfg.size(), 1);
        // AudioSpecificConfig: AAC LC, 48 kHz (index 3), 2 channels.
        QCOMPARE(cfg.first().body, QByteArray::fromHex("1190"));
        const QByteArray frame = QByteArray::fromHex("21100503");
        f.audio->emitData(frame);
        QCOMPARE(lastData(f), frame);
    }

    void adtsSinkGetsHeaders()
    {
        Fixture f(this, ::aap::CODEC_AAC_LC_ADTS, true);
        QCOMPARE(setupType(f), int(::aap::CODEC_AAC_LC_ADTS));
        configureAndFocus(f);
        QVERIFY(f.hu.received(kAudioChannel, ::aap::MEDIA_CODEC_CONFIG).isEmpty());
        const QByteArray frame(100, '\x05');
        f.audio->emitData(frame);
        // 107 bytes with the header: FFF1, LC/48k/2ch, length 107, VBR.
        QCOMPARE(lastData(f), QByteArray::fromHex("fff14c800d7ffc") + frame);
    }

    void aacSinkWithoutEncoderFallsBackToPcm()
    {
        Fixture f(this, ::aap::CODEC_AAC_LC, false);
        QCOMPARE(setupType(f), int(::aap::CODEC_PCM));
        QVERIFY(f.audio->codec == AudioCodec::Pcm);
    }

    void preparedWhileTheCarDecides()
    {
        Fixture f(this, ::aap::CODEC_PCM, true);
        QCOMPARE(setupType(f), int(::aap::CODEC_PCM));
        configure(f);
        QCOMPARE(f.audio->prepares, 1);
        QCOMPARE(f.audio->rate, 48000);
        QCOMPARE(f.audio->chans, 2);
        QVERIFY(!f.audio->started);
        focus(f, ::aap::AUDIO_FOCUS_STATE_GAIN);
        QVERIFY(f.hu.runUntil([&] { return f.audio->started; }));
        QVERIFY(f.audio->preparedBeforeStart);
        QCOMPARE(f.audio->stops, 0);
    }

    void refusedFocusEndsThePreparation()
    {
        Fixture f(this, ::aap::CODEC_PCM, true);
        QCOMPARE(setupType(f), int(::aap::CODEC_PCM));
        configure(f);
        focus(f, ::aap::AUDIO_FOCUS_STATE_LOSS);
        QVERIFY(f.hu.runUntil([&] { return f.audio->stops == 1; }));
        QVERIFY(!f.audio->started);
        // Granted after all: started as usual, and not stopped twice.
        focus(f, ::aap::AUDIO_FOCUS_STATE_GAIN);
        QVERIFY(f.hu.runUntil([&] { return f.audio->started; }));
        QCOMPARE(f.audio->stops, 1);
    }

    void silenceGoesAheadOfEachStream()
    {
        Fixture f(this, ::aap::CODEC_PCM, true);
        QCOMPARE(setupType(f), int(::aap::CODEC_PCM));
        configureAndFocus(f); // max unacked 8: a third of it is 2 chunks
        const QByteArray pcm(8192, '\x01');
        f.audio->emitData(pcm);
        f.audio->emitData(pcm);
        QCOMPARE(lastData(f), pcm);
        const auto data = f.hu.received(kAudioChannel, ::aap::MEDIA_DATA);
        QCOMPARE(data.size(), 4);
        QCOMPARE(data.at(0).body.mid(8), QByteArray(8192, '\0'));
        QCOMPARE(data.at(1).body.mid(8), QByteArray(8192, '\0'));
        QCOMPARE(data.at(2).body.mid(8), pcm);
    }

    void unansweredSetupIsLogged()
    {
        Fixture f(this, ::aap::CODEC_PCM, true);
        QSignalSpy log(&f.session, &Session::logMessage);
        QCOMPARE(setupType(f), int(::aap::CODEC_PCM));
        bool seen = false;
        for (int i = 0; i < 70 && !seen; ++i) {
            QTest::qWait(100);
            for (const QList<QVariant> &args : log)
                if (args.first().toString().contains(QLatin1String("has not answered the media audio setup")))
                    seen = true;
        }
        QVERIFY(seen);
    }

private:
    struct Fixture {
        Fixture(TestSessionAudio *t, int codec, bool aac)
            : audio(new FakeAudio(aac))
            , session(&transport, config(t), new NullVideo, audio)
            , hu(&transport, t->m_cert, t->m_key)
        {
            hu.services = [codec](::aap::ServiceDiscoveryResponse &r) {
                auto *svc = r.add_services();
                svc->set_id(kAudioChannel);
                auto *sink = svc->mutable_media_sink_service();
                sink->set_codec_type(codec);
                sink->set_audio_type(::aap::AUDIO_MEDIA);
                auto *ac = sink->add_audio_configs();
                ac->set_sample_rate(48000);
                ac->set_bits_per_sample(16);
                ac->set_channels(2);
            };
            session.start();
            hu.begin(1, 6);
        }
        static Session::Config config(TestSessionAudio *t)
        {
            Session::Config c;
            c.certPath = t->m_cert;
            c.keyPath = t->m_key;
            c.bluetoothPairing = false;
            c.bluetoothAddress = QStringLiteral("DE:AD:BE:EF:00:00");
            return c;
        }
        LoopbackTransport transport;
        FakeAudio *audio; // owned by the session
        Session session;
        ScriptedHeadUnit hu;
    };

    static int setupType(Fixture &f)
    {
        if (!f.hu.runUntil([&] { return !f.hu.received(kAudioChannel, ::aap::MEDIA_SETUP).isEmpty(); }))
            return -1;
        ::aap::MediaSetup s;
        const QByteArray b = f.hu.received(kAudioChannel, ::aap::MEDIA_SETUP).first().body;
        return s.ParseFromArray(b.constData(), b.size()) ? s.type() : -1;
    }

    // The car answers the setup; the session then asks for audio focus.
    static void configure(Fixture &f)
    {
        ::aap::MediaConfig cfg;
        cfg.set_status(2);
        cfg.set_max_unacked(8);
        f.hu.send(kAudioChannel, ::aap::MEDIA_CONFIG, cfg.SerializeAsString());
        QVERIFY(f.hu.runUntil([&] { return !f.hu.received(0, ::aap::MSG_AUDIO_FOCUS_REQUEST).isEmpty(); }));
    }

    static void focus(Fixture &f, int state)
    {
        ::aap::AudioFocusNotification n;
        n.set_state(state);
        f.hu.send(0, ::aap::MSG_AUDIO_FOCUS_NOTIFICATION, n.SerializeAsString());
    }

    static void configureAndFocus(Fixture &f)
    {
        configure(f);
        focus(f, ::aap::AUDIO_FOCUS_STATE_GAIN);
        QVERIFY(f.hu.runUntil([&] { return !f.hu.received(kAudioChannel, ::aap::MEDIA_START).isEmpty(); }));
    }

    // The payload of the last MEDIA_DATA on the audio channel, timestamp cut off.
    static QByteArray lastData(Fixture &f)
    {
        f.hu.runUntil([] { return false; });
        const auto data = f.hu.received(kAudioChannel, ::aap::MEDIA_DATA);
        return data.isEmpty() ? QByteArray() : data.last().body.mid(8);
    }

    QTemporaryDir m_dir;
    QString m_cert, m_key;
};

QTEST_GUILESS_MAIN(TestSessionAudio)
#include "test_session_audio.moc"
