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
// included) before the first frame, then frame() for every access unit.
//
// Flow control: the head unit takes only a few unacknowledged frames. While
// it holds all it takes, the session calls setHeadUnitBusy(true): make no new
// frames until setHeadUnitBusy(false). What the encoder already has inside
// still goes to frame(), and the session queues it and sends it in order as
// acks come. Only when that queue grows past a few frames (a stream that
// keeps encoding) does the session drop frames; it then calls
// requestKeyFrame(), waits for the next IDR and sends that.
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
    // See above. Every start() begins not busy. Optional, but a stream that
    // goes on encoding loses frames to the queue limit, and each loss costs a
    // key frame.
    virtual void setHeadUnitBusy(bool busy) { Q_UNUSED(busy) }

signals:
    void codecConfig(const QByteArray &spsPps);
    void frame(const QByteArray &accessUnit, quint64 timestampUs, bool keyFrame);
    // A line for the session log (encoder chosen, pipeline errors, ...).
    void log(const QString &line);
};

// What an AudioStream emits through pcm().
enum class AudioCodec {
    Pcm, // interleaved signed 16-bit little-endian PCM
    Aac, // AAC-LC: one raw access unit (1024 frames) per pcm() call, no ADTS
         // header; the session adds the header or the codec config the car needs
};

// Supplies the media audio (music etc.): interleaved signed 16-bit little-
// endian PCM at the rate and channel count the head unit asked for (normally
// 48 kHz stereo). The session starts it when the head unit grants audio focus
// and stops it when focus is lost. Chunks of 2048 frames match the stock phone.
//
// A head unit names one codec for its media audio. Most take PCM; one that
// asks for AAC gets it only from a stream that can encode it: the session
// calls setCodec() before start(), and falls back to PCM when it says no.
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
    // The session has asked the car for audio focus: start() with the same
    // format follows when the car grants it (0 to 2 s), stop() when it does
    // not. Emit no pcm() before start(). For a stream that needs time to get
    // going, or that should go quiet on the phone by then.
    virtual void prepare(int sampleRate, int channels) { Q_UNUSED(sampleRate) Q_UNUSED(channels) }
    // What is being captured, for the log (e.g. a PulseAudio source name).
    virtual QString describe() const { return QString(); }
    // Produce this codec from the next start() on; false if it can't (the
    // stream then stays as it was). PCM must always be accepted.
    virtual bool setCodec(AudioCodec codec) { return codec == AudioCodec::Pcm; }
    // Play at this volume (0..1) from now on: the session lowers the music
    // while the navigation voice speaks. Only for a stream that emits encoded
    // audio (PcmGain does the work, before the encoder); PCM the session
    // scales itself. Without it that car's music stays at full volume.
    virtual void setGain(double gain) { Q_UNUSED(gain) }

signals:
    // PCM chunks, or AAC access units after setCodec(AudioCodec::Aac).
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
