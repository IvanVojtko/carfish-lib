#pragma once

#include "cryptor.h"
#include "framer.h"
#include "navigation.h"
#include "streams.h"

#include <QHash>
#include <QImage>
#include <QObject>
#include <QPair>
#include <QPointF>
#include <QRect>
#include <QSet>
#include <QSize>
#include <QTimer>
#include <QVector>

#include <string>

namespace carfish {

class Transport;

// One Android Auto session from the phone's point of view:
//   HU  VERSION_REQUEST        -> phone VERSION_RESPONSE (1.7, or 6.1 for newer HUs)
//   HU  SSL records (client)   <-> phone SSL records (server)
//   HU  AUTH_COMPLETE          -> encryption on, phone SERVICE_DISCOVERY_REQUEST
//   HU  SERVICE_DISCOVERY_RESP -> phone opens the channels it uses
//   video: SETUP -> CONFIG -> VIDEO_FOCUS_REQUEST -> NOTIFICATION -> START,
//          CODEC_CONFIG, DATA... <- ACK
//
// The application supplies the transport (USB, TCP), a VideoStream (and
// optionally an AudioStream) and reacts to the signals (touch, keys, sensors,
// microphone). See docs/integration.md.
class Session : public QObject
{
    Q_OBJECT
public:
    struct Config {
        // TLS identity (PEM): the leaf certificate followed by its chain, and
        // its private key. Never bundled; see docs/security.md.
        QString certPath;
        QString keyPath;
        // Identity in the service discovery request (head units >= 1.6).
        QString label = QStringLiteral("carfish-lib");
        QString deviceName = QStringLiteral("Linux");
        // Head units older than protocol 1.6 get the stock phone's exact
        // request: label "Android", "Manufacturer Model" and the icon as
        // 32/64/128 px PNGs. Empty model = NAME from /etc/hw-release, else
        // deviceName; null icon = a plain blue disc.
        QString manufacturerModel;
        QImage icon;
    };

    enum TouchAction { TouchDown, TouchUp, TouchMove };
    Q_ENUM(TouchAction)

    // PhoneStatus call states for updateCall().
    enum CallState { CallInCall = 1, CallOnHold = 2, CallInactive = 3, CallIncoming = 4,
                     CallConferenced = 5, CallMuted = 6 };
    Q_ENUM(CallState)

    // MediaPlaybackStatus states for updateMediaStatus().
    enum PlaybackState { PlaybackNone = 0, PlaybackStopped = 1, PlaybackPlaying = 2, PlaybackPaused = 3 };
    Q_ENUM(PlaybackState)

    // The session takes ownership of the streams (they become its children).
    // video is required (a head unit without a video sink is refused); audio
    // may be null, then no media audio channel is opened. The navigation voice
    // is a second, optional stream: see setGuidanceStream().
    Session(Transport *transport, const Config &config, VideoStream *video,
            AudioStream *audio = nullptr, QObject *parent = nullptr);
    ~Session() override;

    // Navigation voice for the head unit's guidance channel (usually 16 kHz
    // mono). Optional; call before start(). The session takes ownership. The
    // stream is started once the channel is configured and runs for the whole
    // session: emit silence (or nothing) between prompts. The session gates it
    // itself: on sound it asks the car for transient (ducking) focus and holds
    // up to 1 s of audio until the car grants it; after 3 s of silence it
    // closes the channel and hands focus back. If the car has no guidance
    // channel (see guidanceChannelKnown()), mix the voice into the media
    // AudioStream instead.
    void setGuidanceStream(AudioStream *guidance);
    // Whether the head unit advertised a guidance audio channel. Valid after
    // guidanceChannelKnown() was emitted.
    bool hasGuidanceChannel() const { return m_carHasGuidance; }

    void start();
    void shutdown();

    // True once the car answered service discovery (a real session, not a
    // failed bring-up): a drop after that is worth reconnecting.
    bool reachedCar() const { return m_carSeen; }

    // Report the current call to the head unit so it shows the in-AA call UI.
    // state is a CallState; number/name identify the caller; CallInactive with
    // empty strings clears it. No-op until the HU has advertised + opened its
    // phone-status channel (see phoneChannelReady()).
    void updateCall(int state, const QString &number, const QString &name);

    // Now playing for the car's own screens (cluster / native media display),
    // when the HU advertises MediaPlaybackStatusService. state is a
    // PlaybackState; art is a PNG of at most 256x256 (or empty). Values are
    // cached and replayed once the channel opens.
    void updateMediaStatus(int state, const QString &source, int positionSec);
    void updateMediaMetadata(const QString &title, const QString &artist, const QString &album,
                             const QByteArray &art, int durationSec);

    // Turn-by-turn for the instrument cluster. Call on every guidance change;
    // the latest update is kept and replayed when the cluster channel opens.
    void updateNavigation(const NavigationUpdate &update);

    // Usable EV battery capacity in kWh (AAP never reports it; the user enters
    // it). Needed for the cluster's battery-at-arrival forecast; 0 = unknown.
    void setBatteryCapacityKwh(double kwh) { m_batteryKwh = kwh; }

signals:
    void stateChanged(const QString &state);
    void logMessage(const QString &line);
    void finished(const QString &reason);

    // Touch on the projected screen, in video frame pixels (inside the
    // content rectangle the head unit shows).
    void touch(carfish::Session::TouchAction action, const QPointF &pos);
    // The head unit's night-mode sensor.
    void nightMode(bool night);
    // The head unit's driving status bitmask (0 = parked/unrestricted).
    void drivingStatus(int status);

    // Semantic head-unit button presses, for the application to route.
    void voiceRequested(bool active);      // steering-wheel voice / push-to-talk
    void mediaKey(const QString &action);  // play, pause, play-pause, stop, next, prev, ff, rew (+ "-long")
    void navKey(const QString &action);    // back, home, menu, up/down/left/right, rotary, select
    // Answer/reject taps from the head unit's in-AA call UI (and CALL/ENDCALL
    // wheel buttons).
    void phoneAnswer();
    void phoneReject();
    void phoneChannelReady(); // the HU opened its phone-status channel; push current call
    // Car fuel/energy level (from the FUEL sensor). For an EV, levelPct is the
    // battery state-of-charge and rangeKm the remaining range; electric says so.
    void energyStatus(int levelPct, int rangeKm, bool electric, bool low);

    // The car's microphone (opened by the voice button): S16LE PCM chunks
    // between microphoneStarted() and microphoneStopped().
    void microphoneStarted(int sampleRate, int channels);
    void microphoneData(const QByteArray &pcm);
    void microphoneStopped();

    // After service discovery: whether the head unit has a guidance (navigation
    // voice) audio channel. When it has none, the application should play the
    // navigation voice through the media AudioStream (mixed with the music).
    void guidanceChannelKnown(bool available);

private:
    enum class Phase { WaitVersion, Handshake, WaitAuth, Discovery, Running, Closed };

    enum class Kind { Video, MediaAudio, GuidanceAudio, Input, Sensor, Mic, Nav, PhoneStatus, MediaStatus };
    struct VideoMode {
        QSize size;
        QRect contentRect; // visible part after the HU crops its margins
        int fps = 30;
        int density = 160;
    };
    struct ChannelInfo {
        Kind kind;
        bool open = false;
        // media sinks
        int maxUnacked = 1;
        int unacked = 0;
        int sessionId = 0;
        bool started = false;
        // video
        QVector<VideoMode> videoModes; // index == HU configuration index
        int configIndex = 0;
        QSize videoSize;
        QRect contentRect;
        int fps = 30;
        int density = 160;
        QSize touchSize;
        QVector<int> huKeycodes; // keycodes_supported the HU advertised for this input
        // audio
        int sampleRate = 48000;
        int channels = 2;
        QVector<QPair<int, int>> audioModes; // (rate, channels) per HU configuration index
        bool configured = false;   // MEDIA_CONFIG received
        // diagnostics (per stats interval)
        int txFrames = 0;
        int acks = 0;
        int drops = 0;
    };

    void onData(const QByteArray &data);
    void onMessage(const Message &msg);
    void onControl(const Message &msg);
    void onChannel(ChannelInfo &ch, quint8 channel, const Message &msg);
    void onServiceDiscovery(const QByteArray &body);
    void onChannelOpened(ChannelInfo &ch, quint8 channel);
    void onMediaConfig(ChannelInfo &ch, quint8 channel, const QByteArray &body);
    void onVideoFocus(ChannelInfo &ch, quint8 channel, const QByteArray &body);
    void onInput(const ChannelInfo &ch, const QByteArray &body);
    void onPhoneStatusInput(const QByteArray &body);
    void onMediaPlaybackInput(const QByteArray &body);
    void sendMediaStatus();
    void sendMediaMetadata();
    void onKeyEvent(const QByteArray &body);
    void dispatchKey(quint32 keycode, bool down, bool longpress);
    void dispatchRelative(quint32 keycode, int delta); // rotary/knob/scroll steps
    void onSensorBatch(const QByteArray &body);
    void onAudioFocus(const QByteArray &body);

    // Audio focus for the two output streams (ported from Autosail's
    // CarAudioFocus): media holds GAIN while its channel is up; navigation
    // voice asks for GAIN_TRANSIENT_MAY_DUCK per prompt, then GAIN back (or
    // RELEASE without media).
    void requestAudioFocus(int request);
    void requestGuidanceFocus(bool playing);
    bool guidanceGranted() const { return m_mediaFocus || m_guidanceFocus || m_guidanceAnswered; }
    void applyMediaFocus();

    // Navigation voice (see setGuidanceStream()).
    void sendGuidance(const QByteArray &pcm, quint64 timestampUs);
    void pumpGuidance();
    void endGuidancePrompt();      // 3 s of silence: close the channel, hand focus back
    void stopGuidanceStream();     // MEDIA_STOP + log the stream's numbers
    void clearGuidanceQueue();

    // Microphone (car mic -> phone). Opened on demand (e.g. a voice key).
    void requestMicrophone(bool on);
    void endMicrophone();
    void onMicResponse(ChannelInfo &ch, const QByteArray &body);
    void onMicData(ChannelInfo &ch, quint8 channel, const Message &msg);

    // Instrument-cluster turn-by-turn (see updateNavigation()).
    void onNavUpdated();
    void sendNavStatus(int status);   // NavigationStatus (ACTIVE/INACTIVE/REROUTING)
    void sendNavClear();              // wipe the cluster turn card when guidance ends
    void sendNavGuidance();           // STATE + CURRENT_POSITION, or the legacy pair
    void sendEnergyForecast();        // EV battery forecast (0x8008), when supported
    void flushNavGuidance();          // rate-limited push of the newest guidance
    // Gearhead's head-unit gates (CarInfo major/minor = the HU's protocol version):
    bool navModernHu() const { return m_huMajor > 1 || (m_huMajor == 1 && m_huMinor >= 6); }
    bool energyForecastHu() const { return m_huMajor > 5 || (m_huMajor == 5 && m_huMinor > 0); }

    void startVideo(ChannelInfo &ch, quint8 channel);
    void stopVideo();
    void stopMedia();                 // video, audio and microphone
    void sendVideoConfig(const QByteArray &spsPps);
    void sendVideoFrame(const QByteArray &au, quint64 timestampUs, bool keyFrame);
    void sendAudio(const QByteArray &pcm, quint64 timestampUs);

    void send(quint8 channel, quint16 id, const QByteArray &body, bool control = false);
    void send(quint8 channel, quint16 id, const std::string &body, bool control = false);
    void sendMedia(quint8 channel, quint16 id, quint64 timestampUs, const QByteArray &payload, bool withTimestamp);
    void fail(const QString &reason);
    void log(const QString &line);
    QByteArray iconPng(int size, QImage::Format depth) const;

    Transport *m_transport;
    Config m_config;
    Framer m_framer;
    Cryptor m_cryptor;
    Phase m_phase = Phase::WaitVersion;
    // Protocol < 1.6: older head units get Gearhead's exact handshake.
    bool legacyHeadUnit() const { return m_huMajor < 1 || (m_huMajor == 1 && m_huMinor < 6); }
    int m_restarts = 0;          // head-unit-initiated handshake restarts
    bool m_encrypt = false;
    int m_huMajor = 0;
    int m_huMinor = 0;
    QHash<quint8, ChannelInfo> m_channels;
    VideoStream *m_video;
    AudioStream *m_audio;
    int m_videoChannel = -1;
    int m_mediaAudioChannel = -1;
    // Navigation voice and the audio focus state.
    AudioStream *m_guidance = nullptr;
    int m_guidanceChannel = -1;
    bool m_carHasGuidance = false;
    bool m_mediaWantsFocus = false;   // media channel up: we hold (or asked for) GAIN
    bool m_focusRequested = false;    // some focus asked for and not released
    bool m_mediaFocus = false;        // the car's last state lets media play
    bool m_guidanceFocus = false;     //   ... lets navigation voice play
    bool m_guidanceAnswered = false;  // the car answered the prompt's request (Ford SYNC: with LOSS)
    bool m_guidancePlaying = false;   // a prompt is sounding (silence gate open)
    bool m_guidancePriming = false;   // stream started, building its 200 ms lead
    bool m_syncLossLogged = false;
    struct PcmChunk { QByteArray pcm; quint64 timestampUs; };
    QVector<PcmChunk> m_guidanceQueue;
    int m_guidanceQueuedBytes = 0;
    QTimer m_guidanceSilence;         // fires after 3 s without sound
    qint64 m_guidanceStreamStartMs = 0;
    int m_guidanceSent = 0, m_guidanceDropped = 0;
    int m_micChannel = -1;
    int m_navChannel = -1;
    int m_phoneStatusChannel = -1;
    // Media playback status (now playing on the car's own screens).
    int m_mediaStatusChannel = -1;
    int m_mpState = 0;
    QString m_mpSource;
    int m_mpPosition = 0;
    QString m_mpTitle, m_mpArtist, m_mpAlbum;
    QByteArray m_mpArt;
    int m_mpDuration = 0;
    bool m_mpMetaLogged = false;
    QSet<int> m_sensorsAvailable; // sensor types the head unit advertised
    bool m_evCar = false;          // car advertised FUEL_TYPE_ELECTRIC
    int m_navMinIntervalMs = 1000; // rate floor the head unit advertises
    bool m_navActive = false;      // STATUS(ACTIVE) already sent
    bool m_navClusterReady = false; // cluster channel open / focus granted
    NavigationUpdate m_nav;        // latest guidance from the application
    double m_batteryKwh = 0.0;     // usable EV capacity (user setting)
    // Touch source resolution per axis, latched once per session (F-Auto
    // TouchMapper): the declared panel, or the visible area when the panel is a
    // larger same-aspect rectangle (e.g. Ford SYNC 4 reports visible-area pixels).
    int m_touchSrcX = 0;
    int m_touchSrcY = 0;
    qint64 m_lastNavSendMs = 0;
    QTimer m_navFlush;             // trailing send when an update hits the rate floor
    bool m_navRerouting = false;   // STATUS(REROUTING) sent, waiting for the new route
    bool m_navWantsImages = false; // cluster type IMAGE: legacy turn events carry a PNG
    int m_navImgW = 0, m_navImgH = 0;
    int m_fuelPct = -1;            // last FUEL sensor reading (EV: state of charge %)
    int m_fuelRangeKm = -1;        //   and remaining range
    bool m_forecastLogged = false;     // "why no forecast" logged once
    bool m_forecastSentLogged = false; // "sending forecast" logged once
    bool m_micOn = false;          // microphone requested from the head unit
    bool m_micStreaming = false;   // microphoneStarted() emitted, not yet stopped
    int m_nextSessionId = 1;
    int m_droppedFrames = 0;
    bool m_keyFramePending = false;

    // Periodic health line in the durable log while running, so a session the
    // car drops shows what stopped first (its acks, its reads, our frames...).
    void logStats();
    void noteUnhandled(const char *what, quint8 channel, quint16 id, int size);
    QTimer m_stats;
    int m_rxMsgs = 0;
    qint64 m_lastRxMs = 0;
    QSet<quint32> m_unhandledSeen;

    // The last few non-media messages each way, logged when the session fails,
    // so a car that drops us shows what was said right before.
    struct Trace { qint64 ms; quint8 channel; quint16 id; int size; bool tx; };
    void trace(bool tx, quint8 channel, quint16 id, int size);
    QVector<Trace> m_trace;
    bool m_carSeen = false;
};

} // namespace carfish
