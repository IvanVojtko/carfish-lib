#pragma once

#include <QByteArray>
#include <QObject>
#include <QRect>
#include <QSize>
#include <QString>

// The media the application supplies to a Session. The library does the
// protocol (channel setup, focus, flow control, timestamps); the application
// does the rendering, encoding and audio capture, which are platform specific.
namespace carfish {

// The video mode the head unit chose, handed to VideoStream::start().
struct VideoFormat {
    QSize size;           // encoded frame size (one of the AAP resolutions)
    QRect contentRect;    // the part of the frame the head unit shows (frame minus its margins)
    int fps = 30;         // frames per second to produce
    int density = 160;    // the head unit's dpi, for UI sizing
    int bitrateKbps = 0;  // suggested encoder bitrate (the stock phone's heuristic)
};

// Supplies the projected video: renders the car UI at VideoFormat::size and
// encodes it as H.264 Constrained Baseline, Annex-B.
//
// Emit codecConfig() once with the SPS+PPS NAL units (Annex-B, start codes
// included) before the first frame, then frame() for every access unit. The
// session drops frames while the head unit has too many unacknowledged ones
// and then calls requestKeyFrame(); the next frame() should be an IDR.
class VideoStream : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    ~VideoStream() override = default;

    virtual bool start(const VideoFormat &format, QString *error) = 0;
    virtual void stop() = 0;
    virtual void requestKeyFrame() = 0;

signals:
    void codecConfig(const QByteArray &spsPps);
    void frame(const QByteArray &accessUnit, quint64 timestampUs, bool keyFrame);
    // A line for the session log (encoder chosen, pipeline errors, ...).
    void log(const QString &line);
};

// Supplies the media audio (music etc.): interleaved signed 16-bit little-
// endian PCM at the rate and channel count the head unit asked for (normally
// 48 kHz stereo). The session starts it when the head unit grants audio focus
// and stops it when focus is lost. Chunks of 2048 frames match the stock phone.
//
// The same interface supplies the navigation voice (Session::setGuidanceStream(),
// normally 16 kHz mono): that stream is started when the guidance channel is
// configured and runs until the session ends; the session sends it to the car
// only while it is not silent.
class AudioStream : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    ~AudioStream() override = default;

    virtual bool start(int sampleRate, int channels, QString *error) = 0;
    virtual void stop() = 0;
    // What is being captured, for the log (e.g. a PulseAudio source name).
    virtual QString describe() const { return QString(); }

signals:
    void pcm(const QByteArray &data, quint64 timestampUs);
    void log(const QString &line);
};

} // namespace carfish
