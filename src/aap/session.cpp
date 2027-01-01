#include "carfish/session.h"

#include "aap.pb.h"
#include "carfish/bluetooth.h"
#include "carfish/bluetoothpairer.h"
#include "carfish/transport.h"

#include <QDateTime>
#include <QBuffer>
#include <QFile>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPair>
#include <QtMath>
#include <QSet>
#include <QStringList>

#include <QLoggingCategory>
#include <QtEndian>

#include <cmath>
#include <time.h>

Q_LOGGING_CATEGORY(lcAap, "aap.session")

namespace carfish {

// The generated protobuf messages and enums (proto/aap.proto).
using namespace ::aap;

// The phone answers any head unit with protocol 1.7.
static constexpr quint16 kVersionMajor = 1;
static constexpr quint16 kVersionMinor = 7;

// Navigation voice gate (Autosail's AudioOut): a prompt ends after 3 s without
// a sample above +-8; up to 1 s is held while the car decides on focus; a
// started stream gets a 200 ms lead before data flows; beyond the head unit's
// unacked window a few more chunks may be in flight.
static constexpr int kGuidanceSilenceMs = 3000;
static constexpr int kGuidanceMaxQueuedMs = 1000;
static constexpr int kGuidancePrimeMs = 200;
static constexpr int kGuidanceSlack = 4;
// The music comes back this long after the voice's last sound: not between two
// sentences, but well before the prompt is over for the car (3 s).
static constexpr int kDuckHoldMs = 1000;
// A focus request the car hasn't answered by then gets no answer any more.
static constexpr int kFocusAnswerMs = 2000;

static quint64 monotonicUs()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return quint64(ts.tv_sec) * 1000000u + quint64(ts.tv_nsec) / 1000u;
}

// --- media audio codecs ------------------------------------------------------

static QString audioTypeName(int type)
{
    switch (type) {
    case AUDIO_GUIDANCE: return QStringLiteral("guidance");
    case AUDIO_SYSTEM: return QStringLiteral("system sounds");
    case AUDIO_MEDIA: return QStringLiteral("media");
    case AUDIO_TELEPHONY: return QStringLiteral("telephony");
    default: return QStringLiteral("type %1").arg(type);
    }
}

static QString codecName(int codec)
{
    switch (codec) {
    case CODEC_PCM: return QStringLiteral("PCM");
    case CODEC_AAC_LC: return QStringLiteral("AAC-LC");
    case CODEC_AAC_LC_ADTS: return QStringLiteral("AAC-LC (ADTS)");
    case CODEC_H264_BP: return QStringLiteral("H.264");
    case CODEC_VP9: return QStringLiteral("VP9");
    case CODEC_AV1: return QStringLiteral("AV1");
    case CODEC_H265: return QStringLiteral("H.265");
    default: return QStringLiteral("codec %1").arg(codec);
    }
}

static bool isAac(int codec)
{
    return codec == CODEC_AAC_LC || codec == CODEC_AAC_LC_ADTS;
}

// MPEG-4 sampling frequency index (ISO 14496-3), -1 if not a standard rate.
static int aacFrequencyIndex(int rate)
{
    static const int kRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                 22050, 16000, 12000, 11025, 8000, 7350};
    for (int i = 0; i < int(sizeof kRates / sizeof kRates[0]); ++i)
        if (kRates[i] == rate)
            return i;
    return -1;
}

// AudioSpecificConfig for AAC-LC: what a decoder needs before raw frames.
static QByteArray aacAudioSpecificConfig(int rate, int channels)
{
    const int fi = qMax(0, aacFrequencyIndex(rate));
    QByteArray c(2, Qt::Uninitialized);
    c[0] = char((2 << 3) | (fi >> 1));                   // object type 2 = AAC LC
    c[1] = char(((fi & 1) << 7) | ((channels & 0xf) << 3)); // 960/core/extension flags 0
    return c;
}

// A 7-byte ADTS header (no CRC) for one raw AAC-LC frame of `size` bytes.
static QByteArray aacAdtsHeader(int rate, int channels, int size)
{
    const int fi = qMax(0, aacFrequencyIndex(rate));
    const int len = size + 7;
    QByteArray h(7, Qt::Uninitialized);
    h[0] = char(0xff);
    h[1] = char(0xf1);                                    // MPEG-4, layer 0, no CRC
    h[2] = char((1 << 6) | (fi << 2) | ((channels >> 2) & 1)); // profile 1 = LC
    h[3] = char(((channels & 3) << 6) | ((len >> 11) & 3));
    h[4] = char((len >> 3) & 0xff);
    h[5] = char(((len & 7) << 5) | 0x1f);                 // buffer fullness 0x7ff (VBR)
    h[6] = char(0xfc);
    return h;
}

// The configured icon as a size x size PNG, for the service discovery request.
// `depth` (a reduced-colour format such as ARGB6666) quantizes the pixels first
// so the PNG compresses smaller; Format_ARGB32 keeps full colour.
QByteArray Session::iconPng(int size, QImage::Format depth) const
{
    QImage img = m_config.icon;
    if (img.isNull()) {
        // No icon configured: a plain blue disc.
        img = QImage(size, size, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::transparent);
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0x1e, 0x88, 0xe5));
        p.drawEllipse(QRectF(0, 0, size, size));
    }
    img = img.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    if (depth != QImage::Format_ARGB32)
        img = img.convertToFormat(depth).convertToFormat(QImage::Format_ARGB32);
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return png;
}

// "Manufacturer Model" like Gearhead's Build.MANUFACTURER + MODEL, from
// /etc/hw-release (NAME="Jolla Jolla Phone" -> "Jolla Phone").
static QString phoneModel(const QString &fallback)
{
    QFile f(QStringLiteral("/etc/hw-release"));
    if (f.open(QIODevice::ReadOnly)) {
        while (!f.atEnd()) {
            const QString line = QString::fromUtf8(f.readLine()).trimmed();
            if (!line.startsWith(QLatin1String("NAME=")))
                continue;
            QString name = line.mid(5);
            name.remove(QLatin1Char('"'));
            QStringList words = name.split(QLatin1Char(' '), QString::SkipEmptyParts);
            if (words.size() > 1 && words[0].compare(words[1], Qt::CaseInsensitive) == 0)
                words.removeFirst();
            if (!words.isEmpty())
                return words.join(QLatin1Char(' '));
        }
    }
    return fallback;
}

static QSize resolutionSize(int res)
{
    switch (res) {
    case RES_800x480: return QSize(800, 480);
    case RES_1280x720: return QSize(1280, 720);
    case RES_1920x1080: return QSize(1920, 1080);
    case RES_2560x1440: return QSize(2560, 1440);
    case RES_3840x2160: return QSize(3840, 2160);
    case RES_720x1280: return QSize(720, 1280);
    case RES_1080x1920: return QSize(1080, 1920);
    case RES_1440x2560: return QSize(1440, 2560);
    case RES_2160x3840: return QSize(2160, 3840);
    default: return QSize();
    }
}

// Two opposite sides of a total-pixel span, each at least 0, leaving at least
// one pixel between them. The sides are uint32 on the wire, and a C head unit's
// -1 for "unset" arrives as 4294967295, so never trust them unclamped.
static QPair<int, int> clampSides(int total, quint32 a, quint32 b)
{
    const quint32 room = quint32(qMax(0, total - 1));
    const quint32 first = qMin(a, room);
    return qMakePair(int(first), int(qMin(b, room - first)));
}

// Where the UI goes in a frame of the given size (port of F-Auto's
// ProjectionLayout). The head unit shows the frame minus its margins
// (contentRect, which its touch panel covers), and inside that it may draw over
// some strips itself: its own status bar, a rounded corner (contentInsets).
// Explicit per-side ui_config margins replace width/height_margin split evenly
// around a centred rect: head units keep sending both for older phones, so
// adding them would count the margins twice. The stable insets stand in when a
// head unit sends only those.
static void layoutFrame(const QSize &size, quint32 widthMargin, quint32 heightMargin,
                        const UiConfig *ui, QRect *contentRect, QMargins *contentInsets)
{
    QPair<int, int> h, v;
    if (ui && ui->has_margins()) {
        h = clampSides(size.width(), ui->margins().left(), ui->margins().right());
        v = clampSides(size.height(), ui->margins().top(), ui->margins().bottom());
    } else {
        // Split like Android's Rect(w/2, (h+1)/2, ...).
        const int wm = int(qMin(widthMargin, quint32(qMax(0, size.width() - 1))));
        const int hm = int(qMin(heightMargin, quint32(qMax(0, size.height() - 1))));
        h = qMakePair(wm / 2, wm - wm / 2);
        v = qMakePair((hm + 1) / 2, hm - (hm + 1) / 2);
    }
    *contentRect = QRect(h.first, v.first, size.width() - h.first - h.second,
                         size.height() - v.first - v.second);

    const Insets *in = nullptr;
    if (ui && ui->has_content_insets())
        in = &ui->content_insets();
    else if (ui && ui->has_stable_content_insets())
        in = &ui->stable_content_insets();
    if (!in) {
        *contentInsets = QMargins();
        return;
    }
    const QPair<int, int> ih = clampSides(contentRect->width(), in->left(), in->right());
    const QPair<int, int> iv = clampSides(contentRect->height(), in->top(), in->bottom());
    *contentInsets = QMargins(ih.first, iv.first, ih.second, iv.second);
}

// The raw ui_config for the log, so a report from an unknown head unit shows
// what it asked for. Empty when it sent none.
static QString describeUiConfig(const UiConfig &ui)
{
    const auto sides = [](const Insets &i) {
        return QStringLiteral("l%1 t%2 r%3 b%4").arg(i.left()).arg(i.top()).arg(i.right()).arg(i.bottom());
    };
    QString s;
    if (ui.has_margins())
        s += QStringLiteral(" margins ") + sides(ui.margins());
    if (ui.has_content_insets())
        s += QStringLiteral(" insets ") + sides(ui.content_insets());
    if (ui.has_stable_content_insets())
        s += QStringLiteral(" stable insets ") + sides(ui.stable_content_insets());
    return s;
}

template <typename T>
static bool parse(T &msg, const QByteArray &body)
{
    return msg.ParseFromArray(body.constData(), body.size());
}

Session::Session(Transport *transport, const Config &config, VideoStream *video, AudioStream *audio,
                 QObject *parent)
    : QObject(parent)
    , m_transport(transport)
    , m_config(config)
    , m_video(video)
    , m_audio(audio)
{
    m_video->setParent(this);
    if (m_audio)
        m_audio->setParent(this);
    m_framer.setEncrypt([this](const QByteArray &in, QByteArray &out) { return m_cryptor.encrypt(in, out); });
    m_framer.setDecrypt([this](const QByteArray &in, QByteArray &out) { return m_cryptor.decrypt(in, out); });

    connect(m_transport, &Transport::dataReceived, this, &Session::onData);
    connect(m_transport, &Transport::connected, this, [this] {
        log(tr("transport connected, waiting for head unit's first AAP message"));
        emit stateChanged(tr("Connected, waiting for head unit"));
        m_firstMessage.start();
    });
    // The head unit always opens with a version request. One that sends
    // nothing (a Honda after it DISABLEd the USB link) would otherwise leave
    // the session waiting forever; F-Auto gives up after the same 15 s.
    m_firstMessage.setSingleShot(true);
    m_firstMessage.setInterval(15000);
    connect(&m_firstMessage, &QTimer::timeout, this, [this] {
        if (m_phase == Phase::WaitVersion)
            fail(tr("head unit sent nothing within 15 s of connecting"));
    });
    // Nor may it go quiet half way: a Honda stopped after its TLS ClientHello
    // and the session sat there for over a minute until the user restarted it.
    m_handshakeStall.setSingleShot(true);
    connect(&m_handshakeStall, &QTimer::timeout, this, [this] {
        QString step;
        switch (m_phase) {
        case Phase::WaitVersion: step = tr("the version exchange"); break;
        case Phase::Handshake: step = tr("the TLS handshake"); break;
        case Phase::WaitAuth: step = tr("authentication"); break;
        case Phase::Discovery: step = tr("service discovery"); break;
        case Phase::Running:
        case Phase::Closed: return;
        }
        fail(tr("head unit went quiet during %1 (nothing for %2 s)")
                 .arg(step).arg(m_config.handshakeTimeoutMs / 1000.0, 0, 'g', 3));
    });
    m_micLimit.setSingleShot(true);
    connect(&m_micLimit, &QTimer::timeout, this, [this] {
        if (!m_micOn || m_phase != Phase::Running)
            return;
        log(tr("microphone open for %1 s: closing it").arg(m_config.microphoneMaxMs / 1000));
        requestMicrophone(false);
        emit voiceRequested(false);
    });
    connect(m_transport, &Transport::disconnected, this, [this](const QString &reason) {
        m_peerHungUp = true;
        fail(tr("transport closed: %1").arg(reason));
    });

    connect(m_video, &VideoStream::codecConfig, this, &Session::sendVideoConfig);
    connect(m_video, &VideoStream::frame, this, &Session::sendVideoFrame);
    connect(m_video, &VideoStream::log, this, &Session::log);
    if (m_audio) {
        connect(m_audio, &AudioStream::pcm, this, &Session::sendAudio);
        connect(m_audio, &AudioStream::log, this, &Session::log);
    }

    m_navFlush.setSingleShot(true);
    connect(&m_navFlush, &QTimer::timeout, this, &Session::flushNavGuidance);

    m_guidanceSilence.setSingleShot(true);
    m_guidanceSilence.setInterval(kGuidanceSilenceMs);
    connect(&m_guidanceSilence, &QTimer::timeout, this, &Session::endGuidancePrompt);
    m_guidancePrime.setSingleShot(true);
    m_guidancePrime.setInterval(kGuidancePrimeMs);
    connect(&m_guidancePrime, &QTimer::timeout, this, [this] {
        m_guidancePriming = false; // all of a chime shorter than the lead
        pumpGuidance();
    });
    m_duckHold.setSingleShot(true);
    m_duckHold.setInterval(kDuckHoldMs);
    connect(&m_duckHold, &QTimer::timeout, this, &Session::updateDucking);

    connect(m_transport, &Transport::note, this, &Session::log);
    m_stats.setInterval(10000);
    connect(&m_stats, &QTimer::timeout, this, &Session::logStats);
}

void Session::logStats()
{
    if (m_phase != Phase::Running) {
        m_stats.stop();
        return;
    }
    auto media = [this](int channel, const QString &name) -> QString {
        if (channel < 0 || !m_channels.contains(quint8(channel)))
            return QString();
        ChannelInfo &ch = m_channels[quint8(channel)];
        QString s = QStringLiteral(", %1 %2 sent/%3 acked").arg(name).arg(ch.txFrames).arg(ch.acks);
        if (ch.drops)
            s += QStringLiteral("/%1 dropped").arg(ch.drops);
        const bool video = channel == m_videoChannel;
        s += QStringLiteral(" (%1/%2 waiting%3)").arg(ch.unacked).arg(ch.maxUnacked)
                 .arg(!ch.started ? QStringLiteral(", stopped")
                      : (video && !ch.focused) ? QStringLiteral(", not shown") : QString());
        if (video) {
            // How fast the car takes our frames: what decides the frame rate
            // it gets when it takes only a few at a time.
            if (m_videoAckCount)
                s += QStringLiteral(", acked in %1 ms avg/%2 max")
                         .arg(m_videoAckSumMs / m_videoAckCount).arg(m_videoAckMaxMs);
            if (m_videoKeyMaxBytes)
                s += QStringLiteral(", key frames up to %1 KB").arg((m_videoKeyMaxBytes + 1023) / 1024);
            if (m_videoQueued)
                s += QStringLiteral(", %1 waited for room").arg(m_videoQueued);
            m_videoAckSumMs = m_videoAckMaxMs = 0;
            m_videoAckCount = m_videoKeyMaxBytes = m_videoQueued = 0;
        }
        ch.txFrames = ch.acks = ch.drops = 0;
        return s;
    };
    QString line = QStringLiteral("stats: rx %1 msgs (last %2 s ago)")
                       .arg(m_rxMsgs).arg(m_lastRxMs ? (qint64(monotonicUs() / 1000) - m_lastRxMs) / 1000.0 : -1.0, 0, 'f', 1);
    line += media(m_videoChannel, QStringLiteral("video"));
    line += media(m_mediaAudioChannel, QStringLiteral("audio"));
    line += media(m_guidanceChannel, QStringLiteral("voice"));
    const QString t = m_transport->takeStats();
    if (!t.isEmpty())
        line += QStringLiteral(", ") + t;
    m_rxMsgs = 0;
    log(line);
}

void Session::trace(bool tx, quint8 channel, quint16 id, int size)
{
    // Skip the media stream itself (frames, acks) and pings.
    if (channel != 0 && (id == MEDIA_DATA || id == MEDIA_ACK))
        return;
    if (channel == 0 && (id == MSG_PING_REQUEST || id == MSG_PING_RESPONSE))
        return;
    if (m_trace.size() >= 12)
        m_trace.removeFirst();
    m_trace.append({ qint64(monotonicUs() / 1000), channel, id, size, tx });
}

void Session::noteUnhandled(const char *what, quint8 channel, quint16 id, int size)
{
    const quint32 key = (quint32(channel) << 16) | id;
    if (m_unhandledSeen.contains(key))
        return;
    m_unhandledSeen.insert(key);
    log(tr("unhandled %1 message 0x%2 on channel %3 (%4 B)")
            .arg(QString::fromLatin1(what)).arg(id, 0, 16).arg(channel).arg(size));
}

Session::~Session()
{
    stopMedia();
}

void Session::stopMedia()
{
    stopVideo();
    if (m_audio)
        m_audio->stop();
    if (m_guidance)
        m_guidance->stop();
    m_guidanceSilence.stop();
    m_guidancePrime.stop();
    m_duckHold.stop();
    m_guidancePlaying = false;
    clearGuidanceQueue();
    endMicrophone();
}

void Session::setGuidanceStream(AudioStream *guidance)
{
    if (guidance == m_guidance)
        return;
    delete m_guidance;
    m_guidance = guidance;
    if (!m_guidance)
        return;
    m_guidance->setParent(this);
    connect(m_guidance, &AudioStream::pcm, this, &Session::sendGuidance);
    connect(m_guidance, &AudioStream::log, this, &Session::log);
}

void Session::start()
{
    QString error;
    if (!m_cryptor.init(Cryptor::Role::Server, m_config.certPath, m_config.keyPath, &error)) {
        fail(error);
        return;
    }
    m_transport->start();
}

void Session::shutdown()
{
    if (m_phase == Phase::Running) {
        // Hand the car its sound back before leaving (Android Auto does).
        if (m_focusRequested)
            requestAudioFocus(AUDIO_FOCUS_RELEASE);
        ByeByeRequest bye;
        bye.set_reason(1); // USER_SELECTION
        send(0, MSG_BYEBYE_REQUEST, bye.SerializeAsString());
    }
    stopMedia();
    m_phase = Phase::Closed;
}

void Session::log(const QString &line)
{
    qCInfo(lcAap).noquote() << line;
    emit logMessage(line);
}

void Session::fail(const QString &reason)
{
    // Ending the session stops the streams, which says MEDIA_STOP to the head
    // unit. When that can't be sent either (TLS broken by an undecryptable
    // frame), send() fails in turn: without this the two called each other
    // until the stack ran out.
    if (m_phase == Phase::Closed || m_failing)
        return;
    m_failing = true;
    log(QStringLiteral("session failed: ") + reason);
    if (m_phase == Phase::Running && !m_trace.isEmpty()) {
        const qint64 now = qint64(monotonicUs() / 1000);
        QStringList parts;
        for (const Trace &t : m_trace)
            parts << QStringLiteral("%1 ch%2 0x%3 %4B -%5s").arg(t.tx ? QStringLiteral("tx") : QStringLiteral("rx"))
                         .arg(t.channel).arg(t.id, 0, 16).arg(t.size).arg((now - t.ms) / 1000.0, 0, 'f', 1);
        log(QStringLiteral("last messages: ") + parts.join(QStringLiteral(", ")));
    }
    // Autosail's refusal rule (aap/Session.cpp): an error AUTH_COMPLETE, or the
    // head unit hanging up mid-handshake once TLS bytes went back and forth.
    // Only a hang-up counts, or a TLS alert that names the certificate: a
    // handshake we give up on ourselves (a Honda that goes quiet half way with
    // a certificate it accepts a minute later) says nothing about it.
    const bool hungUp = m_peerHungUp && m_phase == Phase::Handshake && m_tlsStarted;
    const bool certRefused = m_authRefused || m_certAlert || hungUp;
    stopMedia();
    m_phase = Phase::Closed;
    m_failing = false;
    if (certRefused) {
        log(hungUp && !m_authRefused && !m_certAlert
                ? tr("the head unit hung up during the TLS handshake: it most likely refused the phone certificate")
                : tr("the head unit refused the phone certificate"));
        emit certificateRefused();
    }
    emit finished(reason);
}

// ------------------------------------------------------------------ sending

void Session::send(quint8 channel, quint16 id, const QByteArray &body, bool control)
{
    Message m;
    m.channel = channel;
    m.control = control;
    m.encrypted = m_encrypt;
    m.payload = makePayload(id, body);
    trace(true, channel, id, body.size());
    const QVector<QByteArray> frames = m_framer.encodeFrames(m);
    if (frames.isEmpty()) {
        fail(QStringLiteral("cannot encode message %1 on channel %2").arg(id).arg(channel));
        return;
    }
    // One transport write per frame: over USB that is one bulk transfer each,
    // as with the official phone (Mobis head units need it).
    for (const QByteArray &f : frames)
        m_transport->write(f);
}

void Session::send(quint8 channel, quint16 id, const std::string &body, bool control)
{
    send(channel, id, QByteArray(body.data(), int(body.size())), control);
}

void Session::sendMedia(quint8 channel, quint16 id, quint64 timestampUs, const QByteArray &payload, bool withTimestamp)
{
    QByteArray body;
    body.reserve(payload.size() + 8);
    if (withTimestamp) {
        char ts[8];
        qToBigEndian<quint64>(timestampUs, reinterpret_cast<uchar *>(ts));
        body.append(ts, 8);
    }
    body.append(payload);
    send(channel, id, body);
}

// ---------------------------------------------------------------- receiving

// What kind of TLS record an encrypted frame starts with (the record header
// is not encrypted).
static QString tlsRecordName(const QByteArray &head)
{
    if (head.size() < 5 || uchar(head[1]) != 3)
        return QStringLiteral("not a TLS record");
    switch (uchar(head[0])) {
    case 0x14: return QStringLiteral("TLS change-cipher-spec");
    case 0x15: return QStringLiteral("TLS alert");
    case 0x16: return QStringLiteral("TLS handshake");
    case 0x17: return QStringLiteral("TLS application data");
    default: return QStringLiteral("not a TLS record");
    }
}

void Session::onData(const QByteArray &data)
{
    m_firstMessage.stop();
    // Durable raw-transport trace, but only until the session is running: once
    // projecting this floods the log with every encrypted frame. During the
    // handshake it distinguishes "head unit silent" from "unparseable bytes".
    if (m_phase != Phase::Running)
        log(tr("transport rx %1 B: %2").arg(data.size())
                .arg(QString::fromLatin1(data.left(16).toHex())));
    if (!m_framer.feed(data, [this](const Message &m) { onMessage(m); })) {
        // The only way feed() fails: an encrypted frame that doesn't decrypt.
        // Say which and why, a head unit closing TLS on purpose is a different
        // problem from a record that got lost or damaged on the way.
        const Framer::BadFrame &f = m_framer.badFrame();
        fail(tr("can't decrypt a message from the head unit (channel %1, %2 B, %3 %4): %5")
                 .arg(f.channel).arg(f.size).arg(tlsRecordName(f.head), QString::fromLatin1(f.head.toHex()),
                                                 m_cryptor.lastError()));
    }
    // Any message keeps the handshake alive; once the channels are open the
    // head unit may be silent for as long as it likes.
    if (m_phase == Phase::Running || m_phase == Phase::Closed || m_config.handshakeTimeoutMs <= 0)
        m_handshakeStall.stop();
    else
        m_handshakeStall.start(m_config.handshakeTimeoutMs);
}

void Session::onMessage(const Message &msg)
{
    if (m_phase == Phase::Closed)
        return;
    ++m_rxMsgs;
    ++m_rxSinceAudioAck;
    m_lastRxMs = qint64(monotonicUs() / 1000);
    trace(false, msg.channel, msg.id(), msg.body().size());
    if (msg.channel == 0) {
        onControl(msg);
        return;
    }
    auto it = m_channels.find(msg.channel);
    if (it == m_channels.end()) {
        log(tr("rx id %1 on unopened channel %2 (%3 B)").arg(msg.id()).arg(msg.channel).arg(msg.body().size()));
        return;
    }
    onChannel(it.value(), msg.channel, msg);
}

// Whether a failed TLS handshake ended on the peer's alert about our
// certificate (OpenSSL: "sslv3 alert bad certificate", "tlsv1 alert unknown
// ca", ... certificate expired / revoked / unknown / unsupported, "tlsv1 alert
// access denied"). Other alerts, e.g. handshake failure, are about the
// handshake, not the identity.
static bool isCertificateAlert(const QString &error)
{
    if (!error.contains(QLatin1String(" alert ")))
        return false;
    return error.contains(QLatin1String("certificate")) || error.contains(QLatin1String("unknown ca"))
        || error.contains(QLatin1String("access denied"));
}

void Session::onControl(const Message &msg)
{
    const QByteArray body = msg.body();
    // Durable trace of the control handshake so a real head unit's AAP sequence
    // is visible on-device (qCInfo is suppressed). Helps confirm message order
    // and direction against the real car.
    log(tr("ctrl rx id %1 (%2 B)").arg(msg.id()).arg(body.size()));
    switch (msg.id()) {
    case MSG_VERSION_REQUEST: {
        if (m_phase != Phase::WaitVersion) {
            // The head unit gave up on the handshake (e.g. it didn't like our
            // service discovery request) and started over in plain text. Start
            // over with it: answering on the old encrypted link only earns an
            // "unexpected message" from the car.
            if (m_phase == Phase::Running || ++m_restarts > 2) {
                fail(tr("head unit restarted the handshake"));
                return;
            }
            log(tr("head unit restarted the handshake (it got no usable reply); starting over"));
            QString error;
            if (!m_cryptor.init(Cryptor::Role::Server, m_config.certPath, m_config.keyPath, &error)) {
                fail(error);
                return;
            }
            m_encrypt = false;
            m_tlsStarted = false;
            m_certAlert = false;
            m_phase = Phase::WaitVersion;
        }
        if (body.size() >= 4) {
            const auto *p = reinterpret_cast<const uchar *>(body.constData());
            m_huMajor = qFromBigEndian<quint16>(p);
            m_huMinor = qFromBigEndian<quint16>(p + 2);
        }
        log(tr("Head unit protocol %1.%2").arg(m_huMajor).arg(m_huMinor));
        // Answer like a genuine phone: 1.7 for head units up to 1.7, else the
        // newer 6.1 numbering (F-Auto's clamp). Status success.
        quint16 replyMajor = kVersionMajor, replyMinor = kVersionMinor;
        if (!(m_huMajor < 1 || (m_huMajor == 1 && m_huMinor <= 7))) {
            replyMajor = 6;
            replyMinor = 1;
        }
        QByteArray resp(6, Qt::Uninitialized);
        auto *p = reinterpret_cast<uchar *>(resp.data());
        qToBigEndian<quint16>(replyMajor, p);
        qToBigEndian<quint16>(replyMinor, p + 2);
        qToBigEndian<quint16>(quint16(STATUS_SUCCESS), p + 4);
        send(0, MSG_VERSION_RESPONSE, resp);
        if (legacyHeadUnit()) {
            // Head units before 1.6 get Gearhead's exact handshake (see the
            // service discovery request below); 1.6+ (e.g. Ford SYNC 4) keeps
            // the one verified in the field.
            m_cryptor.requestPeerCertificate();
            log(tr("older head unit (protocol < 1.6): using the stock phone's exact handshake"));
        }
        m_phase = Phase::Handshake;
        emit stateChanged(tr("TLS handshake"));
        break;
    }
    case MSG_ENCAPSULATED_SSL: {
        if (m_phase == Phase::WaitVersion) {
            // The head unit is carrying on a handshake this session never saw
            // the start of (a Honda did after a failed attempt, then stalled).
            // Without its version we can't answer it properly: start afresh.
            fail(tr("head unit started TLS without asking for the protocol version first"));
            return;
        }
        m_tlsStarted = true;
        QByteArray out;
        QString error;
        if (!m_cryptor.handshake(body, out, &error)) {
            m_certAlert = isCertificateAlert(error);
            fail(error);
            return;
        }
        if (!out.isEmpty())
            send(0, MSG_ENCAPSULATED_SSL, out);
        if (m_cryptor.isEstablished() && m_phase == Phase::Handshake) {
            log(tr("TLS established: %1").arg(m_cryptor.peerSummary()));
            m_phase = Phase::WaitAuth;
        }
        break;
    }
    case MSG_AUTH_COMPLETE: {
        AuthComplete auth;
        parse(auth, body);
        if (auth.status() != STATUS_SUCCESS) {
            m_authRefused = true;
            fail(tr("head unit rejected authentication (status %1)").arg(auth.status()));
            return;
        }
        m_encrypt = true;
        m_phase = Phase::Discovery;
        emit stateChanged(tr("Service discovery"));
        ServiceDiscoveryRequest req;
        QByteArray small, medium, large;
        if (legacyHeadUnit()) {
            // Exactly what Gearhead sends (as F-Auto does too): 32/64/128 px PNG
            // icons, the label "Android" and "Manufacturer Model". The Hyundai
            // i30N (protocol 1.0) never answered our bare request.
            req.set_label("Android");
            req.set_device_name((m_config.manufacturerModel.isEmpty() ? phoneModel(m_config.deviceName)
                                                                       : m_config.manufacturerModel).toStdString());
            // The request must go out as ONE frame: control-channel messages
            // are never fragmented by a real phone, and a Skoda (protocol 1.4)
            // silently ignored our 17 KB two-fragment request, pinging until
            // it dropped the link. Full-colour icons came to ~17 KB, so step
            // the colour depth down until the request fits; drop the icons
            // only as a last resort.
            static const QImage::Format kDepths[] = {
                QImage::Format_ARGB32,
                QImage::Format_ARGB6666_Premultiplied,
                QImage::Format_ARGB4444_Premultiplied,
            };
            bool fits = false;
            for (QImage::Format depth : kDepths) {
                small = iconPng(32, depth);
                medium = iconPng(64, depth);
                large = iconPng(128, depth);
                req.set_small_icon(small.constData(), size_t(small.size()));
                req.set_medium_icon(medium.constData(), size_t(medium.size()));
                req.set_large_icon(large.constData(), size_t(large.size()));
                if (fitsOneFrame(2 + int(req.SerializeAsString().size()))) {
                    fits = true;
                    break;
                }
            }
            if (!fits) {
                small.clear();
                medium.clear();
                large.clear();
                req.clear_small_icon();
                req.clear_medium_icon();
                req.clear_large_icon();
            }
        } else {
            req.set_label(m_config.label.toStdString());
            req.set_device_name(m_config.deviceName.toStdString());
        }
        const std::string sdr = req.SerializeAsString();
        log(tr("ctrl tx service discovery request (%1 B: \"%2\" / \"%3\", icons %4/%5/%6 B)")
                .arg(sdr.size()).arg(QString::fromStdString(req.label()))
                .arg(QString::fromStdString(req.device_name()))
                .arg(small.size()).arg(medium.size()).arg(large.size()));
        send(0, MSG_SERVICE_DISCOVERY_REQUEST, sdr);
        break;
    }
    case MSG_SERVICE_DISCOVERY_RESPONSE:
        onServiceDiscovery(body);
        break;
    case MSG_PING_REQUEST: {
        PingRequest ping;
        parse(ping, body);
        PingResponse pong;
        pong.set_timestamp(ping.timestamp());
        send(0, MSG_PING_RESPONSE, pong.SerializeAsString());
        break;
    }
    case MSG_PING_RESPONSE:
        break;
    case MSG_NAV_FOCUS_NOTIFICATION:
        break;
    case MSG_AUDIO_FOCUS_NOTIFICATION:
        onAudioFocus(body);
        break;
    case MSG_BYEBYE_REQUEST: {
        ByeByeRequest bye;
        parse(bye, body);
        send(0, MSG_BYEBYE_RESPONSE, ByeByeResponse().SerializeAsString());
        fail(tr("head unit said bye (reason %1)").arg(bye.reason()));
        break;
    }
    case MSG_BYEBYE_RESPONSE:
        fail(tr("disconnected"));
        break;
    case MSG_CHANNEL_CLOSE_NOTIFICATION:
        log(tr("head unit closed a channel"));
        break;
    case MSG_FRAMING_ERROR:
        fail(tr("head unit reported a framing error"));
        break;
    default:
        noteUnhandled("control", 0, msg.id(), body.size());
        break;
    }
}

void Session::onServiceDiscovery(const QByteArray &body)
{
    ServiceDiscoveryResponse resp;
    if (!parse(resp, body)) {
        fail(tr("malformed service discovery response"));
        return;
    }
    m_carSeen = true;
    log(tr("Car: %1 %2, head unit %3 %4")
            .arg(QString::fromStdString(resp.make()), QString::fromStdString(resp.model()),
                 QString::fromStdString(resp.head_unit_make()), QString::fromStdString(resp.head_unit_model())));
    {
        const QString car = (QString::fromStdString(resp.make()) + QLatin1Char(' ')
                             + QString::fromStdString(resp.model())).simplified();
        const QString hu = (QString::fromStdString(resp.head_unit_make()) + QLatin1Char(' ')
                            + QString::fromStdString(resp.head_unit_model())).simplified();
        emit carIdentified(hu.isEmpty() ? car : car.isEmpty() ? hu : car + QStringLiteral(" (") + hu + QLatin1Char(')'));
    }

    // One line listing everything the head unit offers (what we use and what
    // we don't), so a log from a user's car answers "does it support X?".
    {
        QStringList names;
        bool wifi = false;
        for (const Service &svc : resp.services()) {
            if (svc.has_media_sink_service())
                names << (svc.media_sink_service().video_configs_size() > 0 ? tr("video") : tr("audio"));
            if (svc.has_sensor_source_service()) names << tr("sensors");
            if (svc.has_input_source_service()) names << tr("input");
            if (svc.has_media_source_service()) names << tr("mic");
            if (svc.has_navigation_status_service()) names << tr("cluster nav");
            if (svc.has_media_playback_service()) names << tr("now playing");
            if (svc.has_phone_status_service()) names << tr("phone status");
            if (svc.has_bluetooth_service()) names << tr("bluetooth");
            if (svc.has_radio_service()) names << tr("radio");
            if (svc.has_media_browser_service()) names << tr("media browser");
            if (svc.has_vendor_extension_service()) names << tr("vendor extension");
            if (svc.has_notification_service()) names << tr("notifications");
            if (svc.has_wifi_projection_service()) { names << tr("wifi projection"); wifi = true; }
        }
        log(tr("head unit services: %1").arg(names.join(QStringLiteral(", "))));
        log(wifi ? tr("head unit supports wireless Android Auto (wifi projection service)")
                 : tr("head unit does not advertise wireless Android Auto (no wifi projection service): wired only"));
    }

    for (const Service &svc : resp.services()) {
        const quint8 ch = quint8(svc.id());
        if (svc.has_media_sink_service()) {
            const MediaSinkService &sink = svc.media_sink_service();
            if (sink.video_configs_size() > 0 && m_videoChannel < 0
                    && sink.display_type() == 0 /* main display */) {
                ChannelInfo info{Kind::Video};
                for (const VideoConfig &vc : sink.video_configs()) {
                    VideoMode mode;
                    mode.size = resolutionSize(vc.resolution());
                    mode.fps = vc.frame_rate() == FPS_30 ? 30 : 60;
                    mode.density = int(vc.density());
                    mode.widthMargin = vc.width_margin();
                    mode.heightMargin = vc.height_margin();
                    layoutFrame(mode.size, mode.widthMargin, mode.heightMargin,
                                vc.has_ui_config() ? &vc.ui_config() : nullptr,
                                &mode.contentRect, &mode.contentInsets);
                    // With its codec, so a log from a user's car shows whether
                    // the head unit offers anything but H.264 (larger pictures
                    // than 1920 a side come as H.265). A config names its own,
                    // or leaves it to the sink.
                    const QString codec = vc.has_video_codec_type() ? codecName(vc.video_codec_type())
                            : sink.has_codec_type() ? tr("%1 (the sink's)").arg(codecName(sink.codec_type()))
                                                    : tr("codec not given");
                    log(tr("video config %1: %2x%3@%4 margins %5x%6 dpi %7%8, %9")
                            .arg(info.videoModes.size()).arg(mode.size.width()).arg(mode.size.height())
                            .arg(mode.fps).arg(mode.widthMargin).arg(mode.heightMargin).arg(mode.density)
                            .arg(vc.has_ui_config() ? describeUiConfig(vc.ui_config()) : QString(), codec));
                    info.videoModes.append(mode);
                }
                m_channels.insert(ch, info);
                m_videoChannel = ch;
            } else if (sink.video_configs_size() == 0) {
                // Every audio sink with its codec, so a log from a user's car
                // shows what its head unit takes.
                const int codec = sink.has_codec_type() ? sink.codec_type() : int(CODEC_PCM);
                QStringList configs;
                for (const AudioConfig &ac : sink.audio_configs())
                    configs << tr("%1 Hz x%2 %3-bit").arg(ac.sample_rate()).arg(ac.channels()).arg(ac.bits_per_sample());
                log(tr("audio sink on channel %1: %2, %3%4, %5")
                        .arg(ch).arg(audioTypeName(sink.audio_type()), codecName(codec),
                                     sink.has_codec_type() ? QString() : tr(" (not given)"),
                                     configs.isEmpty() ? tr("no audio config") : configs.join(QStringLiteral(", "))));
                // The media sink carries the music. Should a car offer more
                // than one, take a PCM one if there is one.
                const bool take = sink.audio_type() == AUDIO_MEDIA && m_audio
                        && (m_mediaAudioChannel < 0
                            || (codec == CODEC_PCM && m_channels[quint8(m_mediaAudioChannel)].codec != CODEC_PCM));
                if (take) {
                    if (m_mediaAudioChannel >= 0)
                        m_channels.remove(quint8(m_mediaAudioChannel));
                    ChannelInfo info{Kind::MediaAudio};
                    if (sink.audio_configs_size() > 0) {
                        info.sampleRate = int(sink.audio_configs(0).sample_rate());
                        info.channels = int(sink.audio_configs(0).channels());
                    }
                    info.codec = codec;
                    m_channels.insert(ch, info);
                    m_mediaAudioChannel = ch;
                }
                if (sink.audio_type() == AUDIO_GUIDANCE && !m_carHasGuidance) {
                    m_carHasGuidance = true;
                    QStringList modes;
                    ChannelInfo info{Kind::GuidanceAudio};
                    for (const AudioConfig &ac : sink.audio_configs()) {
                        info.audioModes.append(qMakePair(int(ac.sample_rate()), int(ac.channels())));
                        modes << QStringLiteral("%1 Hz x%2").arg(ac.sample_rate()).arg(ac.channels());
                    }
                    log(tr("head unit has a navigation voice channel (%1)%2")
                            .arg(modes.isEmpty() ? tr("no formats listed") : modes.join(QStringLiteral(", ")),
                                 m_guidance ? QString() : tr("; no guidance stream set, not opened")));
                    if (m_guidance) {
                        m_channels.insert(ch, info);
                        m_guidanceChannel = ch;
                    }
                }
            }
        } else if (svc.has_input_source_service()) {
            ChannelInfo info{Kind::Input};
            const InputSourceService &in = svc.input_source_service();
            if (in.touchscreen_size() > 0)
                info.touchSize = QSize(in.touchscreen(0).width(), in.touchscreen(0).height());
            // The head unit advertises which hardware/steering-wheel keycodes it
            // can send. We must bind exactly these for it to forward them (some
            // cars, e.g. Ford SYNC, use non-obvious codes), so remember them.
            QStringList codes;
            for (int i = 0; i < in.keycodes_supported_size(); ++i) {
                info.huKeycodes.append(in.keycodes_supported(i));
                codes << QString::number(in.keycodes_supported(i));
            }
            if (!info.huKeycodes.isEmpty())
                log(tr("head unit input keycodes: %1").arg(codes.join(QLatin1Char(' '))));
            m_channels.insert(ch, info);
        } else if (svc.has_sensor_source_service()) {
            m_channels.insert(ch, ChannelInfo{Kind::Sensor});
            // Remember which sensors the car offers, so we can ask for the useful
            // ones (e.g. FUEL/energy) and know what's even possible on this car.
            const SensorSourceService &ss = svc.sensor_source_service();
            QStringList types;
            for (int i = 0; i < ss.sensors_size(); ++i) {
                m_sensorsAvailable.insert(ss.sensors(i).sensor_type());
                types << QString::number(ss.sensors(i).sensor_type());
            }
            // Battery-electric only when ELECTRIC (10) is listed and no burnable
            // fuel is: a plug-in hybrid (e.g. Peugeot 508 Hybrid lists petrol +
            // electric) would otherwise get "arriving with 0%" warnings once its
            // short electric range runs out, though it still has fuel.
            bool &electric = m_carElectric, &combustion = m_carCombustion;
            QStringList fuels;
            for (int i = 0; i < ss.supported_fuel_types_size(); ++i) {
                const int f = ss.supported_fuel_types(i);
                fuels << QString::number(f);
                if (f == 10) // FUEL_TYPE_ELECTRIC
                    electric = true;
                else if ((f >= 1 && f <= 9) || f == 11) // petrol, diesel, LPG/CNG/LNG, hydrogen
                    combustion = true;
            }
            m_evCar = electric && !combustion;
            log(tr("head unit sensors: %1%2%3")
                    .arg(types.isEmpty() ? tr("(none)") : types.join(QLatin1Char(' ')),
                         fuels.isEmpty() ? QString() : tr(", fuel types %1").arg(fuels.join(QLatin1Char(' '))),
                         m_evCar ? tr(" [electric car]")
                                 : (electric ? tr(" [plug-in hybrid: not treated as electric]") : QString())));
        } else if (svc.has_media_source_service() && m_micChannel < 0) {
            // The car's microphone is advertised as a MediaSource. We open it on
            // demand (e.g. a steering-wheel voice button), not at startup.
            ChannelInfo info{Kind::Mic};
            const MediaSourceService &src = svc.media_source_service();
            if (src.has_audio_config()) {
                info.sampleRate = int(src.audio_config().sample_rate());
                info.channels = int(src.audio_config().channels());
            } else {
                info.sampleRate = 16000;
                info.channels = 1;
            }
            m_channels.insert(ch, info);
            m_micChannel = ch;
            log(tr("microphone available: %1 Hz x%2").arg(info.sampleRate).arg(info.channels));
        } else if (svc.has_navigation_status_service() && m_navChannel < 0) {
            // Instrument-cluster turn-by-turn. Opened like any channel; we then
            // push guidance from the map UI onto it.
            m_channels.insert(ch, ChannelInfo{Kind::Nav});
            m_navChannel = ch;
            const NavigationStatusService &nav = svc.navigation_status_service();
            if (nav.has_minimum_interval_ms() && nav.minimum_interval_ms() > 0)
                m_navMinIntervalMs = nav.minimum_interval_ms();
            m_navWantsImages = nav.has_type() && nav.type() == 1; // IMAGE
            if (nav.has_image_options()) {
                m_navImgW = nav.image_options().width();
                m_navImgH = nav.image_options().height();
            }
            log(tr("instrument cluster navigation available (min interval %1 ms, %2%3)")
                    .arg(m_navMinIntervalMs)
                    .arg(m_navWantsImages ? tr("turn images") : tr("turn icons"))
                    .arg(m_navWantsImages ? QStringLiteral(" %1x%2").arg(m_navImgW).arg(m_navImgH)
                                          : QString()));
        } else if (svc.has_phone_status_service() && m_phoneStatusChannel < 0) {
            // The HU can show the in-AA call screen. Open the channel; we then
            // push call state (PhoneStatus) onto it and receive answer/reject.
            m_channels.insert(ch, ChannelInfo{Kind::PhoneStatus});
            log(tr("head unit can show calls in Android Auto (phone-status service)"));
        } else if (svc.has_media_playback_service() && m_mediaStatusChannel < 0) {
            // The car shows now playing on its own screens (cluster/native UI).
            m_channels.insert(ch, ChannelInfo{Kind::MediaStatus});
            log(tr("head unit shows now playing (media playback status service)"));
        } else if (svc.has_bluetooth_service() && m_bluetoothChannel < 0 && m_config.bluetoothPairing) {
            // The car's Bluetooth side: the phone says which phone it is, as the
            // stock phone does (Autosail CarChannels BluetoothChannel). Some cars
            // (Mazda Connect) keep their own screen until they have it.
            ChannelInfo info{Kind::Bluetooth};
            const BluetoothService &bt = svc.bluetooth_service();
            info.carAddress = bluetoothAddressText(QString::fromStdString(bt.car_address()));
            QStringList methods;
            for (int m : bt.supported_pairing_methods()) {
                info.pairingMethods.append(m);
                methods << QString::number(m);
            }
            log(tr("head unit Bluetooth: car %1, pairing methods %2")
                    .arg(info.carAddress.isEmpty() ? tr("of unknown address") : info.carAddress,
                         methods.isEmpty() ? tr("(none listed)") : methods.join(QLatin1Char(' '))));
            m_channels.insert(ch, info);
            m_bluetoothChannel = ch;
        }
    }

    if (m_videoChannel < 0) {
        fail(tr("head unit offers no video sink"));
        return;
    }
    if (!m_carHasGuidance)
        log(tr("head unit has no navigation voice channel: the voice must go with the media audio"));

    // Media audio in the codec the car named, if the stream can make it;
    // otherwise PCM, which a car might still take.
    if (m_mediaAudioChannel >= 0) {
        ChannelInfo &ma = m_channels[quint8(m_mediaAudioChannel)];
        if (isAac(ma.codec)) {
            if (aacFrequencyIndex(ma.sampleRate) >= 0 && m_audio->setCodec(AudioCodec::Aac)) {
                log(tr("media audio: the car asks for %1, encoding AAC").arg(codecName(ma.codec)));
            } else {
                log(tr("media audio: the car asks for %1, which this phone can't encode; asking for PCM instead")
                        .arg(codecName(ma.codec)));
                ma.codec = CODEC_PCM;
            }
        } else if (ma.codec != CODEC_PCM) {
            log(tr("media audio: the car asks for %1, which isn't supported; asking for PCM instead")
                    .arg(codecName(ma.codec)));
            ma.codec = CODEC_PCM;
        }
        if (ma.codec == CODEC_PCM)
            m_audio->setCodec(AudioCodec::Pcm);
    } else if (m_audio) {
        log(tr("media audio: the car offers no media audio sink"));
    }

    emit energySource(m_carElectric, m_carCombustion);

    // Channel open requests carry the CONTROL flag on the service channel.
    for (auto it = m_channels.cbegin(); it != m_channels.cend(); ++it) {
        ChannelOpenRequest req;
        req.set_priority(0);
        req.set_service_id(it.key());
        send(it.key(), MSG_CHANNEL_OPEN_REQUEST, req.SerializeAsString(), true);
    }
    m_phase = Phase::Running;
    m_stats.start();
    if (m_mediaAudioChannel >= 0)
        QTimer::singleShot(5000, this, [this] { checkMediaAudioSetup(); });
    if (m_guidanceChannel >= 0)
        QTimer::singleShot(5000, this, [this] { checkGuidanceSetup(); });
    else
        setGuidanceAvailable(false);
    emit stateChanged(tr("Opening channels"));
}

void Session::checkGuidanceSetup()
{
    if (m_phase != Phase::Running || m_guidanceKnown)
        return;
    log(tr("navigation voice: the car has not set up its channel %1 in 5 s; the voice must go with the media audio")
            .arg(m_guidanceChannel));
    setGuidanceAvailable(false);
}

void Session::setGuidanceAvailable(bool available)
{
    if (m_guidanceKnown && available == m_guidanceAvailable)
        return;
    m_guidanceKnown = true;
    m_guidanceAvailable = available;
    emit guidanceChannelKnown(available);
}

void Session::checkMediaAudioSetup()
{
    if (m_phase != Phase::Running || m_mediaAudioChannel < 0)
        return;
    const ChannelInfo &ch = m_channels[quint8(m_mediaAudioChannel)];
    if (!ch.open)
        log(tr("media audio: the car has not answered opening the media audio channel %1 in 5 s")
                .arg(m_mediaAudioChannel));
    else if (!ch.configured)
        log(tr("media audio: the car has not answered the media audio setup (%1) on channel %2 in 5 s")
                .arg(codecName(ch.codec)).arg(m_mediaAudioChannel));
}

void Session::onChannel(ChannelInfo &ch, quint8 channel, const Message &msg)
{
    const QByteArray body = msg.body();
    const quint16 id = msg.id();

    if (id == MSG_CHANNEL_OPEN_RESPONSE) {
        ChannelOpenResponse resp;
        parse(resp, body);
        if (resp.status() != STATUS_SUCCESS) {
            log(tr("channel %1 refused (status %2)").arg(channel).arg(resp.status()));
            if (ch.kind == Kind::GuidanceAudio)
                setGuidanceAvailable(false);
            return;
        }
        ch.open = true;
        onChannelOpened(ch, channel);
        return;
    }

    switch (ch.kind) {
    case Kind::Video:
    case Kind::MediaAudio:
    case Kind::GuidanceAudio:
        if (id == MEDIA_CONFIG) {
            onMediaConfig(ch, channel, body);
        } else if (id == MEDIA_ACK) {
            MediaAck ack;
            parse(ack, body);
            ch.unacked = qMax(0, ch.unacked - int(qMax(1u, ack.ack())));
            ch.acks += int(qMax(1u, ack.ack()));
            if (ch.kind == Kind::Video && channel == m_videoChannel) {
                const qint64 nowMs = qint64(monotonicUs() / 1000);
                for (quint32 i = 0; i < qMax(1u, ack.ack()) && !m_videoSentMs.isEmpty(); ++i) {
                    const qint64 took = nowMs - m_videoSentMs.takeFirst();
                    m_videoAckSumMs += took;
                    m_videoAckMaxMs = qMax(m_videoAckMaxMs, took);
                    ++m_videoAckCount;
                }
                sendQueuedVideo(ch);
            }
            if (ch.kind == Kind::MediaAudio) {
                m_audioLastAckMs = qint64(monotonicUs() / 1000);
                m_audioSentSinceAck = 0;
                m_rxSinceAudioAck = 0;
            }
            if (ch.kind == Kind::GuidanceAudio)
                pumpGuidance(); // the car's window has room again
        } else if (id == MEDIA_VIDEO_FOCUS_NOTIFICATION && ch.kind == Kind::Video) {
            onVideoFocus(ch, channel, body);
        } else if (id == MEDIA_VIDEO_FOCUS_REQUEST && ch.kind == Kind::Video) {
            onVideoFocusRequest(ch, channel, body);
        } else if (id == MEDIA_UPDATE_UI_CONFIG_REQUEST && ch.kind == Kind::Video) {
            onUiConfigUpdate(ch, channel, body);
        } else {
            noteUnhandled("media", channel, id, body.size());
        }
        break;
    case Kind::Input:
        if (id == INPUT_REPORT)
            onInput(ch, body);
        else if (id == INPUT_KEY_BINDING_RESPONSE) {
            KeyBindingResponse resp;
            parse(resp, body);
            // 0 = OK; -18 = KEYCODE_NOT_BOUND, -20 = INVALID_INPUT. A non-zero
            // status means the HU rejected (some of) our keycodes and may forward
            // nothing — worth seeing in the log rather than assuming success.
            if (resp.has_status() && resp.status() != 0)
                log(tr("key binding REJECTED by head unit (status %1)").arg(resp.status()));
            else
                log(tr("key binding acknowledged"));
        } else {
            noteUnhandled("input", channel, id, body.size());
        }
        break;
    case Kind::Sensor:
        if (id == SENSOR_BATCH)
            onSensorBatch(body);
        else if (id == SENSOR_ERROR)
            log(tr("sensor error from head unit"));
        else
            noteUnhandled("sensor", channel, id, body.size());
        break;
    case Kind::Mic:
        if (id == MEDIA_MICROPHONE_RESPONSE)
            onMicResponse(ch, body);
        else if (id == MEDIA_DATA)
            onMicData(ch, channel, msg);
        else if (id == MEDIA_CONFIG)
            onMediaConfig(ch, channel, body);
        else
            noteUnhandled("mic", channel, id, body.size());
        break;
    case Kind::Nav:
        // The cluster tells us when it wants guidance (focus on/off).
        if (id == NAV_STATUS_START) {
            m_navClusterReady = true;
            log(tr("instrument cluster requested navigation"));
            if (m_nav.active)
                onNavUpdated();
        } else if (id == NAV_STATUS_STOP) {
            m_navClusterReady = false;
            log(tr("instrument cluster released navigation"));
        } else {
            noteUnhandled("cluster", channel, id, body.size());
        }
        break;
    case Kind::PhoneStatus:
        if (id == PHONE_STATUS_INPUT)
            onPhoneStatusInput(body);
        else
            noteUnhandled("phone-status", channel, id, body.size());
        break;
    case Kind::MediaStatus:
        if (id == MEDIA_PLAYBACK_INPUT)
            onMediaPlaybackInput(body);
        else
            noteUnhandled("now-playing", channel, id, body.size());
        break;
    case Kind::Bluetooth:
        onBluetooth(ch, channel, msg);
        break;
    }
}

// ------------------------------------------------------------------ bluetooth

void Session::sendBluetoothPairingRequest(const ChannelInfo &ch, quint8 channel)
{
    QString address = m_config.bluetoothAddress;
    if (address.trimmed().isEmpty())
        address = BluetoothPairer::localAddress();
    // Head units compare the address as text: upper case with colons.
    address = bluetoothAddressText(address);
    if (address.isEmpty()) {
        log(tr("car bluetooth: this phone's Bluetooth address is unknown; not asking the car to pair"));
        return;
    }
    const int method = choosePairingMethod(ch.pairingMethods);
    BluetoothPairingRequest req;
    req.set_phone_address(address.toStdString());
    req.set_pairing_method(method);
    send(channel, BLUETOOTH_PAIRING_REQUEST, req.SerializeAsString());
    log(tr("car bluetooth: telling the car this phone is %1 (pairing method %2)").arg(address).arg(method));
}

void Session::onBluetooth(const ChannelInfo &ch, quint8 channel, const Message &msg)
{
    const QByteArray body = msg.body();
    switch (msg.id()) {
    case BLUETOOTH_PAIRING_RESPONSE: {
        BluetoothPairingResponse r;
        parse(r, body);
        const bool ok = r.status() == STATUS_SUCCESS;
        log(tr("car bluetooth: pairing %1%2; the car is %3")
                .arg(ok ? tr("accepted") : tr("refused (status %1)").arg(r.status()),
                     r.already_paired() ? tr(" (already paired)") : QString(),
                     ch.carAddress.isEmpty() ? tr("of unknown address") : ch.carAddress));
        emit bluetoothPairingResponse(ok, r.already_paired(), ch.carAddress);
        // Some factory head units keep their own screen until they know which
        // phone this is (Mazda Connect; a Honda answered NATIVE to a request
        // made before it): ask again now, and once more when a pairing the car
        // still has to do had time to finish.
        retryVideoFocus(tr("the car answered the Bluetooth pairing request"));
        QTimer::singleShot(8000, this, [this] { retryVideoFocus(tr("still on its own screen after 8 s")); });
        break;
    }
    case BLUETOOTH_AUTHENTICATION_DATA: {
        // While the car pairs it sends the passkey or PIN it shows; the phone
        // checks it against its own pairing and answers with the result. Until
        // then the car's side waits.
        BluetoothAuthenticationData d;
        parse(d, body);
        if (!d.has_auth_data())
            return;
        const QString data = QString::fromStdString(d.auth_data());
        log(tr("car bluetooth: the car shows %1").arg(data));
        m_btAuthPending = true;
        emit bluetoothAuthenticationData(data);
        break;
    }
    default:
        noteUnhandled("bluetooth", channel, msg.id(), body.size());
        break;
    }
}

bool Session::sendBluetoothAuthenticationResult(bool match)
{
    if (m_phase != Phase::Running || m_bluetoothChannel < 0 || !m_btAuthPending)
        return false;
    const auto it = m_channels.constFind(quint8(m_bluetoothChannel));
    if (it == m_channels.cend() || !it->open)
        return false;
    // Head units before 1.5 don't expect the result.
    if (m_huMajor < 1 || (m_huMajor == 1 && m_huMinor < 5))
        return false;
    m_btAuthPending = false;
    BluetoothAuthenticationResult r;
    r.set_status(match ? STATUS_SUCCESS : STATUS_BLUETOOTH_AUTH_DATA_MISMATCH);
    send(quint8(m_bluetoothChannel), BLUETOOTH_AUTHENTICATION_RESULT, r.SerializeAsString());
    log(tr("car bluetooth: told the car its passkey %1").arg(match ? tr("matched") : tr("did not match")));
    return true;
}

// The head unit's in-AA call UI sends an answer/reject tap here. CALL(7) answers
// an incoming call (or ends the active one); BACK(6)/ENTER on an incoming call is
// treated as reject. Call audio stays on Bluetooth HFP; we only drive telephony.
void Session::onPhoneStatusInput(const QByteArray &body)
{
    PhoneStatusInput in;
    if (!parse(in, body))
        return;
    const int action = in.has_input() ? in.input().action() : 0;
    log(tr("phone-status input: action %1").arg(action));
    switch (action) {
    case 7: // CALL -> answer (or toggle)
        emit phoneAnswer();
        break;
    case 6: // BACK -> reject / hang up
        emit phoneReject();
        break;
    default:
        break;
    }
}

// Cluster buttons while the car shows our now playing: same action values as
// InstrumentClusterInput. LEFT/RIGHT skip tracks, ENTER toggles play/pause.
void Session::onMediaPlaybackInput(const QByteArray &body)
{
    MediaPlaybackInput in;
    if (!parse(in, body))
        return;
    log(tr("media playback input from car: action %1").arg(in.action()));
    switch (in.action()) {
    case 3: emit mediaKey(QStringLiteral("prev")); break;
    case 4: emit mediaKey(QStringLiteral("next")); break;
    case 5: emit mediaKey(QStringLiteral("play-pause")); break;
    default: break;
    }
}

void Session::updateMediaStatus(int state, const QString &source, int positionSec)
{
    if (state == m_mpState && source == m_mpSource && positionSec == m_mpPosition)
        return;
    const bool stateChanged = state != m_mpState;
    m_mpState = state;
    m_mpSource = source;
    m_mpPosition = qMax(0, positionSec);
    sendMediaStatus();
    if (stateChanged && m_mediaStatusChannel >= 0)
        log(tr("now playing -> car: state %1 (%2)").arg(state).arg(source));
}

void Session::updateMediaMetadata(const QString &title, const QString &artist, const QString &album,
                                  const QByteArray &art, int durationSec)
{
    if (title == m_mpTitle && artist == m_mpArtist && album == m_mpAlbum && art == m_mpArt
        && durationSec == m_mpDuration)
        return;
    m_mpTitle = title;
    m_mpArtist = artist;
    m_mpAlbum = album;
    m_mpArt = art;
    m_mpDuration = qMax(0, durationSec);
    m_mpMetaLogged = false;
    sendMediaMetadata();
}

void Session::sendMediaStatus()
{
    if (m_mediaStatusChannel < 0 || m_mpState == 0)
        return;
    MediaPlaybackStatus st;
    st.set_state(MediaPlaybackStatus::State(m_mpState));
    if (!m_mpSource.isEmpty())
        st.set_media_source(m_mpSource.toStdString());
    st.set_playback_seconds(uint32_t(m_mpPosition));
    st.set_shuffle(false);
    st.set_repeat(false);
    st.set_repeat_one(false);
    send(quint8(m_mediaStatusChannel), MEDIA_PLAYBACK_STATUS, st.SerializeAsString());
}

void Session::sendMediaMetadata()
{
    if (m_mediaStatusChannel < 0 || (m_mpTitle.isEmpty() && m_mpArtist.isEmpty()))
        return;
    MediaPlaybackMetadata md;
    md.set_song(m_mpTitle.toStdString());
    if (!m_mpArtist.isEmpty())
        md.set_artist(m_mpArtist.toStdString());
    if (!m_mpAlbum.isEmpty())
        md.set_album(m_mpAlbum.toStdString());
    if (!m_mpArt.isEmpty())
        md.set_album_art(m_mpArt.constData(), size_t(m_mpArt.size()));
    md.set_duration_seconds(uint32_t(m_mpDuration));
    md.set_rating(0);
    send(quint8(m_mediaStatusChannel), MEDIA_PLAYBACK_METADATA, md.SerializeAsString());
    if (!m_mpMetaLogged) {
        m_mpMetaLogged = true;
        // What is playing, who calls (updateCall()): not for a log that
        // users attach to a bug report.
        log(tr("now playing -> car: a new track (%1 s%2)").arg(m_mpDuration)
                .arg(m_mpArt.isEmpty() ? QString() : tr(", %1-byte cover").arg(m_mpArt.size())));
    }
}

void Session::updateCall(int state, const QString &number, const QString &name)
{
    if (m_phoneStatusChannel < 0)
        return; // the HU did not advertise/open a phone-status channel
    PhoneStatus status;
    // State 3 == INACTIVE: report an empty call list to clear the HU's call UI.
    if (state != PhoneStatus::INACTIVE && state != PhoneStatus::UNKNOWN) {
        PhoneStatus::Call *c = status.add_calls();
        c->set_phone_state(state);
        if (!number.isEmpty())
            c->set_caller_number(number.toStdString());
        if (!name.isEmpty())
            c->set_caller_id(name.toStdString());
    }
    send(quint8(m_phoneStatusChannel), PHONE_STATUS, status.SerializeAsString());
    log(tr("phone status -> HU: state %1").arg(state));
}

void Session::onChannelOpened(ChannelInfo &ch, quint8 channel)
{
    switch (ch.kind) {
    case Kind::Video: {
        MediaSetup setup;
        setup.set_type(CODEC_H264_BP);
        send(channel, MEDIA_SETUP, setup.SerializeAsString());
        break;
    }
    case Kind::MediaAudio:
    case Kind::GuidanceAudio: {
        MediaSetup setup;
        setup.set_type(ch.codec);
        if (ch.kind == Kind::MediaAudio)
            log(tr("media audio channel %1 open, asking for %2 %3 Hz x%4")
                    .arg(channel).arg(codecName(ch.codec)).arg(ch.sampleRate).arg(ch.channels));
        send(channel, MEDIA_SETUP, setup.SerializeAsString());
        break;
    }
    case Kind::Input: {
        // Bind the hardware/steering-wheel buttons so the HU forwards them. The HU
        // only forwards keys we bind. The head unit advertises EXACTLY the codes it
        // can send (keycodes_supported), so — like F-Auto, which has real-car
        // compatibility reports — we bind exactly that advertised set. Binding more
        // is pointless (the HU won't send unadvertised codes) and some units reject
        // the whole request if it contains a code they don't support, forwarding
        // nothing. Only if the HU advertised nothing do we fall back to a known set.
        static const int kKnownKeys[] = {
            1, 2, 3, 4, 5, 6,            // mic / menu / home / back / call / endcall
            19, 20, 21, 22, 23,         // DPAD up/down/left/right/center
            24, 25, 91, 164,            // volume up/down/mute, (vol) mute
            79, 85, 86, 87, 88, 89, 90, // headset-hook, play-pause, stop, next, prev, rewind, ff
            126, 127,                   // play / pause
            82, 84, 219, 231,           // menu / search / assist / voice-assist
            260, 261, 262, 263,         // navigate prev/next/in/out
            65536, 65537, 65538, 65539, 65540, // rotary + media/navigation/radio/tel knobs
        };
        KeyBindingRequest req;
        QStringList bound;
        if (!ch.huKeycodes.isEmpty()) {
            for (int k : ch.huKeycodes)
                if (k > 0) { req.add_keycodes(k); bound << QString::number(k); }
        } else {
            for (int k : kKnownKeys)
                if (k > 0) { req.add_keycodes(k); bound << QString::number(k); }
        }
        log(tr("binding %1 input keycode(s): %2").arg(bound.size()).arg(bound.join(QLatin1Char(' '))));
        send(channel, INPUT_KEY_BINDING_REQUEST, req.SerializeAsString());
        break;
    }
    case Kind::Mic:
        // Nothing until a voice button opens it; just note it's ready.
        log(tr("microphone channel ready"));
        break;
    case Kind::Sensor:
        {
            QVector<int> want{ int(SENSOR_DRIVING_STATUS), int(SENSOR_NIGHT_MODE) };
            // Ask for the fuel/energy sensor too when advertised — this is the EV
            // battery level + remaining range we use for battery-at-arrival.
            if (m_sensorsAvailable.contains(int(SENSOR_FUEL))) {
                want << int(SENSOR_FUEL);
                log(tr("requesting the car's fuel/energy sensor"));
            }
            // The car's speed: it still counts where GPS doesn't (a tunnel).
            if (m_sensorsAvailable.contains(int(SENSOR_SPEED)))
                want << int(SENSOR_SPEED);
            // Its position: often better than the phone's.
            if (m_sensorsAvailable.contains(int(SENSOR_LOCATION)))
                want << int(SENSOR_LOCATION);
            for (int type : want) {
                SensorRequest req;
                req.set_type(type);
                req.set_min_update_period(0);
                send(channel, SENSOR_REQUEST, req.SerializeAsString());
            }
        }
        break;
    case Kind::Nav:
        // Cluster ready. Some head units never send NAV_STATUS_START, so assume
        // we may push guidance once a route is active; START/STOP refine it.
        m_navClusterReady = true;
        log(tr("instrument cluster channel ready"));
        if (m_nav.active)
            onNavUpdated();
        break;
    case Kind::PhoneStatus:
        m_phoneStatusChannel = channel;
        log(tr("phone-status channel ready (calls will show in Android Auto)"));
        emit phoneChannelReady();
        break;
    case Kind::MediaStatus:
        m_mediaStatusChannel = channel;
        log(tr("media playback status channel ready (now playing on the car's screens)"));
        sendMediaMetadata();
        sendMediaStatus();
        break;
    case Kind::Bluetooth:
        sendBluetoothPairingRequest(ch, channel);
        break;
    }
}

void Session::onMediaConfig(ChannelInfo &ch, quint8 channel, const QByteArray &body)
{
    MediaConfig cfg;
    parse(cfg, body);
    // Head units at protocol >= 6.0 run "ackless": never block on ACKs.
    ch.maxUnacked = m_huMajor >= 6 ? 1 << 20 : int(qMax(1u, cfg.max_unacked()));
    ch.configIndex = cfg.configuration_indices_size() > 0 ? int(cfg.configuration_indices(0)) : 0;

    if (ch.kind == Kind::MediaAudio) {
        ch.configured = true;
        log(tr("media audio channel ready: %1 Hz x%2, %3 (status %4, max unacked %5); asking for audio focus")
                .arg(ch.sampleRate).arg(ch.channels).arg(codecName(ch.codec))
                .arg(cfg.status()).arg(cfg.max_unacked()));
        // Ask for audio focus; streaming starts once the HU grants it.
        m_mediaWantsFocus = true;
        requestAudioFocus(AUDIO_FOCUS_GAIN);
        if (!m_mediaFocus && !ch.started) {
            m_mediaPrepared = true;
            m_audio->prepare(ch.sampleRate, ch.channels);
        }
        // A car that gave us focus before this may not say so again.
        applyMediaFocus();
        return;
    }
    if (ch.kind == Kind::GuidanceAudio) {
        // The format: the one the head unit names, else (Autosail's choice)
        // 48 kHz mono on head units >= 1.6 when offered, else 16 kHz mono.
        int idx = -1;
        if (cfg.configuration_indices_size() > 0 && int(cfg.configuration_indices(0)) < ch.audioModes.size()) {
            idx = int(cfg.configuration_indices(0));
        } else {
            auto find = [&ch](int rate) {
                for (int i = 0; i < ch.audioModes.size(); ++i)
                    if (ch.audioModes[i].first == rate && ch.audioModes[i].second == 1)
                        return i;
                return -1;
            };
            if (!legacyHeadUnit())
                idx = find(48000);
            if (idx < 0)
                idx = find(16000);
        }
        if (idx < 0)
            idx = 0;
        if (idx < ch.audioModes.size()) {
            ch.sampleRate = ch.audioModes[idx].first;
            ch.channels = ch.audioModes[idx].second;
        } else {
            ch.sampleRate = 16000;
            ch.channels = 1;
        }
        ch.configIndex = idx;
        log(tr("navigation voice channel ready: %1 Hz x%2, max unacked %3")
                .arg(ch.sampleRate).arg(ch.channels).arg(cfg.max_unacked()));
        // The stream runs for the whole session; the silence gate in
        // sendGuidance() decides when the car hears it.
        QString error;
        ch.configured = m_guidance->start(ch.sampleRate, ch.channels, &error);
        if (!ch.configured)
            log(tr("navigation voice capture failed: %1").arg(error));
        else
            log(tr("navigation voice: capturing %1").arg(m_guidance->describe()));
        setGuidanceAvailable(ch.configured);
        return;
    }

    // Video: the HU lists configuration indices in preference order. Use the
    // first one we can encode (H.264 is limited to 1080p).
    for (uint32_t idx : cfg.configuration_indices()) {
        if (int(idx) < ch.videoModes.size() && ch.videoModes[int(idx)].size.width() <= 1920
                && ch.videoModes[int(idx)].size.height() <= 1920) {
            ch.configIndex = int(idx);
            break;
        }
    }
    if (ch.configIndex < ch.videoModes.size()) {
        const VideoMode &mode = ch.videoModes[ch.configIndex];
        ch.videoSize = mode.size;
        ch.density = mode.density;
        const QRect r = mode.contentRect;
        emit screenReported(mode.size,
                            QMargins(r.left(), r.top(), mode.size.width() - r.right() - 1,
                                     mode.size.height() - r.bottom() - 1),
                            declaredTouchPanel());
        applyScreenLayout(ch);
        // 60 fps readback + software conversion is too slow on phones; the
        // HU accepts fewer frames than announced.
        ch.fps = qMin(mode.fps, 30);
    }
    log(tr("video config status %1, max unacked %2, preferred index %3")
            .arg(cfg.status()).arg(cfg.max_unacked()).arg(ch.configIndex));
    // Like the official phone (and F-Auto): START the stream first, then ask
    // to be shown. A Honda head unit (protocol 1.0) answered a focus request
    // for a stream that hadn't started with NATIVE and then waited forever.
    // Frames only go out once the head unit shows us (applyVideoFocus).
    startVideo(ch, channel);
    if (m_phase == Phase::Closed)
        return;
    requestVideoFocus(channel);
}

void Session::requestVideoFocus(quint8 channel)
{
    VideoFocusRequest focus;
    focus.set_mode(FOCUS_PROJECTED);
    // The stock phone always writes the reason, UNKNOWN (0) when it asks to be
    // shown. Head units >= 1.6 keep the request the cars were verified with.
    if (legacyHeadUnit())
        focus.set_reason(0);
    send(channel, MEDIA_VIDEO_FOCUS_REQUEST, focus.SerializeAsString());
}

void Session::retryVideoFocus(const QString &why)
{
    // A head unit that kept its own screen when we first asked (a Honda at
    // protocol 1.0 answered NATIVE before it knew which phone this is) is asked
    // again once what it may have been waiting for has happened. Only until it
    // has shown us once: after that, native is the driver's choice.
    if (m_phase != Phase::Running || m_videoChannel < 0 || m_everProjected)
        return;
    const ChannelInfo &ch = m_channels[quint8(m_videoChannel)];
    if (!ch.open || !ch.videoSize.isValid() || ch.focused)
        return;
    log(tr("asking the head unit for video focus again (%1)").arg(why));
    requestVideoFocus(quint8(m_videoChannel));
}

static bool focusProjected(int mode)
{
    return mode == FOCUS_PROJECTED || mode == FOCUS_PROJECTED_NO_INPUT;
}

static QString focusName(int mode)
{
    switch (mode) {
    case FOCUS_PROJECTED: return QStringLiteral("projected");
    case FOCUS_NATIVE: return QStringLiteral("native, the car shows its own screen");
    case FOCUS_NATIVE_TRANSIENT: return QStringLiteral("native transient, a car overlay");
    case FOCUS_PROJECTED_NO_INPUT: return QStringLiteral("projected without input");
    default: return QStringLiteral("unknown");
    }
}

void Session::onVideoFocus(ChannelInfo &ch, quint8 channel, const QByteArray &body)
{
    VideoFocusNotification n;
    parse(n, body);
    log(tr("video focus mode %1 (%2%3)").arg(n.mode()).arg(focusName(n.mode()))
            .arg(n.unsolicited() ? QStringLiteral(", unsolicited") : QString()));
    applyVideoFocus(ch, channel, n.mode());
}

void Session::onVideoFocusRequest(ChannelInfo &ch, quint8 channel, const QByteArray &body)
{
    // Some head units ask the phone to change focus (e.g. the driver tapped
    // Android Auto on the car's own screen). Comply and confirm, like F-Auto.
    VideoFocusRequest r;
    parse(r, body);
    log(tr("head unit asks for video focus %1 (%2), reason %3")
            .arg(r.mode()).arg(focusName(r.mode())).arg(r.reason()));
    VideoFocusNotification n;
    n.set_mode(focusProjected(r.mode()) ? r.mode() : FOCUS_NATIVE);
    n.set_unsolicited(false);
    send(channel, MEDIA_VIDEO_FOCUS_NOTIFICATION, n.SerializeAsString());
    applyVideoFocus(ch, channel, r.mode());
}

void Session::applyVideoFocus(ChannelInfo &ch, quint8 channel, int mode)
{
    const bool wasFocused = ch.focused;
    if (focusProjected(mode)) {
        ch.focused = true;
        m_everProjected = true;
        if (!ch.started) {
            // Back from a full native focus: some head units drop their decoder
            // while they show their own screen and only build a new one on a
            // START, so start a fresh stream.
            startVideo(ch, channel);
            if (m_phase == Phase::Closed)
                return;
        } else if (!m_videoCodecConfig.isEmpty()) {
            // Same stream: resend the parameter sets, as at connection.
            sendMedia(channel, MEDIA_CODEC_CONFIG, 0, m_videoCodecConfig, false);
        }
        // The head unit's decoder needs an IDR to show anything: what still
        // waits to go out is of no use to it.
        m_videoQueue.clear();
        m_keyFramePending = true;
        m_video->requestKeyFrame();
        if (!wasFocused)
            emit stateChanged(tr("Projecting %1x%2@%3")
                                  .arg(ch.videoSize.width()).arg(ch.videoSize.height()).arg(ch.fps));
    } else if (mode == FOCUS_NATIVE) {
        // Full native: the car shows its own screen (its home screen, reverse
        // camera, "exit to car"). Stop the stream so it can tear its decoder
        // down cleanly; it STARTs again when the car shows us.
        ch.focused = false;
        stopVideo();
        emit stateChanged(tr("Connected; the car is showing its own screen"));
    } else {
        // Transient native (a brief overlay): keep the stream, stop feeding it.
        ch.focused = false;
        resetVideoFlow();
    }
}

void Session::onUiConfigUpdate(ChannelInfo &ch, quint8 channel, const QByteArray &body)
{
    // The head unit changed the layout of the running stream (like F-Auto and
    // the official phone: apply it and confirm with the config now in use).
    UpdateUiConfigRequest req;
    parse(req, body);
    const UiConfig &ui = req.ui_config();
    log(tr("head unit UI config update:%1").arg(describeUiConfig(ui)));
    if (ch.configIndex < ch.videoModes.size()) {
        VideoMode &mode = ch.videoModes[ch.configIndex];
        layoutFrame(mode.size, mode.widthMargin, mode.heightMargin, &ui,
                    &mode.contentRect, &mode.contentInsets);
        if (applyScreenLayout(ch) && ch.started)
            m_video->updateLayout(videoFormat(ch));
    }
    UpdateUiConfigReply reply;
    *reply.mutable_ui_config() = ui;
    send(channel, MEDIA_UPDATE_UI_CONFIG_REPLY, reply.SerializeAsString());
}

// The chosen mode's layout as the head unit describes it, with the user's
// ScreenAdjust on top. True when the UI area changed.
bool Session::applyScreenLayout(ChannelInfo &ch)
{
    if (ch.configIndex >= ch.videoModes.size())
        return false;
    const VideoMode &mode = ch.videoModes[ch.configIndex];
    QRect rect = mode.contentRect;
    QMargins insets = mode.contentInsets;
    if (m_adjust.overrideMargins) {
        const QMargins &m = m_adjust.margins;
        const QPair<int, int> h = clampSides(mode.size.width(), quint32(qMax(0, m.left())), quint32(qMax(0, m.right())));
        const QPair<int, int> v = clampSides(mode.size.height(), quint32(qMax(0, m.top())), quint32(qMax(0, m.bottom())));
        rect = QRect(h.first, v.first, mode.size.width() - h.first - h.second,
                     mode.size.height() - v.first - v.second);
        const QPair<int, int> ih = clampSides(rect.width(), quint32(insets.left()), quint32(insets.right()));
        const QPair<int, int> iv = clampSides(rect.height(), quint32(insets.top()), quint32(insets.bottom()));
        insets = QMargins(ih.first, iv.first, ih.second, iv.second);
    }
    // The touch source is worked out again on the next touch.
    m_touch = TouchMapper();
    if (rect == ch.contentRect && insets == ch.contentInsets)
        return false;
    ch.contentRect = rect;
    ch.contentInsets = insets;
    return true;
}

// The touch panel the head unit declared for the main display (empty if none).
QSize Session::declaredTouchPanel() const
{
    for (auto it = m_channels.constBegin(); it != m_channels.constEnd(); ++it) {
        if (it->kind == Kind::Input && !it->touchSize.isEmpty())
            return it->touchSize;
    }
    return QSize();
}

void Session::setScreenAdjust(const ScreenAdjust &adjust)
{
    if (adjust == m_adjust)
        return;
    m_adjust = adjust;
    static const char *const kTouch[] = { "automatic", "visible area", "touch panel", "video frame" };
    const QMargins &m = adjust.margins;
    log(tr("screen adjustment: margins %1, touch %2")
            .arg(adjust.overrideMargins ? QStringLiteral("l%1 t%2 r%3 b%4").arg(m.left()).arg(m.top())
                                                  .arg(m.right()).arg(m.bottom())
                                        : tr("from the car"))
            .arg(QLatin1String(kTouch[qBound(0, int(adjust.touch), 3)])));
    if (m_videoChannel < 0)
        return;
    ChannelInfo &ch = m_channels[quint8(m_videoChannel)];
    if (!ch.videoSize.isValid())
        return;
    if (applyScreenLayout(ch) && ch.started)
        m_video->updateLayout(videoFormat(ch));
}

VideoFormat Session::videoFormat(const ChannelInfo &ch) const
{
    // Bitrate heuristic from the phone app: 2.75 bit per visible pixel + 1.5 Mbit/s.
    const int pixels = ch.contentRect.width() * ch.contentRect.height();
    const int kbps = qMax(2000, int(pixels * 2.75 / 1000) + 1500) * (ch.fps >= 60 ? 2 : 1);
    VideoFormat format;
    format.size = ch.videoSize;
    format.contentRect = ch.contentRect;
    format.contentInsets = ch.contentInsets;
    format.fps = ch.fps;
    format.density = ch.density;
    format.bitrateKbps = kbps;
    return format;
}

void Session::startVideo(ChannelInfo &ch, quint8 channel)
{
    if (ch.started)
        return;
    if (!ch.videoSize.isValid()) {
        fail(tr("no usable video configuration"));
        return;
    }
    ch.sessionId = m_nextSessionId++ & 0xff;
    ch.unacked = 0;
    m_videoSentMs.clear();
    resetVideoFlow();
    MediaStart start;
    start.set_session_id(ch.sessionId);
    start.set_configuration_index(uint32_t(ch.configIndex));
    send(channel, MEDIA_START, start.SerializeAsString());
    ch.started = true;

    QString error;
    if (!m_video->start(videoFormat(ch), &error)) {
        fail(error);
        return;
    }
}

void Session::stopVideo()
{
    resetVideoFlow();
    m_video->stop();
    m_videoCodecConfig.clear();
    if (m_videoChannel >= 0) {
        ChannelInfo &ch = m_channels[quint8(m_videoChannel)];
        if (ch.started && m_phase == Phase::Running)
            send(quint8(m_videoChannel), MEDIA_STOP, MediaStop().SerializeAsString());
        ch.started = false;
        ch.focused = false;
    }
}

void Session::sendVideoConfig(const QByteArray &spsPps)
{
    if (m_videoChannel < 0 || !m_channels[quint8(m_videoChannel)].started)
        return; // a late one from an encoder we already stopped
    // Sent as soon as the encoder has it, focused or not: it belongs to the
    // START, and is resent when the head unit shows us again.
    m_videoCodecConfig = spsPps;
    sendMedia(quint8(m_videoChannel), MEDIA_CODEC_CONFIG, 0, spsPps, false);
}

// Frames that may wait for the head unit to make room before the session
// drops them. A stream that stops encoding when told (setHeadUnitBusy()) has
// only what is inside its encoder to hand over, a frame or two.
static constexpr int kVideoQueueMax = 8;

void Session::sendVideoFrame(const QByteArray &au, quint64, bool keyFrame)
{
    if (m_videoChannel < 0)
        return;
    ChannelInfo &ch = m_channels[quint8(m_videoChannel)];
    // Frames only while the head unit shows us: between START and its focus
    // answer, or under a transient overlay, they're dropped.
    if (!ch.started || !ch.focused)
        return;
    if (m_keyFramePending && !keyFrame)
        return; // after a drop, wait for the next IDR
    if (keyFrame) {
        m_videoKeyMaxBytes = qMax(m_videoKeyMaxBytes, au.size());
        // Nothing before a key frame is needed to show what comes after it.
        m_videoQueue.clear();
    }
    m_keyFramePending = false;
    if (m_videoQueue.isEmpty() && ch.unacked < ch.maxUnacked) {
        ++ch.unacked;
        ++ch.txFrames;
        noteVideoSent(ch);
        sendMedia(quint8(m_videoChannel), MEDIA_DATA, monotonicUs(), au, true);
    } else if (m_videoQueue.size() < kVideoQueueMax) {
        // No room in the car: the frame waits for its acks, in order. A
        // dropped frame would break the chain of frames each built on the
        // one before, and getting a key frame can take the encoder a while
        // (the phone's hardware encoder is started anew for one, at most
        // once a second): a car slow to ack a large key frame got 2 frames
        // a second that way.
        m_videoQueue.append(QueuedFrame{au, keyFrame});
        ++m_videoQueued;
    } else {
        // Far behind: drop what waits and start again from a key frame.
        m_droppedFrames += m_videoQueue.size() + 1;
        ch.drops += m_videoQueue.size() + 1;
        m_videoQueue.clear();
        m_keyFramePending = true;
        m_video->requestKeyFrame();
    }
    setVideoBusy(ch.unacked >= ch.maxUnacked);
}

// For the ack times in the stats. A head unit from protocol 6 on acks
// nothing (its window is unlimited): nothing to time, and nothing kept.
void Session::noteVideoSent(const ChannelInfo &ch)
{
    if (ch.maxUnacked <= 64)
        m_videoSentMs.append(qint64(monotonicUs() / 1000));
}

// After an ack: what waits goes out while the head unit has room.
void Session::sendQueuedVideo(ChannelInfo &ch)
{
    if (!ch.started || !ch.focused) {
        resetVideoFlow();
        return;
    }
    while (!m_videoQueue.isEmpty() && ch.unacked < ch.maxUnacked) {
        const QueuedFrame f = m_videoQueue.takeFirst();
        ++ch.unacked;
        ++ch.txFrames;
        noteVideoSent(ch);
        sendMedia(quint8(m_videoChannel), MEDIA_DATA, monotonicUs(), f.au, true);
    }
    setVideoBusy(ch.unacked >= ch.maxUnacked);
}

void Session::setVideoBusy(bool busy)
{
    if (busy == m_videoBusy)
        return;
    m_videoBusy = busy;
    m_video->setHeadUnitBusy(busy);
}

// Nothing waits, and the stream may draw again (a new stream, or one the
// head unit doesn't show for now). Acks still to come keep counting.
void Session::resetVideoFlow()
{
    m_videoQueue.clear();
    setVideoBusy(false);
}

// --- audio focus (after Autosail's CarAudioFocus) ---------------------------

// Whether the car's focus state, meant for the music, lets it play.
// LOSS_TRANSIENT_CAN_DUCK: the car ducks us (e.g. its own navigation prompt).
static bool mediaAllowed(int state)
{
    return state == AUDIO_FOCUS_STATE_GAIN || state == AUDIO_FOCUS_STATE_GAIN_MEDIA_ONLY
        || state == AUDIO_FOCUS_STATE_GAIN_TRANSIENT || state == AUDIO_FOCUS_STATE_LOSS_TRANSIENT_CAN_DUCK;
}

void Session::requestAudioFocus(int request)
{
    AudioFocusRequest req;
    req.set_request(request);
    m_focusPending.append(FocusRequest{request, qint64(monotonicUs() / 1000)});
    m_focusRequested = request != AUDIO_FOCUS_RELEASE;
    send(0, MSG_AUDIO_FOCUS_REQUEST, req.SerializeAsString());
}

// Which of our requests a notification answers. Cars answer in order, but not
// every request (GAIN while we have it), so one that is long overdue is
// skipped when another waits behind it.
int Session::takeAnsweredFocusRequest(bool unsolicited)
{
    if (unsolicited)
        return 0;
    const qint64 nowMs = qint64(monotonicUs() / 1000);
    while (m_focusPending.size() > 1 && nowMs - m_focusPending.first().sentMs > kFocusAnswerMs)
        m_focusPending.removeFirst();
    return m_focusPending.isEmpty() ? 0 : m_focusPending.takeFirst().request;
}

void Session::onAudioFocus(const QByteArray &body)
{
    AudioFocusNotification n;
    parse(n, body);
    const int state = n.state();
    log(tr("audio focus state %1%2").arg(state).arg(n.unsolicited() ? tr(" (car's own decision)") : QString()));
    const int request = takeAnsweredFocusRequest(n.unsolicited());

    // During a prompt the answer to its request, and the states a car has for
    // passing sounds, are about the voice alone. The music stays as it was: on
    // (lowered, see updateDucking()), as Android Auto does it, or off when the
    // driver listens to something else.
    const bool aboutVoice = m_guidancePlaying
            && (request == AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK
                || state == AUDIO_FOCUS_STATE_GAIN_TRANSIENT
                || state == AUDIO_FOCUS_STATE_GAIN_TRANSIENT_GUIDANCE_ONLY);
    if (state == AUDIO_FOCUS_STATE_LOSS_TRANSIENT) {
        // A call, or the car's own announcement: silence from us.
        m_mediaFocus = false;
        m_guidanceFocus = false;
        // As a prompt's answer it may refuse just the prompt, with nothing to
        // follow: the music then asks for its focus back when the prompt is over.
        if (m_mediaLoss == MediaLoss::None && request != AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK)
            m_mediaLoss = MediaLoss::LostForNow;
    } else if (aboutVoice) {
        m_guidanceFocus = true;
        if (state == AUDIO_FOCUS_STATE_LOSS) {
            // Ford SYNC 4 answers the may-duck request with a plain LOSS: a
            // grant all the same, or the prompt would wait for a GAIN that
            // never comes. It may have closed the music's stream over it.
            m_mediaReopen = true;
            if (!m_syncLossLogged) {
                m_syncLossLogged = true;
                log(tr("head unit answered the navigation prompt with LOSS (as Ford SYNC does): playing it anyway"));
            }
        }
    } else {
        m_mediaFocus = mediaAllowed(state);
        m_mediaLoss = m_mediaFocus ? MediaLoss::None : MediaLoss::Lost;
        m_guidanceFocus = false; // goes by m_mediaFocus
    }
    if (m_mediaPrepared && !m_mediaFocus) {
        // Refused: the phone may have its music back.
        m_mediaPrepared = false;
        m_audio->stop();
    }
    applyMediaFocus();
    pumpGuidance();
}

// Silence ahead of each media stream, see sendAudio(): 128 ms at 48 kHz.
static const int kAudioCushionChunks = 3;

void Session::openMediaAudio(ChannelInfo &ch)
{
    ch.sessionId = m_nextSessionId++ & 0xff;
    ch.unacked = 0;
    MediaStart start;
    start.set_session_id(ch.sessionId);
    start.set_configuration_index(uint32_t(ch.configIndex));
    send(quint8(m_mediaAudioChannel), MEDIA_START, start.SerializeAsString());
    // Raw AAC needs its decoder config first (ADTS frames carry their own).
    if (ch.codec == CODEC_AAC_LC)
        sendMedia(quint8(m_mediaAudioChannel), MEDIA_CODEC_CONFIG, 0,
                  aacAudioSpecificConfig(ch.sampleRate, ch.channels), false);
    ch.started = true;
    m_mediaReopen = false;
    m_audioCushionDue = ch.codec == CODEC_PCM;
    resetAudioTrim();
}

void Session::applyMediaFocus()
{
    if (m_mediaAudioChannel < 0)
        return;
    ChannelInfo &ch = m_channels[quint8(m_mediaAudioChannel)];
    if (!ch.configured || !m_mediaWantsFocus)
        return;
    if (m_mediaFocus && !ch.started) {
        m_mediaPrepared = false;
        openMediaAudio(ch);
        QString error;
        if (!m_audio->start(ch.sampleRate, ch.channels, &error))
            log(tr("audio capture failed: %1").arg(error));
        else
            log(tr("media audio: capturing %1").arg(m_audio->describe()));
    } else if (m_mediaFocus && m_mediaReopen && !m_guidancePlaying) {
        // Focus is back after a prompt the car answered with LOSS: a new
        // stream on the wire. The capture, and the player, never stopped.
        send(quint8(m_mediaAudioChannel), MEDIA_STOP, MediaStop().SerializeAsString());
        openMediaAudio(ch);
        m_mediaGain.fadeIn();
    } else if (!m_mediaFocus && ch.started) {
        m_audio->stop();
        send(quint8(m_mediaAudioChannel), MEDIA_STOP, MediaStop().SerializeAsString());
        ch.started = false;
    }
}

// The music plays on under the navigation voice, lowered. Not for a prompt the
// car keeps waiting: that one isn't heard.
void Session::updateDucking()
{
    const bool duck = m_guidanceChannel >= 0 && m_duckHold.isActive()
            && m_channels[quint8(m_guidanceChannel)].started;
    if (duck == m_ducked)
        return;
    m_ducked = duck;
    m_mediaGain.setTarget(duck ? m_config.guidanceDuckGain : 1.0);
    if (m_mediaAudioChannel >= 0 && isAac(m_channels[quint8(m_mediaAudioChannel)].codec))
        m_audio->setGain(m_mediaGain.target());
}

void Session::sendAudio(const QByteArray &pcm, quint64)
{
    if (m_mediaAudioChannel < 0)
        return;
    ChannelInfo &ch = m_channels[quint8(m_mediaAudioChannel)];
    if (!ch.started)
        return;
    // Audio is ackless from protocol 5.0 on.
    if (m_huMajor < 5 && ch.unacked >= ch.maxUnacked) {
        ++ch.drops;
        return;
    }

    // Latency trim: watch the lowest queue the car holds over each second
    // (ack jitter only raises it briefly); while that stays above the target,
    // drop chunks, at most one in three so the gaps stay short.
    const qint64 nowMs = qint64(monotonicUs() / 1000);
    // The trim drops and pads PCM chunks: not for encoded audio.
    const bool rawPcm = ch.codec == CODEC_PCM;
    if (rawPcm && m_audioSilence.size() != pcm.size())
        m_audioSilence = QByteArray(pcm.size(), '\0');
    if (m_audioCushionDue) {
        // The phone's audio comes in uneven steps (40 ms, now and then 150),
        // and a car that plays from the first chunk on runs dry in the longest
        // one: a pop. Some silence ahead of it, out of the car's own window.
        m_audioCushionDue = false;
        const int cushion = qMin(kAudioCushionChunks, (ch.maxUnacked - ch.unacked) / 3);
        for (int i = 0; i < cushion; ++i) {
            ++ch.unacked;
            ++ch.txFrames;
            ++m_audioSentSinceAck;
            sendMedia(quint8(m_mediaAudioChannel), MEDIA_DATA, monotonicUs(), m_audioSilence, true);
        }
    }
    const bool acking = m_audioLastAckMs && nowMs - m_audioLastAckMs < 1000;
    if (rawPcm && m_audioTargetMs > 0 && !m_audioTrimRefused && ch.sampleRate > 0 && ch.channels > 0) {
        const double chunkMs = 1000.0 * pcm.size() / (2 * ch.channels) / ch.sampleRate;
        const int target = qMax(1, int(m_audioTargetMs / chunkMs + 0.5));
        // A car that plays as audio arrives acks a chunk or two behind, a few
        // more on a WiFi hiccup. One that stopped acking audio for most of a
        // second after a trim, while it went on talking (video acks, pings),
        // stopped its player to refill its buffer: trimming only adds a
        // silence each time, so stop for this session. A stalled link
        // silences everything, and doesn't count.
        if (m_audioTrimmed && m_audioSentSinceAck >= qMax(15, target + 10) && m_rxSinceAudioAck >= 10) {
            m_audioSentSinceAck = -1000000; // once per silence: the next ack resets it
            m_audioToDrop = 0;
            if (++m_audioRefills >= 2) {
                m_audioTrimRefused = true;
                log(tr("media audio: the car refills its audio buffer after a trim, not trimming it"));
            }
        }
        if (!acking || m_audioTrimRefused) {
            // nothing to measure (the car doesn't ack audio, or is refilling)
        } else if (m_audioToDrop > 0) {
            if (++m_audioSinceDrop >= 3) {
                m_audioSinceDrop = 0;
                ++m_audioDropped;
                ++ch.drops;
                m_audioTrimmed = true;
                if (--m_audioToDrop == 0) {
                    log(tr("media audio: dropped %1 chunks (%2 ms) to keep the car's queue near %3 ms")
                            .arg(m_audioDropped).arg(int(m_audioDropped * chunkMs)).arg(int(target * chunkMs)));
                    m_audioWindowMin = -1;
                    m_audioWindowStartMs = nowMs;
                }
                return;
            }
        } else {
            if (m_audioWindowMin < 0 || ch.unacked < m_audioWindowMin)
                m_audioWindowMin = ch.unacked;
            if (!m_audioWindowStartMs)
                m_audioWindowStartMs = nowMs;
            if (nowMs - m_audioWindowStartMs >= 1000) {
                const int level = m_audioWindowMin;
                m_audioWindowMin = -1;
                m_audioWindowStartMs = nowMs;
                if (m_audioBaseline < 0)
                    m_audioBaseline = level;
                if (level > target) {
                    m_audioToDrop = level - target;
                    m_audioDropped = 0;
                    m_audioSinceDrop = 0;
                }
            }
        }
    }
    ++m_audioSentSinceAck;

    ++ch.unacked;
    ++ch.txFrames;
    if (ch.codec == CODEC_AAC_LC_ADTS) {
        sendMedia(quint8(m_mediaAudioChannel), MEDIA_DATA, monotonicUs(),
                  aacAdtsHeader(ch.sampleRate, ch.channels, pcm.size()) + pcm, true);
    } else if (rawPcm && !m_mediaGain.isUnity()) {
        QByteArray lowered = pcm;
        m_mediaGain.apply(lowered, ch.sampleRate, ch.channels);
        sendMedia(quint8(m_mediaAudioChannel), MEDIA_DATA, monotonicUs(), lowered, true);
    } else {
        sendMedia(quint8(m_mediaAudioChannel), MEDIA_DATA, monotonicUs(), pcm, true);
    }
}

void Session::resetAudioTrim()
{
    m_audioLastAckMs = 0;
    m_audioWindowStartMs = 0;
    m_audioWindowMin = -1;
    m_audioBaseline = -1;
    m_audioToDrop = 0;
    m_audioSinceDrop = 0;
    m_audioDropped = 0;
    m_audioTrimmed = false;
    m_audioSentSinceAck = 0;
    // m_audioRefills/m_audioTrimRefused last for the session: it's the car.
}

void Session::setAudioLatencyTarget(int ms)
{
    ms = qMax(0, ms);
    if (ms == m_audioTargetMs)
        return;
    m_audioTargetMs = ms;
    if (ms > 0) {
        // Measure afresh: the baseline is what the car holds without a trim.
        const int baseline = m_audioBaseline;
        const qint64 lastAck = m_audioLastAckMs;
        resetAudioTrim();
        m_audioBaseline = baseline;
        m_audioLastAckMs = lastAck;
        return;
    }
    // Off: give the car back the cushion it had before the trim, in silence.
    m_audioToDrop = 0;
    if (m_mediaAudioChannel < 0 || m_audioBaseline < 0 || m_audioSilence.isEmpty())
        return;
    ChannelInfo &ch = m_channels[quint8(m_mediaAudioChannel)];
    if (!ch.started || ch.codec != CODEC_PCM)
        return;
    int pad = m_audioBaseline - ch.unacked;
    if (m_huMajor < 5)
        pad = qMin(pad, ch.maxUnacked - ch.unacked - 1);
    if (pad <= 0)
        return;
    log(tr("media audio: %1 chunks of silence to restore the car's buffer").arg(pad));
    for (int i = 0; i < pad; ++i) {
        ++ch.unacked;
        ++ch.txFrames;
        sendMedia(quint8(m_mediaAudioChannel), MEDIA_DATA, monotonicUs(), m_audioSilence, true);
    }
    m_audioSentSinceAck += pad;
    m_audioWindowMin = -1;
    m_audioWindowStartMs = 0;
}

// --- navigation voice (Autosail's AudioOut silence gate) ----------------------

// No sample beyond +-8. Every sample counts: at 16 kHz every 4th one of a
// 2 kHz beep is zero.
static bool isSilent(const QByteArray &pcm)
{
    const auto *p = reinterpret_cast<const uchar *>(pcm.constData());
    for (int i = 0; i + 1 < pcm.size(); i += 2) {
        const qint16 s = qint16(p[i] | (p[i + 1] << 8));
        if (s > 8 || s < -8)
            return false;
    }
    return true;
}

void Session::sendGuidance(const QByteArray &pcm, quint64)
{
    if (m_guidanceChannel < 0 || m_phase != Phase::Running || pcm.isEmpty())
        return;
    ChannelInfo &ch = m_channels[quint8(m_guidanceChannel)];
    if (!ch.configured)
        return;
    if (!isSilent(pcm)) {
        m_guidanceSilence.start(); // (re)arm: the prompt ends 3 s after its last sound
        m_duckHold.start();
        if (!m_guidancePlaying) {
            m_guidancePlaying = true;
            m_guidanceFocus = false;
            log(tr("navigation voice: prompt, asking the car to duck its sound"));
            requestAudioFocus(AUDIO_FOCUS_GAIN_TRANSIENT_MAY_DUCK);
        }
        updateDucking();
    }
    if (!m_guidancePlaying)
        return;
    // Hold the newest second at most while the car decides on focus or its
    // window is full; the voice keeps its whole backlog (no live trimming).
    const int bytesPerMs = qMax(1, ch.sampleRate * ch.channels * 2 / 1000);
    m_guidanceQueue.append({ pcm, monotonicUs() });
    m_guidanceQueuedBytes += pcm.size();
    while (m_guidanceQueue.size() > 1 && m_guidanceQueuedBytes > kGuidanceMaxQueuedMs * bytesPerMs) {
        m_guidanceQueuedBytes -= m_guidanceQueue.first().pcm.size();
        m_guidanceQueue.removeFirst();
        ++m_guidanceDropped;
    }
    pumpGuidance();
}

void Session::pumpGuidance()
{
    if (m_guidanceChannel < 0 || !m_guidancePlaying || m_phase != Phase::Running)
        return;
    ChannelInfo &ch = m_channels[quint8(m_guidanceChannel)];
    if (!ch.started) {
        if (!guidanceGranted() || m_guidanceQueue.isEmpty())
            return; // keep the sound until the car grants focus
        ch.sessionId = m_nextSessionId++ & 0xff;
        ch.unacked = 0;
        MediaStart start;
        start.set_session_id(ch.sessionId);
        start.set_configuration_index(uint32_t(ch.configIndex));
        send(quint8(m_guidanceChannel), MEDIA_START, start.SerializeAsString());
        ch.started = true;
        m_guidancePriming = true;
        m_guidancePrime.start();
        updateDucking();
        m_guidanceStreamStartMs = qint64(monotonicUs() / 1000);
        m_guidanceSent = 0;
    } else if (!guidanceGranted()) {
        // Focus lost mid-prompt (a call, the car's own source): close the
        // stream rather than leave it open and starved; a new one starts with
        // a fresh lead if focus comes back while the prompt still sounds.
        stopGuidanceStream();
        clearGuidanceQueue();
        return;
    }
    if (m_guidancePriming) {
        const int bytesPerMs = qMax(1, ch.sampleRate * ch.channels * 2 / 1000);
        if (m_guidanceQueuedBytes < kGuidancePrimeMs * bytesPerMs)
            return;
        m_guidancePriming = false;
        m_guidancePrime.stop();
    }
    // Audio is ackless from protocol 5.0 on; before that, a few chunks beyond
    // the head unit's window, then wait for its acks.
    while (!m_guidanceQueue.isEmpty() && (m_huMajor >= 5 || ch.unacked < ch.maxUnacked + kGuidanceSlack)) {
        const PcmChunk c = m_guidanceQueue.takeFirst();
        m_guidanceQueuedBytes -= c.pcm.size();
        ++ch.unacked;
        ++ch.txFrames;
        ++m_guidanceSent;
        sendMedia(quint8(m_guidanceChannel), MEDIA_DATA, c.timestampUs, c.pcm, true);
    }
}

void Session::endGuidancePrompt()
{
    if (!m_guidancePlaying)
        return;
    if (!m_channels[quint8(m_guidanceChannel)].started)
        log(tr("navigation voice: the car didn't let the prompt play"));
    stopGuidanceStream();
    clearGuidanceQueue();
    m_guidancePlaying = false;
    m_guidanceFocus = false;
    if (m_phase != Phase::Running)
        return;
    // Hand the focus back: to the music if it had it. Not when the driver
    // listens to the radio, which a GAIN would switch off; and while a call has
    // the sound, the car itself gives it back afterwards.
    if (!m_mediaWantsFocus || m_mediaLoss == MediaLoss::Lost) {
        requestAudioFocus(AUDIO_FOCUS_RELEASE);
        m_mediaFocus = false;
    } else if (m_mediaLoss == MediaLoss::None) {
        requestAudioFocus(AUDIO_FOCUS_GAIN);
    }
}

void Session::stopGuidanceStream()
{
    if (m_guidanceChannel < 0)
        return;
    ChannelInfo &ch = m_channels[quint8(m_guidanceChannel)];
    if (!ch.started)
        return;
    ch.started = false;
    m_guidancePriming = false;
    m_guidancePrime.stop();
    updateDucking();
    if (m_phase == Phase::Running)
        send(quint8(m_guidanceChannel), MEDIA_STOP, MediaStop().SerializeAsString());
    log(tr("navigation voice: stream %1 s, %2 chunks sent, %3 dropped")
            .arg((qint64(monotonicUs() / 1000) - m_guidanceStreamStartMs) / 1000.0, 0, 'f', 1)
            .arg(m_guidanceSent).arg(m_guidanceDropped));
    m_guidanceSent = m_guidanceDropped = 0;
}

void Session::clearGuidanceQueue()
{
    m_guidanceQueue.clear();
    m_guidanceQueuedBytes = 0;
}

// --- instrument cluster turn-by-turn -----------------------------------------

// Fill a NavigationDistance with meters + a human display value/unit.
static void navFillDistance(NavigationDistance *d, int meters)
{
    d->set_meters(meters);
    if (meters >= 1000) {
        d->set_display_units(3); // KILOMETERS_P1 (one decimal)
        d->set_display_value(QString::number(meters / 1000.0, 'f', 1).toStdString());
    } else {
        const int rounded = (meters / 10) * 10; // nearest 10 m
        d->set_display_units(1); // METERS
        d->set_display_value(QString::number(rounded).toStdString());
    }
}

void Session::updateNavigation(const NavigationUpdate &update)
{
    m_nav = update;
    onNavUpdated();
}

void Session::onNavUpdated()
{
    if (m_navChannel < 0)
        return;

    if (!m_nav.active) {
        m_navFlush.stop();
        if (m_navActive) {
            sendNavClear();
            m_navActive = false;
            m_lastNavSendMs = 0;
        }
        m_navRerouting = false;
        return;
    }

    // Transition into guidance: announce ACTIVE immediately.
    if (!m_navActive) {
        sendNavStatus(1); // ACTIVE
        m_navActive = true;
        m_navRerouting = false;
        m_lastNavSendMs = 0; // force a guidance push right away
    }

    // Off route: tell the cluster a new route is coming (head units >= 1.6, as
    // Gearhead does). The next guidance update (new route) switches back.
    if (m_nav.rerouting) {
        if (!m_navRerouting && navModernHu()) {
            sendNavStatus(3); // REROUTING
            m_navRerouting = true;
            log(tr("instrument cluster: rerouting"));
        }
        return;
    }
    if (m_navRerouting) {
        sendNavStatus(1); // ACTIVE again, with the new route
        m_navRerouting = false;
        m_lastNavSendMs = 0;
    }

    // Respect the cluster's advertised rate floor, but never drop the newest
    // update: if we are inside the window, send it when the window ends.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 wait = m_lastNavSendMs == 0 ? 0 : m_lastNavSendMs + m_navMinIntervalMs - now;
    if (wait > 0) {
        if (!m_navFlush.isActive())
            m_navFlush.start(int(wait));
        return;
    }
    flushNavGuidance();
}

void Session::flushNavGuidance()
{
    m_navFlush.stop();
    if (m_navChannel < 0 || !m_nav.active || !m_navActive || m_navRerouting)
        return;
    m_lastNavSendMs = QDateTime::currentMSecsSinceEpoch();
    sendNavGuidance();
    sendEnergyForecast();
}

void Session::sendNavStatus(int status)
{
    if (m_navChannel < 0)
        return;
    NavigationStatus st;
    st.set_status(status);
    send(quint8(m_navChannel), NAV_STATUS, st.SerializeAsString());
}

// Guidance ended (arrived / cancelled). STATUS(INACTIVE) alone is not enough on
// some head units: the cluster keeps drawing the last turn it was sent. So first
// overwrite the guidance with empty messages -- a NavigationState with no steps
// and no destination, and a NavigationCurrentPosition with no distances -- and
// only then report INACTIVE.
void Session::sendNavClear()
{
    if (m_navChannel < 0)
        return;
    send(quint8(m_navChannel), NAV_STATE, NavigationState().SerializeAsString());
    send(quint8(m_navChannel), NAV_CURRENT_POSITION, NavigationCurrentPosition().SerializeAsString());
    sendNavStatus(2); // INACTIVE
    log(tr("navigation ended: cleared instrument cluster guidance"));
}

// Legacy NextTurnEnum + turn side from a NavigationType (richer than the
// QtLocation direction: knows roundabouts, forks, ramps, merges, arrival).
static int navLegacyEventFromType(int t)
{
    switch (t) {
    case 1:                          return 1;  // DEPART
    case 2:                          return 2;  // NAME_CHANGE
    case 3: case 4: case 5: case 6:  return 3;  // keep / slight -> SLIGHT_TURN
    case 7: case 8:                  return 4;  // TURN
    case 9: case 10:                 return 5;  // SHARP_TURN
    case 11: case 12:                return 6;  // U_TURN
    case 25: case 26:                return 9;  // FORK
    case 27: case 28: case 29:       return 10; // MERGE
    case 30:                         return 11; // ROUNDABOUT_ENTER
    case 31:                         return 12; // ROUNDABOUT_EXIT
    case 32: case 33: case 34: case 35: return 13; // ROUNDABOUT_ENTER_AND_EXIT
    case 37:                         return 16; // FERRY_BOAT
    case 38:                         return 17; // FERRY_TRAIN
    case 39: case 40: case 41: case 42: return 19; // DESTINATION
    default:
        if (t >= 13 && t <= 20) return 7;  // ON_RAMP
        if (t >= 21 && t <= 24) return 8;  // OFF_RAMP
        return 14;                         // STRAIGHT
    }
}

static int navTurnSideFromType(int t)
{
    switch (t) {
    case 3: case 5: case 7: case 9: case 11: case 13: case 15: case 17: case 19:
    case 21: case 23: case 25: case 27: case 41: case 32: case 33:
        return 1; // LEFT (clockwise roundabouts drive on the left)
    case 4: case 6: case 8: case 10: case 12: case 14: case 16: case 18: case 20:
    case 22: case 24: case 26: case 28: case 42: case 34: case 35:
        return 2; // RIGHT
    default:
        return 3; // UNSPECIFIED
    }
}

// Bend of a NavigationType in degrees (0 = straight, + = right), for the arrow.
static int navTurnAngle(int t)
{
    switch (t) {
    case 5: case 13: case 21: case 3: case 25: case 27: return -45;
    case 6: case 14: case 22: case 4: case 26: case 28: return 45;
    case 7: case 15: case 23: return -90;
    case 8: case 16: case 24: return 90;
    case 9: case 17: return -135;
    case 10: case 18: return 135;
    default: return 0;
    }
}

// White-on-transparent turn arrow PNG for head units whose cluster wants
// images (NavigationStatusService type IMAGE) in the legacy turn event.
static QByteArray navTurnImage(int type, int exitNo, int w, int h)
{
    if (w <= 0 || h <= 0) { w = 128; h = 128; }
    QImage img(w, h, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal s = qMin(w, h);
    QPen pen(Qt::white, s * 0.12, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.translate(w / 2.0, h / 2.0);
    auto head = [&](QPointF tip, qreal deg) {        // filled arrowhead at tip
        p.save();
        p.translate(tip);
        p.rotate(deg);
        QPainterPath a;
        a.moveTo(0, -s * 0.16);
        a.lineTo(s * 0.16, s * 0.04);
        a.lineTo(-s * 0.16, s * 0.04);
        a.closeSubpath();
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::white);
        p.drawPath(a);
        p.restore();
    };
    const bool dest = type >= 39 && type <= 42;
    const bool round = type >= 30 && type <= 35;
    const bool uturn = type == 11 || type == 12 || type == 19 || type == 20;
    if (dest) {                                      // destination: ring + dot
        p.drawEllipse(QPointF(0, -s * 0.05), s * 0.22, s * 0.22);
        p.setBrush(Qt::white);
        p.drawEllipse(QPointF(0, -s * 0.05), s * 0.06, s * 0.06);
    } else if (round) {                              // roundabout: ring, stem, exit #
        p.drawEllipse(QPointF(0, -s * 0.08), s * 0.18, s * 0.18);
        p.drawLine(QPointF(0, s * 0.42), QPointF(0, s * 0.10));
        if (exitNo > 0) {
            QFont f = p.font();
            f.setPixelSize(int(s * 0.2));
            f.setBold(true);
            p.setFont(f);
            p.drawText(QRectF(-s * 0.18, -s * 0.26, s * 0.36, s * 0.36), Qt::AlignCenter,
                       QString::number(exitNo));
        }
    } else if (uturn) {                              // U-turn hook
        const qreal dx = (type == 11 || type == 19) ? -1 : 1;
        QPainterPath u;
        u.moveTo(s * 0.15 * -dx, s * 0.40);
        u.lineTo(s * 0.15 * -dx, -s * 0.10);
        u.arcTo(QRectF(-s * 0.15, -s * 0.25, s * 0.30, s * 0.30), dx < 0 ? 0 : 180, dx < 0 ? 180 : -180);
        u.lineTo(s * 0.15 * dx, s * 0.10);
        p.drawPath(u);
        head(QPointF(s * 0.15 * dx, s * 0.22), 180);
    } else {                                         // stem up, then bend by angle
        const qreal deg = navTurnAngle(type);
        // Sharp turns bend back down: raise the knee and shift the stem away
        // from the turn so the arrowhead has room.
        const bool sharp = qAbs(deg) > 90;
        const QPointF knee(sharp ? (deg > 0 ? -s * 0.14 : s * 0.14) : 0, sharp ? -s * 0.18 : s * 0.02);
        p.drawLine(QPointF(knee.x(), s * 0.42), knee);
        const qreal rad = qDegreesToRadians(deg);
        const qreal len = s * 0.28;
        const QPointF tip(knee.x() + len * qSin(rad), knee.y() - len * qCos(rad));
        p.drawLine(knee, tip);
        head(tip, deg);
    }
    p.end();
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return png;
}

void Session::sendNavGuidance()
{
    if (m_navChannel < 0)
        return;

    const std::string road = m_nav.road.toStdString();
    const std::string instr = m_nav.instruction.toStdString();
    const int stepM = qMax(0, m_nav.stepMeters);
    const int remM = qMax(0, m_nav.remainingMeters);
    const QVector<NavigationUpdate::Step> &upcoming = m_nav.steps;
    const int firstType = upcoming.isEmpty() ? int(NavStraight) : upcoming.first().type;
    const int firstExit = upcoming.isEmpty() ? 0 : upcoming.first().roundaboutExit;

    // Head units on protocol >= 1.6 get the modern STATE + CURRENT_POSITION,
    // older ones only the legacy TURN/DISTANCE pair -- exactly what Gearhead
    // does. (Sending both confuses some clusters, e.g. stale turns.)
    if (navModernHu()) {
        // NavigationState: the next up-to-3 maneuvers (+ lanes) and destination.
        NavigationState state;
        if (upcoming.isEmpty()) {
            NavigationStep *step = state.add_steps();
            step->mutable_maneuver()->set_type(NavStraight);
            if (!instr.empty())
                step->mutable_cue()->add_alternate_text(instr);
        }
        for (int i = 0; i < upcoming.size() && i < 3; ++i) {
            const NavigationUpdate::Step &u = upcoming.at(i);
            NavigationStep *step = state.add_steps();
            NavigationManeuver *m = step->mutable_maneuver();
            m->set_type(u.type);
            if (u.roundaboutExit > 0)
                m->set_roundabout_exit_number(u.roundaboutExit);
            if (!u.road.isEmpty())
                step->mutable_road()->set_name(u.road.toStdString());
            if (!u.text.isEmpty())
                step->mutable_cue()->add_alternate_text(u.text.toStdString());
            for (const QVector<NavigationUpdate::LaneDirection> &lv : u.lanes) {
                NavigationLane *lane = step->add_lanes();
                for (const NavigationUpdate::LaneDirection &d : lv) {
                    NavigationLaneDirection *ld = lane->add_lane_directions();
                    ld->set_shape(d.shape);
                    ld->set_is_highlighted(d.highlighted);
                }
            }
        }
        if (!m_nav.destination.isEmpty())
            state.add_destinations()->set_address(m_nav.destination.toStdString());
        send(quint8(m_navChannel), NAV_STATE, state.SerializeAsString());

        // NavigationCurrentPosition: distance to next step + to destination.
        NavigationCurrentPosition pos;
        navFillDistance(pos.mutable_step_distance()->mutable_distance(), stepM);
        if (remM > 0) {
            NavigationDestinationDistance *dd = pos.add_destination_distances();
            navFillDistance(dd->mutable_distance(), remM);
            if (m_nav.remainingSeconds > 0)
                dd->set_time_to_arrival_seconds(m_nav.remainingSeconds);
            if (!m_nav.eta.isEmpty())
                dd->set_estimated_time_at_arrival(m_nav.eta.toStdString());
        }
        if (!road.empty())
            pos.mutable_current_road()->set_name(road);
        send(quint8(m_navChannel), NAV_CURRENT_POSITION, pos.SerializeAsString());
        return;
    }

    // Legacy pair for head units older than 1.6.
    NavigationNextTurnEvent turn;
    turn.set_road(instr.empty() ? road : instr);
    turn.set_turn_side(navTurnSideFromType(firstType));
    turn.set_event(navLegacyEventFromType(firstType));
    if (firstExit > 0)
        turn.set_turn_number(firstExit);
    if (m_navWantsImages) {
        const QByteArray png = navTurnImage(firstType, firstExit, m_navImgW, m_navImgH);
        turn.set_image(png.constData(), size_t(png.size()));
    }
    send(quint8(m_navChannel), NAV_TURN_EVENT, turn.SerializeAsString());

    NavigationNextTurnDistanceEvent dist;
    dist.set_distance_meters(stepM);
    dist.set_time_to_turn_seconds(0);
    if (stepM >= 1000) {
        dist.set_display_distance_unit(3); // KILOMETERS_P1
        dist.set_display_distance_e3(int(qRound(stepM / 1000.0 * 10) * 100)); // 0.1 km * 1000
    } else {
        const int rounded = (stepM / 10) * 10;
        dist.set_display_distance_unit(1); // METERS
        dist.set_display_distance_e3(rounded * 1000);
    }
    send(quint8(m_navChannel), NAV_DISTANCE_EVENT, dist.SerializeAsString());
}

// EV battery forecast to the cluster (what Google Maps pushes as
// VehicleEnergyForecast). AAP has no battery capacity, and the forecast is in
// Wh, so it needs the capacity the user entered in the phone app. The arrival
// energy comes from the car's own range (which embeds its consumption model):
//   arrival = capacity * SoC% * (range - distanceToGo) / range
void Session::sendEnergyForecast()
{
    if (m_navChannel < 0 || !m_evCar)
        return;
    const double capKwh = m_batteryKwh;
    QString why;
    if (!energyForecastHu())
        why = tr("head unit protocol %1.%2 is too old (Google needs 5.1+)").arg(m_huMajor).arg(m_huMinor);
    else if (capKwh <= 0)
        why = tr("no battery capacity set in the phone app");
    else if (m_fuelPct < 0 || m_fuelRangeKm <= 0)
        why = tr("the car hasn't reported charge level and range yet");
    if (!why.isEmpty()) {
        if (!m_forecastLogged) {
            m_forecastLogged = true;
            log(tr("instrument cluster: no battery forecast — %1").arg(why));
        }
        return;
    }
    const int remM = qMax(0, m_nav.remainingMeters);
    const double rangeM = m_fuelRangeKm * 1000.0;
    const double nowWh = capKwh * 1000.0 * m_fuelPct / 100.0;
    const double arrivalWh = qMax(0.0, nowWh * (rangeM - remM) / rangeM);

    VehicleEnergyForecast fc;
    EnergyAtDistance *next = fc.mutable_energy_at_next_stop();
    next->set_distance_meters(remM);
    next->set_arrival_battery_energy_wh(int(qRound(arrivalWh)));
    if (m_nav.remainingSeconds > 0)
        next->set_time_to_arrival_seconds(m_nav.remainingSeconds);
    EnergyAtDistance *empty = fc.mutable_distance_to_empty();
    empty->set_distance_meters(int(rangeM));
    empty->set_arrival_battery_energy_wh(0);

    NavigationVehicleEnergyForecast msg;
    const std::string body = fc.SerializeAsString();
    msg.set_forecast(body);
    send(quint8(m_navChannel), NAV_ENERGY_FORECAST, msg.SerializeAsString());
    if (!m_forecastSentLogged) {
        m_forecastSentLogged = true;
        log(tr("instrument cluster: sending battery forecast (%1 Wh at arrival, %2 kWh pack)")
                .arg(qRound(arrivalWh)).arg(capKwh));
    }
}

void Session::onInput(const ChannelInfo &ch, const QByteArray &body)
{
    InputReport report;
    if (!parse(report, body))
        return;

    if (report.has_key_event()) {
        for (const Key &k : report.key_event().keys())
            dispatchKey(k.keycode(), k.down(), k.longpress());
    }

    // Rotary/knob/scroll-wheel steps. Many head units (and some steering wheels)
    // deliver track-skip and tuning here instead of as discrete key presses, so
    // this field being unparsed previously made those buttons do nothing at all.
    if (report.has_relative_event()) {
        for (const Rel &r : report.relative_event().data())
            dispatchRelative(r.keycode(), r.delta());
    }
    if (report.has_absolute_event()) {
        for (const Abs &a : report.absolute_event().data())
            log(tr("HU absolute event: keycode=%1 value=%2").arg(a.keycode()).arg(a.value()));
    }

    if (!report.has_touch_event())
        return;
    const TouchEvent &t = report.touch_event();
    if (t.pointers_size() == 0)
        return;
    if (m_videoChannel < 0)
        return;
    const ChannelInfo &video = m_channels[quint8(m_videoChannel)];
    // The application draws its UI at contentRect, so a frame-space point
    // lands on the matching UI pixel. How the head unit's coordinates map
    // there: touchmapper.h.
    const QRect content = video.contentRect.isValid() ? video.contentRect
                                                      : QRect(QPoint(), video.videoSize);
    if (m_touch.isNull()) {
        QList<QSize> frames;
        for (const VideoMode &mode : video.videoModes)
            frames.append(mode.size);
        m_touch = TouchMapper(ch.touchSize, video.videoSize, content, m_adjust.touch, frames);
    }
    // Every pointer teaches the mapper before any is mapped.
    for (const Pointer &q : t.pointers()) {
        if (m_touch.observe(q.x(), q.y()))
            log(tr("touch (%1,%2) is outside what the %3x%4 panel suggested: now mapping from %5x%6")
                    .arg(q.x()).arg(q.y()).arg(ch.touchSize.width()).arg(ch.touchSize.height())
                    .arg(m_touch.sourceWidth()).arg(m_touch.sourceHeight()));
    }
    // Single touch: follow the pointer the action refers to.
    const int idx = qBound(0, int(t.action_index()), t.pointers_size() - 1);
    const Pointer &p = t.pointers(idx);
    const QPointF pos = m_touch.map(p.x(), p.y());

    switch (t.action()) {
    case TOUCH_DOWN:
        log(tr("touch down raw(%1,%2) panel=%3x%4 src=%5x%6 content=%7,%8 %9x%10 -> (%11,%12)")
                .arg(p.x()).arg(p.y()).arg(ch.touchSize.width()).arg(ch.touchSize.height())
                .arg(m_touch.sourceWidth()).arg(m_touch.sourceHeight())
                .arg(content.x()).arg(content.y())
                .arg(content.width()).arg(content.height())
                .arg(int(pos.x())).arg(int(pos.y())));
        emit touch(TouchDown, pos);
        break;
    case TOUCH_UP:
        emit touch(TouchUp, pos);
        break;
    case TOUCH_MOVE:
        emit touch(TouchMove, pos);
        break;
    default:
        break; // multi touch not mapped yet
    }
}

// Map an Android keycode from a steering-wheel / hardware button to a semantic
// action and route it. Media/nav actions are emitted for the application to hand
// to the chosen apps; the voice button toggles the microphone.
void Session::dispatchKey(quint32 keycode, bool down, bool longpress)
{
    // Rotary controller arrives as a relative value; report direction on the
    // metastate-less event. We only surface it as nav scroll for now.
    if (keycode == 65536) {
        emit navKey(QStringLiteral("rotary"));
        return;
    }
    if (!down) // act on press; ignore the matching release (except where noted)
        return;

    QString media, nav;
    switch (keycode) {
    case 231: // VOICE_ASSIST -> push-to-talk: toggle the microphone
    case 84:  // SEARCH (some wheels map voice here)
        // A long press comes as a second "down" while the button is held:
        // it must not close what the first one opened.
        if (longpress && m_micOn)
            return;
        if (!m_config.voiceKeyOpensMicrophone) {
            log(tr("voice button (the microphone stays closed)"));
            emit voiceRequested(true);
            return;
        }
        requestMicrophone(!m_micOn);
        emit voiceRequested(m_micOn);
        log(tr("voice button -> microphone %1").arg(m_micOn ? "on" : "off"));
        return;
    case 85: case 79: media = QStringLiteral("play-pause"); break;
    case 126: media = QStringLiteral("play"); break;
    case 127: media = QStringLiteral("pause"); break;
    case 86:  media = QStringLiteral("stop"); break;
    case 87:  media = QStringLiteral("next"); break;
    case 88:  media = QStringLiteral("prev"); break;
    case 90:  media = QStringLiteral("ff"); break;
    case 89:  media = QStringLiteral("rew"); break;
    case 4:   nav = QStringLiteral("back"); break;
    case 3:   nav = QStringLiteral("home"); break;
    case 82:  nav = QStringLiteral("menu"); break;
    case 19:  nav = QStringLiteral("up"); break;
    case 20:  nav = QStringLiteral("down"); break;
    case 21:  nav = QStringLiteral("left"); break;
    case 22:  nav = QStringLiteral("right"); break;
    case 23:  nav = QStringLiteral("select"); break;
    case 5:   log(tr("CALL button -> answer")); emit phoneAnswer(); return;   // KEYCODE_CALL
    case 6:   log(tr("ENDCALL button -> reject/hang up")); emit phoneReject(); return; // KEYCODE_ENDCALL
    default:
        log(tr("unmapped key %1").arg(keycode));
        return;
    }

    if (!media.isEmpty()) {
        if (longpress)
            media += QStringLiteral("-long");
        log(tr("media key: %1").arg(media));
        emit mediaKey(media);
    } else {
        log(tr("nav key: %1").arg(nav));
        emit navKey(nav);
    }
}

// A rotary/knob/scroll step from the head unit (InputReport.relative_event). We
// log every one so a car test reveals exactly what a given control emits, then
// map it to a track skip — the user's wheel "change song" control. One skip per
// event (direction from the sign); magnitude is ignored so a multi-detent knob
// can't skip a whole album at once.
void Session::dispatchRelative(quint32 keycode, int delta)
{
    log(tr("HU relative event: keycode=%1 delta=%2").arg(keycode).arg(delta));
    if (delta == 0)
        return;
    emit mediaKey(delta > 0 ? QStringLiteral("next") : QStringLiteral("prev"));
}

bool Session::setMicrophone(bool open)
{
    if (m_phase != Phase::Running || m_micChannel < 0)
        return false;
    if (open != m_micOn)
        log(tr("application -> microphone %1").arg(open ? "on" : "off"));
    requestMicrophone(open);
    return true;
}

// Open or close the car microphone. On open we send MICROPHONE_REQUEST and arm
// the receiver; PCM then arrives as DATA on the mic channel.
void Session::requestMicrophone(bool on)
{
    if (m_micChannel < 0) {
        log(tr("no microphone offered by this head unit"));
        return;
    }
    if (on == m_micOn)
        return;
    MicrophoneRequest req;
    req.set_open(on);
    req.set_anc_enabled(false);
    req.set_ec_enabled(false);
    req.set_max_unacked(2);
    send(quint8(m_micChannel), MEDIA_MICROPHONE_REQUEST, req.SerializeAsString());
    m_micOn = on;
    if (on && m_config.microphoneMaxMs > 0)
        m_micLimit.start(m_config.microphoneMaxMs);
    else
        m_micLimit.stop();
    if (!on)
        endMicrophone();
}

void Session::endMicrophone()
{
    if (!m_micStreaming)
        return;
    m_micStreaming = false;
    emit microphoneStopped();
}

void Session::onMicResponse(ChannelInfo &ch, const QByteArray &body)
{
    MicrophoneResponse resp;
    parse(resp, body);
    if (resp.status() != STATUS_SUCCESS && resp.status() != 0) {
        log(tr("microphone request refused (status %1)").arg(resp.status()));
        m_micOn = false;
        return;
    }
    ch.sessionId = resp.session_id();
    ch.unacked = 0;
    if (m_micOn) {
        endMicrophone();
        log(tr("microphone open (%1 Hz x%2)").arg(ch.sampleRate).arg(ch.channels));
        m_micStreaming = true;
        emit microphoneStarted(ch.sampleRate, ch.channels);
    } else {
        endMicrophone();
        log(tr("microphone closed"));
    }
}

void Session::onMicData(ChannelInfo &ch, quint8 channel, const Message &msg)
{
    QByteArray payload = msg.body();
    // DATA is [u64 BE timestamp us][PCM]; drop the timestamp prefix if present.
    if (payload.size() >= 8)
        payload = payload.mid(8);
    if (m_micStreaming)
        emit microphoneData(payload);

    // Acknowledge so the HU keeps streaming (ackless HUs ignore it, but cheap).
    ++ch.unacked;
    MediaAck ack;
    ack.set_session_id(ch.sessionId);
    ack.set_ack(ch.unacked);
    send(channel, MEDIA_ACK, ack.SerializeAsString());
    ch.unacked = 0;
}

void Session::onSensorBatch(const QByteArray &body)
{
    SensorBatch batch;
    parse(batch, body);
    if (batch.night_mode_size() > 0)
        emit nightMode(batch.night_mode(batch.night_mode_size() - 1).night_mode());
    if (batch.driving_status_size() > 0) {
        const int status = batch.driving_status(batch.driving_status_size() - 1).status();
        log(tr("driving status %1").arg(status));
        emit drivingStatus(status);
    }
    if (batch.location_size() > 0) {
        const LocationData &l = batch.location(batch.location_size() - 1);
        CarLocation loc;
        loc.latitude = l.latitude_e7() / 1e7;
        loc.longitude = l.longitude_e7() / 1e7;
        if (l.has_accuracy_e3())
            loc.accuracy = l.accuracy_e3() / 1000.0;
        if (l.has_speed_e3())
            loc.speed = qMax(0, l.speed_e3()) / 1000.0;
        if (l.has_bearing_e6()) {
            loc.bearing = std::fmod(l.bearing_e6() / 1e6, 360.0);
            if (loc.bearing < 0)
                loc.bearing += 360.0;
        }
        // 0, 0 is what a receiver without a fix reports.
        const bool valid = l.has_latitude_e7() && l.has_longitude_e7()
                && (l.latitude_e7() != 0 || l.longitude_e7() != 0)
                && qAbs(loc.latitude) <= 90.0 && qAbs(loc.longitude) <= 180.0;
        if (valid && !m_locationLogged) {
            m_locationLogged = true;
            log(tr("the car reports its position (%1, %2, %3)") // never the position itself
                    .arg(loc.accuracy >= 0 ? tr("accuracy %1 m").arg(loc.accuracy, 0, 'f', 1) : tr("no accuracy"),
                         loc.speed >= 0 ? tr("with speed") : tr("no speed"),
                         loc.bearing >= 0 ? tr("with heading") : tr("no heading")));
        }
        if (valid)
            emit carLocation(loc);
    }
    if (batch.speed_size() > 0 && batch.speed(batch.speed_size() - 1).has_speed_e3()) {
        if (!m_speedLogged) {
            m_speedLogged = true;
            log(tr("the car reports its speed"));
        }
        emit carSpeed(batch.speed(batch.speed_size() - 1).speed_e3() / 1000.0);
    }
    if (batch.fuel_size() > 0) {
        const FuelData &f = batch.fuel(batch.fuel_size() - 1);
        const int pct = f.has_fuel_level() ? f.fuel_level() : -1;
        const int rangeKm = f.has_range() ? f.range() : -1;
        log(tr("car %1: %2%% , range %3 km%4")
                .arg(m_evCar ? tr("battery") : tr("fuel"))
                .arg(pct).arg(rangeKm)
                .arg(f.low_fuel_warning() ? tr(" (LOW)") : QString()));
        m_fuelPct = pct;
        m_fuelRangeKm = rangeKm;
        emit energyStatus(pct, rangeKm, m_evCar, f.low_fuel_warning());
    }
}

} // namespace carfish
