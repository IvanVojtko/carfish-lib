// A scripted head unit for Session tests, in-process: a loopback Transport,
// the HU side of the handshake (version, TLS client, auth), service discovery
// from a configurable list of services, and canned answers to channel opens,
// media setup, video focus and audio focus. Everything the phone sends is
// recorded for the test to inspect. Like tools/fake_hu.py, without Python.
#pragma once

#include "aap.pb.h"

#include <carfish/cryptor.h>
#include <carfish/framer.h>
#include <carfish/session.h>
#include <carfish/streams.h>
#include <carfish/transport.h>

#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <QVector>
#include <QtEndian>

#include <functional>
#include <string>

namespace testhu {

// A throwaway self-signed certificate (both ends use it), made with the
// openssl command line tool.
struct TestCert {
    QTemporaryDir dir;
    QString cert, key;
    bool make()
    {
        // QTemporaryDir::filePath() is Qt 5.9: Sailfish has 5.6.
        cert = dir.path() + QStringLiteral("/cert.pem");
        key = dir.path() + QStringLiteral("/key.pem");
        QProcess p;
        p.setStandardOutputFile(QProcess::nullDevice());
        p.setStandardErrorFile(QProcess::nullDevice());
        p.start(QStringLiteral("openssl"),
            { QStringLiteral("req"), QStringLiteral("-x509"), QStringLiteral("-newkey"), QStringLiteral("ec"),
              QStringLiteral("-pkeyopt"), QStringLiteral("ec_paramgen_curve:prime256v1"),
              QStringLiteral("-nodes"), QStringLiteral("-days"), QStringLiteral("2"), QStringLiteral("-subj"),
              QStringLiteral("/CN=carfish-test"), QStringLiteral("-keyout"), key, QStringLiteral("-out"), cert });
        const int rc = (p.waitForFinished(30000) && p.exitStatus() == QProcess::NormalExit) ? p.exitCode() : -1;
        return rc == 0;
    }
};

// Phone <-> head unit byte pipe. Writes are delivered from the event loop, so
// neither side re-enters the other.
class LoopTransport : public carfish::Transport
{
public:
    using Transport::Transport;
    std::function<void(const QByteArray &)> toHeadUnit;

    void start() override { QTimer::singleShot(0, this, [this] { emit connected(); }); }
    void stop() override {}
    void write(const QByteArray &data) override
    {
        QTimer::singleShot(0, this, [this, data] { if (toHeadUnit) toHeadUnit(data); });
    }
    QString describe() const override { return QStringLiteral("loopback"); }
    void fromHeadUnit(const QByteArray &data)
    {
        QTimer::singleShot(0, this, [this, data] { emit dataReceived(data); });
    }
};

// A video stream that only records start/stop.
class NullVideo : public carfish::VideoStream
{
public:
    using VideoStream::VideoStream;
    int starts = 0;
    bool start(const carfish::VideoFormat &, QString *) override { ++starts; return true; }
    void stop() override {}
    void requestKeyFrame() override {}
};

// An audio stream the test drives: push() emits PCM.
class TestAudio : public carfish::AudioStream
{
public:
    using AudioStream::AudioStream;
    bool running = false;
    int starts = 0, stops = 0, rate = 0, channels = 0;
    bool failStart = false;
    double gain = 1.0; // setGain(), for encoded audio
    bool setCodec(carfish::AudioCodec) override { return true; }
    void setGain(double g) override { gain = g; }
    bool start(int r, int c, QString *) override
    {
        if (failStart)
            return false;
        running = true;
        ++starts;
        rate = r;
        channels = c;
        return true;
    }
    void stop() override
    {
        if (running)
            ++stops;
        running = false;
    }
    // ms of a loud square wave (or silence), S16LE.
    void push(int ms, bool loud)
    {
        const int frames = rate * ms / 1000;
        QByteArray data(frames * channels * 2, '\0');
        if (loud)
            for (int i = 0; i < frames * channels; ++i)
                qToLittleEndian<qint16>((i / 8) % 2 ? 6000 : -6000, reinterpret_cast<uchar *>(data.data()) + 2 * i);
        emit pcm(data, 0);
    }
};

struct Rx {
    quint8 channel;
    quint16 id;
    QByteArray body;
};

class HeadUnit : public QObject
{
public:
    enum Channel : quint8 { Video = 1, Media = 2, Guidance = 3 };

    // What the car offers.
    bool mediaSink = true;
    bool guidanceSink = true;
    quint16 major = 1, minor = 7;
    int maxUnacked = 4;
    bool autoAck = true;
    int refuseChannel = -1;  // answer opening this channel with an error
    int silentChannel = -1;  // never answer MEDIA_SETUP on this one
    bool focusFirst = false; // give GAIN unasked, before any channel is set up
    int mediaCodec = aap::CODEC_PCM;
    // AudioFocusRequestType -> AudioFocusState to answer with, or -1 for no answer.
    std::function<int(int)> focusAnswer = [](int request) {
        switch (request) {
        case aap::AUDIO_FOCUS_GAIN: return int(aap::AUDIO_FOCUS_STATE_GAIN);
        case aap::AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK: return int(aap::AUDIO_FOCUS_STATE_GAIN_TRANSIENT);
        case aap::AUDIO_FOCUS_RELEASE: return int(aap::AUDIO_FOCUS_STATE_LOSS);
        default: return int(aap::AUDIO_FOCUS_STATE_GAIN_TRANSIENT);
        }
    };

    QVector<Rx> received;
    bool established = false;

    bool init(LoopTransport *t, const TestCert &cert)
    {
        m_t = t;
        QString error;
        if (!m_tls.init(carfish::Cryptor::Role::Client, cert.cert, cert.key, &error))
            return false;
        m_framer.setEncrypt([this](const QByteArray &in, QByteArray &out) { return m_tls.encrypt(in, out); });
        m_framer.setDecrypt([this](const QByteArray &in, QByteArray &out) { return m_tls.decrypt(in, out); });
        t->toHeadUnit = [this](const QByteArray &d) { m_framer.feed(d, [this](const carfish::Message &m) { onMessage(m); }); };
        QObject::connect(t, &carfish::Transport::connected, this, [this] {
            QByteArray v(4, '\0');
            qToBigEndian<quint16>(major, reinterpret_cast<uchar *>(v.data()));
            qToBigEndian<quint16>(minor, reinterpret_cast<uchar *>(v.data()) + 2);
            send(0, aap::MSG_VERSION_REQUEST, v, false, false);
        });
        return true;
    }

    void send(quint8 channel, quint16 id, const QByteArray &body, bool control = false, bool encrypted = true)
    {
        carfish::Message m;
        m.channel = channel;
        m.control = control;
        m.encrypted = encrypted && m_encrypt;
        m.payload = carfish::makePayload(id, body);
        m_t->fromHeadUnit(m_framer.encode(m));
    }
    void send(quint8 channel, quint16 id, const std::string &body, bool control = false)
    {
        send(channel, id, QByteArray(body.data(), int(body.size())), control);
    }

    void sendFocus(int state, bool unsolicited)
    {
        aap::AudioFocusNotification n;
        n.set_state(state);
        n.set_unsolicited(unsolicited);
        send(0, aap::MSG_AUDIO_FOCUS_NOTIFICATION, n.SerializeAsString());
    }

    // --- inspection
    int count(quint8 channel, quint16 id) const
    {
        int n = 0;
        for (const Rx &r : received)
            n += r.channel == channel && r.id == id;
        return n;
    }
    QVector<int> focusRequests() const
    {
        QVector<int> out;
        for (const Rx &r : received)
            if (r.channel == 0 && r.id == aap::MSG_AUDIO_FOCUS_REQUEST) {
                aap::AudioFocusRequest req;
                req.ParseFromArray(r.body.constData(), r.body.size());
                out << req.request();
            }
        return out;
    }
    // Bytes of PCM (timestamps stripped) the phone sent on a channel.
    int pcmBytes(quint8 channel) const
    {
        int n = 0;
        for (const Rx &r : received)
            if (r.channel == channel && r.id == aap::MEDIA_DATA)
                n += r.body.size() - 8;
        return n;
    }
    // The loudest sample of a MEDIA_DATA message with PCM.
    static int peak(const QByteArray &data)
    {
        int max = 0;
        for (int o = 8; o + 1 < data.size(); o += 2)
            max = qMax(max, qAbs(int(qFromLittleEndian<qint16>(reinterpret_cast<const uchar *>(data.constData()) + o))));
        return max;
    }
    // Index in received of the last message matching, or -1.
    int lastIndex(quint8 channel, quint16 id) const
    {
        for (int i = received.size() - 1; i >= 0; --i)
            if (received[i].channel == channel && received[i].id == id)
                return i;
        return -1;
    }
    int firstIndex(quint8 channel, quint16 id, int from = 0) const
    {
        for (int i = from; i < received.size(); ++i)
            if (received[i].channel == channel && received[i].id == id)
                return i;
        return -1;
    }

private:
    QByteArray discovery() const
    {
        aap::ServiceDiscoveryResponse r;
        r.set_make("Test");
        r.set_model("Car");
        r.set_head_unit_make("carfish");
        r.set_head_unit_model("headunit.h");
        aap::Service *v = r.add_services();
        v->set_id(Video);
        v->mutable_media_sink_service()->set_codec_type(aap::CODEC_H264_BP);
        aap::VideoConfig *vc = v->mutable_media_sink_service()->add_video_configs();
        vc->set_resolution(aap::RES_800x480);
        vc->set_frame_rate(aap::FPS_30);
        vc->set_density(160);
        if (mediaSink) {
            aap::Service *s = r.add_services();
            s->set_id(Media);
            s->mutable_media_sink_service()->set_codec_type(mediaCodec);
            s->mutable_media_sink_service()->set_audio_type(aap::AUDIO_MEDIA);
            aap::AudioConfig *ac = s->mutable_media_sink_service()->add_audio_configs();
            ac->set_sample_rate(48000);
            ac->set_bits_per_sample(16);
            ac->set_channels(2);
        }
        if (guidanceSink) {
            aap::Service *s = r.add_services();
            s->set_id(Guidance);
            s->mutable_media_sink_service()->set_codec_type(aap::CODEC_PCM);
            s->mutable_media_sink_service()->set_audio_type(aap::AUDIO_GUIDANCE);
            aap::AudioConfig *ac = s->mutable_media_sink_service()->add_audio_configs();
            ac->set_sample_rate(16000);
            ac->set_bits_per_sample(16);
            ac->set_channels(1);
        }
        const std::string out = r.SerializeAsString();
        return QByteArray(out.data(), int(out.size()));
    }

    void tlsStep(const QByteArray &in)
    {
        QByteArray out;
        QString error;
        m_tls.handshake(in, out, &error);
        if (!out.isEmpty())
            send(0, aap::MSG_ENCAPSULATED_SSL, out, false, false);
        if (m_tls.isEstablished() && !m_encrypt) {
            aap::AuthComplete auth;
            auth.set_status(aap::STATUS_SUCCESS);
            send(0, aap::MSG_AUTH_COMPLETE, auth.SerializeAsString());
            m_encrypt = true;
        }
    }

    void onMessage(const carfish::Message &m)
    {
        const QByteArray body = m.body();
        received.append({ m.channel, m.id(), body });
        if (m.channel == 0) {
            switch (m.id()) {
            case aap::MSG_VERSION_RESPONSE: tlsStep(QByteArray()); break;
            case aap::MSG_ENCAPSULATED_SSL: tlsStep(body); break;
            case aap::MSG_SERVICE_DISCOVERY_REQUEST:
                established = true;
                send(0, aap::MSG_SERVICE_DISCOVERY_RESPONSE, discovery());
                if (focusFirst)
                    sendFocus(aap::AUDIO_FOCUS_STATE_GAIN, true);
                break;
            case aap::MSG_AUDIO_FOCUS_REQUEST: {
                aap::AudioFocusRequest req;
                req.ParseFromArray(body.constData(), body.size());
                const int state = focusAnswer(req.request());
                if (state >= 0)
                    sendFocus(state, false);
                break;
            }
            case aap::MSG_BYEBYE_REQUEST:
                send(0, aap::MSG_BYEBYE_RESPONSE, QByteArray());
                break;
            default: break;
            }
            return;
        }
        if (m.id() == aap::MSG_CHANNEL_OPEN_REQUEST && m.control) {
            aap::ChannelOpenResponse resp;
            resp.set_status(m.channel == refuseChannel ? decltype(resp.status())(-1) : aap::STATUS_SUCCESS);
            send(m.channel, aap::MSG_CHANNEL_OPEN_RESPONSE, resp.SerializeAsString(), true);
            return;
        }
        if (m.channel != Video && m.channel != Media && m.channel != Guidance)
            return;
        switch (m.id()) {
        case aap::MEDIA_SETUP: {
            if (m.channel == silentChannel)
                break;
            aap::MediaConfig cfg;
            cfg.set_status(0);
            cfg.set_max_unacked(uint32_t(maxUnacked));
            cfg.add_configuration_indices(0);
            send(m.channel, aap::MEDIA_CONFIG, cfg.SerializeAsString());
            break;
        }
        case aap::MEDIA_VIDEO_FOCUS_REQUEST: {
            aap::VideoFocusNotification n;
            n.set_mode(aap::FOCUS_PROJECTED);
            n.set_unsolicited(false);
            send(m.channel, aap::MEDIA_VIDEO_FOCUS_NOTIFICATION, n.SerializeAsString());
            break;
        }
        case aap::MEDIA_START: {
            aap::MediaStart st;
            st.ParseFromArray(body.constData(), body.size());
            m_sessionIds[m.channel] = int(st.session_id());
            break;
        }
        case aap::MEDIA_DATA:
            if (autoAck && m.channel != Video) {
                aap::MediaAck ack;
                ack.set_session_id(m_sessionIds.value(m.channel));
                ack.set_ack(1);
                send(m.channel, aap::MEDIA_ACK, ack.SerializeAsString());
            }
            break;
        default: break;
        }
    }

    LoopTransport *m_t = nullptr;
    carfish::Framer m_framer;
    carfish::Cryptor m_tls;
    bool m_encrypt = false;
    QHash<quint8, int> m_sessionIds;
};

} // namespace testhu
