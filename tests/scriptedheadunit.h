// A scripted head unit for Session tests: the car's side of AAP (version
// request, TLS client, auth complete, service discovery, channel opens) over
// an in-memory transport, like tools/fake_hu.py but synchronous and in C++.
//
//   LoopbackTransport t;  Session s(&t, config, new NullVideo);
//   ScriptedHeadUnit hu(&t, cert, key);  s.start();  hu.begin(1, 6);
//   hu.runUntil([&] { return hu.channelOpened(5); });
#pragma once

#include <carfish/cryptor.h>
#include <carfish/framer.h>
#include <carfish/streams.h>
#include <carfish/transport.h>

#include "aap.pb.h"

#include <QVector>
#include <QtEndian>
#include <functional>

namespace carfish {
namespace test {

// The phone's writes are buffered for the head unit; its bytes go straight in.
class LoopbackTransport : public Transport
{
public:
    using Transport::Transport;
    void start() override { emit connected(); }
    void stop() override {}
    void write(const QByteArray &data) override { written.append(data); }
    QString describe() const override { return QStringLiteral("loopback"); }
    void deliver(const QByteArray &data) { emit dataReceived(data); }
    // The head unit closes the link.
    void hangUp() { emit disconnected(QStringLiteral("closed by the head unit")); }
    QByteArray written;
};

class NullVideo : public VideoStream
{
public:
    using VideoStream::VideoStream;
    bool start(const VideoFormat &, QString *) override { return true; }
    void stop() override {}
    void requestKeyFrame() override {}
};

class ScriptedHeadUnit
{
public:
    struct Received { quint8 channel; quint16 id; QByteArray body; };

    ScriptedHeadUnit(LoopbackTransport *t, const QString &cert, const QString &key) : m_t(t)
    {
        QString error;
        m_ok = m_tls.init(Cryptor::Role::Client, cert, key, &error);
        m_framer.setEncrypt([this](const QByteArray &in, QByteArray &out) { return m_tls.encrypt(in, out); });
        m_framer.setDecrypt([this](const QByteArray &in, QByteArray &out) { return m_tls.decrypt(in, out); });
    }
    bool ok() const { return m_ok; }

    // Services the head unit offers. A video sink on channel 1 is always there.
    std::function<void(::aap::ServiceDiscoveryResponse &)> services;

    void begin(int major, int minor)
    {
        QByteArray v(4, Qt::Uninitialized);
        qToBigEndian<quint16>(quint16(major), reinterpret_cast<uchar *>(v.data()));
        qToBigEndian<quint16>(quint16(minor), reinterpret_cast<uchar *>(v.data()) + 2);
        send(0, ::aap::MSG_VERSION_REQUEST, v);
    }

    // A head unit that skips the version request and goes straight to TLS.
    void beginWithTls() { tls(QByteArray()); }
    // A frame exactly as given: channel, flags and payload, nothing encrypted.
    void sendRawFrame(quint8 channel, quint8 flags, const QByteArray &payload)
    {
        QByteArray f;
        f.append(char(channel));
        f.append(char(flags));
        f.append(char(payload.size() >> 8));
        f.append(char(payload.size() & 0xff));
        f.append(payload);
        m_t->deliver(f);
    }

    void send(quint8 channel, quint16 id, const QByteArray &body, bool control = false)
    {
        Message m;
        m.channel = channel;
        m.control = control;
        m.encrypted = m_encrypted;
        m.payload = makePayload(id, body);
        m_t->deliver(m_framer.encode(m));
    }
    void send(quint8 channel, quint16 id, const std::string &body, bool control = false)
    {
        send(channel, id, QByteArray(body.data(), int(body.size())), control);
    }

    // Handles everything the phone wrote; false when it wrote nothing.
    bool step()
    {
        if (m_t->written.isEmpty())
            return false;
        const QByteArray data = m_t->written;
        m_t->written.clear();
        QVector<Message> msgs;
        m_framer.feed(data, [&msgs](const Message &m) { msgs.append(m); });
        for (const Message &m : msgs)
            handle(m);
        return true;
    }
    bool runUntil(const std::function<bool()> &done, int maxSteps = 50)
    {
        for (int i = 0; i < maxSteps && !done(); ++i)
            if (!step())
                break;
        return done();
    }

    bool channelOpened(quint8 channel) const { return m_opened.contains(channel); }
    // TLS is up and AUTH_COMPLETE has gone out: the phone's next message is its
    // service discovery request.
    bool encrypting() const { return m_encrypted; }
    QVector<Received> received(quint8 channel, quint16 id) const
    {
        QVector<Received> out;
        for (const Received &r : m_received)
            if (r.channel == channel && r.id == id)
                out.append(r);
        return out;
    }

private:
    void handle(const Message &m)
    {
        const QByteArray body = m.body();
        if (m.channel == 0) {
            switch (m.id()) {
            case ::aap::MSG_VERSION_RESPONSE: tls(QByteArray()); break;
            case ::aap::MSG_ENCAPSULATED_SSL: tls(body); break;
            case ::aap::MSG_SERVICE_DISCOVERY_REQUEST: {
                ::aap::ServiceDiscoveryResponse r;
                r.set_make("Test");
                r.set_model("Car");
                auto *video = r.add_services();
                video->set_id(1);
                auto *vc = video->mutable_media_sink_service()->add_video_configs();
                vc->set_resolution(::aap::RES_800x480);
                vc->set_frame_rate(::aap::FPS_30);
                if (services)
                    services(r);
                send(0, ::aap::MSG_SERVICE_DISCOVERY_RESPONSE, r.SerializeAsString());
                break;
            }
            // Anything else on the control channel (audio focus requests, ...)
            // is kept for the test to look at.
            default: m_received.append(Received{m.channel, m.id(), body}); break;
            }
            return;
        }
        if (m.control && m.id() == ::aap::MSG_CHANNEL_OPEN_REQUEST) {
            ::aap::ChannelOpenResponse r;
            r.set_status(::aap::STATUS_SUCCESS);
            m_opened.append(m.channel);
            send(m.channel, ::aap::MSG_CHANNEL_OPEN_RESPONSE, r.SerializeAsString(), true);
            return;
        }
        m_received.append(Received{m.channel, m.id(), body});
    }

    void tls(const QByteArray &in)
    {
        QByteArray out;
        QString error;
        m_tls.handshake(in, out, &error);
        if (!out.isEmpty())
            send(0, ::aap::MSG_ENCAPSULATED_SSL, out);
        if (m_tls.isEstablished() && !m_encrypted) {
            ::aap::AuthComplete auth;
            auth.set_status(0);
            send(0, ::aap::MSG_AUTH_COMPLETE, auth.SerializeAsString()); // still plain text
            m_encrypted = true;
        }
    }

    LoopbackTransport *m_t;
    Cryptor m_tls;
    Framer m_framer;
    bool m_ok = false;
    bool m_encrypted = false;
    QVector<quint8> m_opened;
    QVector<Received> m_received;
};

} // namespace test
} // namespace carfish
