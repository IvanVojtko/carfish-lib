#pragma once

#include <QByteArray>
#include <QImage>
#include <QMargins>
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
    // Inside contentRect, the strips the head unit draws over (its own status
    // bar, a rounded corner, ...). Keep the UI clear of them: lay it out in
    // contentRect.marginsRemoved(contentInsets). Touch still covers all of
    // contentRect, so a UI laid out there gets the matching touches.
    QMargins contentInsets;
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
    // The head unit changed contentRect/contentInsets of the running stream
    // (size and fps stay the same): lay the UI out again. Optional.
    virtual void updateLayout(const VideoFormat &format) { Q_UNUSED(format) }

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

// The picture the head unit asked for, handed to ScreenStream::start().
struct ScreenFormat {
    QSize size;                 // the framebuffer the car was told about: render exactly this
    // The image format that goes on the wire with the least work: RGB16 when
    // the car chose RGB 565, RGB32 otherwise. Other formats are converted.
    QImage::Format imageFormat = QImage::Format_RGB32;
    QSize displayPixels;        // the car's own area for the picture (null = unknown)
    QSize displayMillimetres;   // its physical size (null = unknown), for UI sizing
};

// Supplies the projected screen of a MirrorLinkSession as plain images:
// MirrorLink carries uncompressed pixels (VNC), so there is no encoder.
//
// Emit frame() whenever the picture changes, with the whole image and the
// rectangle that changed since the previous frame (a null rectangle = all of
// it). The session keeps the last image and sends the car what it asks for,
// at the car's pace; frames the car has no time for are merged, not queued.
class ScreenStream : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    ~ScreenStream() override = default;

    virtual bool start(const ScreenFormat &format, QString *error) = 0;
    virtual void stop() = 0;

signals:
    void frame(const QImage &image, const QRect &changed);
    // A line for the session log.
    void log(const QString &line);
};

} // namespace carfish
