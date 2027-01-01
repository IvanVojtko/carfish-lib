#pragma once

#include "cryptor.h"
#include "framer.h"
#include "navigation.h"
#include "pcmgain.h"
#include "streams.h"
#include "touchmapper.h"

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

// The car's own position in WGS84 degrees. What the car leaves out is -1.
struct CarLocation {
    double latitude = 0;
    double longitude = 0;
    double accuracy = -1; // metres
    double speed = -1;    // metres per second
    double bearing = -1;  // degrees clockwise from north, 0 to 360
};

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
        // Bluetooth: when the head unit advertises its Bluetooth service, the
        // session opens it and tells the car this phone's address (some cars,
        // e.g. Mazda Connect, keep their own screen until they have it). Empty
        // address = BlueZ's adapter address (BluetoothPairer::localAddress()).
        // See bluetoothPairingResponse() and BluetoothPairer.
        bool bluetoothPairing = true;
        QString bluetoothAddress;
        // Give up when the head unit, having started the handshake, sends
        // nothing for this long before the channels are open (0 = wait for
        // ever). A healthy head unit takes well under a second per step.
        int handshakeTimeoutMs = 15000;
        // The car's voice button opens and closes its microphone. Off: the
        // button only gives voiceRequested(true). Turn it off unless the
        // application does something with microphoneData().
        bool voiceKeyOpensMicrophone = true;
        // The microphone is closed again after this long, whatever the voice
        // button does (0 = never): nobody wants a forgotten one in the cabin.
        int microphoneMaxMs = 30000;
        // The music's volume while the navigation voice speaks (0..1): 0.2 is
        // what Android ducks to, 1 leaves the music alone.
        double guidanceDuckGain = 0.2;
    };

    enum TouchAction { TouchDown, TouchUp, TouchMove };
    Q_ENUM(TouchAction)

    // A user's correction for a head unit that describes its screen wrongly
    // (the UI cut off or off-centre, taps landing beside the finger).
    struct ScreenAdjust {
        // Replace the margins the head unit sent: per side, in pixels of the
        // video frame. Its content insets still apply inside the new area.
        bool overrideMargins = false;
        QMargins margins;
        // How the head unit's touch coordinates map (TouchMapper::Source).
        TouchMapper::Source touch = TouchMapper::Auto;

        bool operator==(const ScreenAdjust &o) const
        {
            return overrideMargins == o.overrideMargins && margins == o.margins && touch == o.touch;
        }
        bool operator!=(const ScreenAdjust &o) const { return !(*this == o); }
    };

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
    // closes the channel and hands focus back. Music that was playing goes on
    // meanwhile, lower (Config::guidanceDuckGain). If the voice can't go this
    // way (see guidanceChannelKnown()), mix it into the media AudioStream.
    void setGuidanceStream(AudioStream *guidance);
    // What guidanceChannelKnown() last said; false before.
    bool hasGuidanceChannel() const { return m_guidanceAvailable; }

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

    // Keep the car's queue of media audio short, for games, where a sound
    // must follow what is on the screen. Head units hold whatever audio
    // reached them before their player started (a Ford SYNC 4 sat a steady
    // second behind): while the car keeps more than targetMs of our audio
    // unplayed for a whole second, some chunks are dropped (never two in a
    // row) until it holds about targetMs. 0 turns it off; then silence gives
    // the car its earlier cushion back, so music doesn't stutter on a WiFi
    // hiccup. Needs a head unit that acknowledges audio as it plays; one that
    // refills its own buffer after a trim is left alone for the session.
    void setAudioLatencyTarget(int ms);

    // Applies at once to a running stream (VideoStream::updateLayout()), so a
    // user can adjust while watching the car screen; kept for the next one.
    void setScreenAdjust(const ScreenAdjust &adjust);
    ScreenAdjust screenAdjust() const { return m_adjust; }

    // Opens or closes the car's microphone for the application itself: a voice
    // assistant decides when it listens (after the voice button, and again
    // when it has asked something back) and when it has heard enough. Works
    // with Config::voiceKeyOpensMicrophone off, where the button only gives
    // voiceRequested(true). The sound arrives as with the button
    // (microphoneStarted() ... microphoneStopped()), and the microphone is
    // still closed after Config::microphoneMaxMs. False when the head unit
    // offers no microphone or the session is not running.
    bool setMicrophone(bool open);
    bool hasMicrophone() const { return m_micChannel >= 0; }
    // Tells the car whether the passkey/PIN it sent (bluetoothAuthenticationData())
    // matched the phone's own pairing. Sent once per authentication data, never
    // unasked, and only to head units of protocol 1.5 or newer; false when not
    // sent. BluetoothPairer::attach() calls it.
    bool sendBluetoothAuthenticationResult(bool match);

signals:
    void stateChanged(const QString &state);
    void logMessage(const QString &line);
    void finished(const QString &reason);
    // The car answered service discovery: "Make Model (head unit make model)",
    // e.g. to keep settings per car. Emitted before any video is set up.
    void carIdentified(const QString &name);
    // The video mode the car chose, as the car itself describes it (before any
    // ScreenAdjust): the frame, its margins per side, and the declared touch
    // panel (empty if none).
    void screenReported(const QSize &frame, const QMargins &margins, const QSize &touchPanel);
    // The head unit refused the phone's certificate: it answered AUTH_COMPLETE
    // with an error status, sent a TLS alert about the certificate, or hung up
    // during the TLS handshake after TLS bytes were exchanged (what certified
    // head units do with a certificate Google did not sign). A handshake the
    // session gives up on itself (Config::handshakeTimeoutMs) is not a
    // refusal. Emitted just before finished(); an application with more than
    // one identity tries the next one (IdentityStore::refused()).
    void certificateRefused();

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
    // The car's own speed in metres per second (negative in reverse), as often
    // as the car sends it. Only from cars that offer the sensor.
    void carSpeed(double metresPerSecond);
    // The car's own position, from cars that offer it and while it has one.
    void carLocation(const carfish::CarLocation &location);
    // What the car runs on, once per session and before its channels open: both
    // for a plug-in hybrid, neither when the car does not say.
    void energySource(bool electric, bool combustion);
    // Car fuel/energy level (from the FUEL sensor). For an EV, levelPct is the
    // battery state-of-charge and rangeKm the remaining range; electric says so.
    void energyStatus(int levelPct, int rangeKm, bool electric, bool low);

    // The car's microphone (opened by the voice button): S16LE PCM chunks
    // between microphoneStarted() and microphoneStopped().
    void microphoneStarted(int sampleRate, int channels);
    void microphoneData(const QByteArray &pcm);
    void microphoneStopped();

    // The car's answer to the phone's Bluetooth pairing request: ok = accepted,
    // alreadyPaired = the car still has this phone's key; carAddress is the
    // car's own address ("AA:BB:..."), empty when it didn't say.
    void bluetoothPairingResponse(bool ok, bool alreadyPaired, const QString &carAddress);
    // While the phone pairs, the passkey or PIN the car shows. Answer with
    // sendBluetoothAuthenticationResult().
    void bluetoothAuthenticationData(const QString &authData);
    // Whether the navigation voice reaches the car on a channel of its own:
    // true once the guidance channel is set up and the stream runs; false when
    // the head unit has none, refuses it or doesn't answer (within 5 s), when
    // the stream fails to start, or without setGuidanceStream(). On false the
    // application should play the voice through the media AudioStream (mixed
    // with the music). Emitted again if the answer changes.
    void guidanceChannelKnown(bool available);

private:
    enum class Phase { WaitVersion, Handshake, WaitAuth, Discovery, Running, Closed };

    enum class Kind { Video, MediaAudio, GuidanceAudio, Input, Sensor, Mic, Nav, PhoneStatus, MediaStatus, Bluetooth };
    struct VideoMode {
        QSize size;
        QRect contentRect; // visible part after the HU crops its margins
        QMargins contentInsets; // inside contentRect: what the HU draws over
        quint32 widthMargin = 0;  // as sent, to lay out again on a UI config update
        quint32 heightMargin = 0;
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
        QMargins contentInsets;
        bool focused = false; // the head unit shows our video (projected focus)
        int fps = 30;
        int density = 160;
        QSize touchSize;
        QVector<int> huKeycodes; // keycodes_supported the HU advertised for this input
        // bluetooth
        QString carAddress;
        QVector<int> pairingMethods;
        // audio
        int sampleRate = 48000;
        int channels = 2;
        int codec = 1;           // MediaCodecType asked for in MEDIA_SETUP (1 = PCM)
        bool configured = false; // the head unit answered MEDIA_SETUP (MEDIA_CONFIG)
        QVector<QPair<int, int>> audioModes; // (rate, channels) per HU configuration index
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
    void onVideoFocusRequest(ChannelInfo &ch, quint8 channel, const QByteArray &body);
    void applyVideoFocus(ChannelInfo &ch, quint8 channel, int mode);
    void requestVideoFocus(quint8 channel);
    void retryVideoFocus(const QString &why); // only until the head unit has shown us once
    void onUiConfigUpdate(ChannelInfo &ch, quint8 channel, const QByteArray &body);
    void onInput(const ChannelInfo &ch, const QByteArray &body);
    bool applyScreenLayout(ChannelInfo &ch);
    QSize declaredTouchPanel() const;
    void onPhoneStatusInput(const QByteArray &body);
    void onMediaPlaybackInput(const QByteArray &body);
    void sendBluetoothPairingRequest(const ChannelInfo &ch, quint8 channel);
    void onBluetooth(const ChannelInfo &ch, quint8 channel, const Message &msg);
    void sendMediaStatus();
    void sendMediaMetadata();
    void onKeyEvent(const QByteArray &body);
    void dispatchKey(quint32 keycode, bool down, bool longpress);
    void dispatchRelative(quint32 keycode, int delta); // rotary/knob/scroll steps
    void onSensorBatch(const QByteArray &body);
    void onAudioFocus(const QByteArray &body);
    // A few seconds after the channel opens: say where media audio setup stalled.
    void checkMediaAudioSetup();

    // Audio focus for the two output streams (after Autosail's CarAudioFocus):
    // media holds GAIN while its channel is up; navigation voice asks for
    // GAIN_TRANSIENT_MAY_DUCK per prompt, and afterwards for what media had.
    void requestAudioFocus(int request);
    int takeAnsweredFocusRequest(bool unsolicited); // 0 = the car's own decision
    bool guidanceGranted() const { return m_mediaFocus || m_guidanceFocus; }
    void applyMediaFocus();
    void openMediaAudio(ChannelInfo &ch); // MEDIA_START (+ codec config)

    // Navigation voice (see setGuidanceStream()).
    void setGuidanceAvailable(bool available);
    void checkGuidanceSetup();
    void sendGuidance(const QByteArray &pcm, quint64 timestampUs);
    void pumpGuidance();
    void endGuidancePrompt();      // 3 s of silence: close the channel, hand focus back
    void stopGuidanceStream();     // MEDIA_STOP + log the stream's numbers
    void clearGuidanceQueue();
    void updateDucking();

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
    VideoFormat videoFormat(const ChannelInfo &ch) const;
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
    bool m_failing = false; // inside fail(): a message it sends may fail in turn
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
    bool m_carHasGuidance = false;    // the head unit advertises a guidance sink
    bool m_guidanceKnown = false;     // guidanceChannelKnown() was emitted, with
    bool m_guidanceAvailable = false; //   this
    struct FocusRequest { int request; qint64 sentMs; };
    QVector<FocusRequest> m_focusPending; // not answered yet, oldest first
    bool m_mediaPrepared = false;     // AudioStream::prepare() called, neither start() nor stop() yet
    bool m_mediaWantsFocus = false;   // media channel up: we hold (or asked for) GAIN
    bool m_focusRequested = false;    // some focus asked for and not released
    bool m_mediaFocus = false;        // the car lets media play
    // Who has the sound when media may not play: a source the driver chose
    // (Lost: not ours to take back), or something passing like a call
    // (LostForNow: the car gives it back).
    enum class MediaLoss { None, LostForNow, Lost };
    MediaLoss m_mediaLoss = MediaLoss::None;
    bool m_mediaReopen = false;       // the car said LOSS for a prompt: START again after it
    bool m_guidanceFocus = false;     // the car lets this prompt play
    bool m_guidancePlaying = false;   // a prompt is sounding (silence gate open)
    bool m_guidancePriming = false;   // stream started, building its 200 ms lead
    bool m_syncLossLogged = false;
    // The music is lowered while the voice speaks, and a moment longer.
    PcmGain m_mediaGain;
    bool m_ducked = false;
    QTimer m_duckHold;
    QTimer m_guidancePrime;           // the lead is over, whatever was gathered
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
    // The car's Bluetooth channel (pairing request / authentication result).
    int m_bluetoothChannel = -1;
    bool m_btAuthPending = false;  // auth data received, result not yet sent
    QSet<int> m_sensorsAvailable; // sensor types the head unit advertised
    bool m_evCar = false;          // electric and nothing else (see energySource())
    bool m_carElectric = false;    // car advertised FUEL_TYPE_ELECTRIC
    bool m_carCombustion = false;  //   and a fuel to burn
    int m_navMinIntervalMs = 1000; // rate floor the head unit advertises
    bool m_navActive = false;      // STATUS(ACTIVE) already sent
    bool m_navClusterReady = false; // cluster channel open / focus granted
    NavigationUpdate m_nav;        // latest guidance from the application
    double m_batteryKwh = 0.0;     // usable EV capacity (user setting)
    // Head-unit touch -> video-frame pixels (touchmapper.h); null until the
    // first touch, and again when the visible area moves.
    TouchMapper m_touch;
    ScreenAdjust m_adjust;
    qint64 m_lastNavSendMs = 0;
    QTimer m_navFlush;             // trailing send when an update hits the rate floor
    // Media audio latency trim (setAudioLatencyTarget()).
    void resetAudioTrim();
    int m_audioTargetMs = 0;
    bool m_audioTrimRefused = false; // the car refilled its buffer: trimming won't help
    qint64 m_audioLastAckMs = 0;
    qint64 m_audioWindowStartMs = 0;
    int m_audioWindowMin = -1;       // lowest queue seen in the current window (-1 = none)
    int m_audioBaseline = -1;        // the car's queue before any trim (chunks)
    int m_audioToDrop = 0;           // chunks still to drop
    int m_audioSinceDrop = 0;
    int m_audioDropped = 0;          // dropped in the current trim
    int m_audioRefills = 0;
    int m_audioSentSinceAck = 0;     // a car that refills plays (and acks) nothing for a while
    int m_rxSinceAudioAck = 0;       // ... but keeps talking (a stalled link doesn't)
    bool m_audioTrimmed = false;     // chunks were dropped since the target was set
    bool m_audioCushionDue = false;  // silence goes ahead of the next media chunk
    QByteArray m_audioSilence;       // one chunk of silence, the size of the last one
    bool m_navRerouting = false;   // STATUS(REROUTING) sent, waiting for the new route
    bool m_navWantsImages = false; // cluster type IMAGE: legacy turn events carry a PNG
    int m_navImgW = 0, m_navImgH = 0;
    bool m_locationLogged = false; // the first LOCATION reading was logged
    bool m_speedLogged = false;    // the first SPEED reading was logged
    int m_fuelPct = -1;            // last FUEL sensor reading (EV: state of charge %)
    int m_fuelRangeKm = -1;        //   and remaining range
    bool m_forecastLogged = false;     // "why no forecast" logged once
    bool m_forecastSentLogged = false; // "sending forecast" logged once
    bool m_micOn = false;          // microphone requested from the head unit
    QTimer m_micLimit;             // Config::microphoneMaxMs
    bool m_micStreaming = false;   // microphoneStarted() emitted, not yet stopped
    int m_nextSessionId = 1;
    int m_droppedFrames = 0;
    bool m_keyFramePending = false;
    // Video flow control (sendVideoFrame()): frames the head unit has no room
    // for yet, oldest first, sent as its acks come.
    struct QueuedFrame {
        QByteArray au;
        bool keyFrame;
    };
    QVector<QueuedFrame> m_videoQueue;
    bool m_videoBusy = false;          // VideoStream::setHeadUnitBusy() as last told
    QVector<qint64> m_videoSentMs;     // when each unacked frame went out, oldest first
    void sendQueuedVideo(ChannelInfo &ch);
    void noteVideoSent(const ChannelInfo &ch);
    void setVideoBusy(bool busy);
    void resetVideoFlow();
    // Per stats interval: how long the head unit took to ack a frame, the
    // largest key frame, and how many frames had to wait for room.
    qint64 m_videoAckSumMs = 0;
    int m_videoAckCount = 0;
    qint64 m_videoAckMaxMs = 0;
    int m_videoKeyMaxBytes = 0;
    int m_videoQueued = 0;

    // Periodic health line in the durable log while running, so a session the
    // car drops shows what stopped first (its acks, its reads, our frames...).
    void logStats();
    void noteUnhandled(const char *what, quint8 channel, quint16 id, int size);
    QTimer m_stats;
    QTimer m_firstMessage;         // gives up on a head unit that never speaks after connecting
    QTimer m_handshakeStall;       // gives up on one that goes quiet in the middle of the handshake
    bool m_everProjected = false;  // the head unit has shown us at least once this session
    QByteArray m_videoCodecConfig; // last SPS/PPS, resent when the head unit shows us again
    int m_rxMsgs = 0;
    qint64 m_lastRxMs = 0;
    QSet<quint32> m_unhandledSeen;

    // The last few non-media messages each way, logged when the session fails,
    // so a car that drops us shows what was said right before.
    struct Trace { qint64 ms; quint8 channel; quint16 id; int size; bool tx; };
    void trace(bool tx, quint8 channel, quint16 id, int size);
    QVector<Trace> m_trace;
    bool m_carSeen = false;
    bool m_tlsStarted = false;   // the head unit sent TLS bytes in this handshake
    bool m_authRefused = false;  // AUTH_COMPLETE carried an error status
    bool m_certAlert = false;    // the TLS handshake ended on the head unit's alert about our certificate
    bool m_peerHungUp = false;   // the transport closed under us (not our own giving up)
};

} // namespace carfish

Q_DECLARE_METATYPE(carfish::CarLocation)
