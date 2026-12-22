#pragma once

#include "mirrorlinkupnp.h"
#include "mirrorlinkvnc.h"
#include "streams.h"

#include <QImage>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QString>
#include <QVector>

#include <memory>

namespace carfish {

// The phone side of MirrorLink (the "MirrorLink Server"; the car is the
// client) on one IP link to the car, normally the USB network that
// MirrorLinkGadgetClient brings up:
//
//   car  M-SEARCH (SSDP)              <- phone  answers, and announces itself
//   car  GET description, SCPDs       <- phone  serves them over HTTP
//   car  SetClientProfile             -> headUnitIdentified()
//   car  GetApplicationList           <- phone  the VNC server, the application's screens, ...
//   car  SUBSCRIBE, LaunchApplication -> launchRequested(), <- the VNC address
//   car  connects to the VNC server   -> ScreenStream::start(); pictures out,
//                                        touch and keys in
//
// Unlike an Android Auto session this is not one connection: the car makes
// many short ones and may run the whole sequence again at any time. The
// session therefore lives as long as the link does; shut it down when the
// cable goes.
//
// The application supplies a ScreenStream (plain images, no encoder) and
// reacts to the signals. Audio is not carried: phones use their Bluetooth
// link to the car for it. A phone without a certificate from the Car
// Connectivity Consortium is shown only while the car is parked. See
// docs/mirrorlink.md.
class MirrorLinkSession : public QObject
{
    Q_OBJECT
public:
    struct Config {
        // The phone's IPv4 address on the link to the car, and the network
        // interface it is on (for the SSDP multicast; empty = the interface
        // that has the address). MirrorLinkGadgetClient::ready() gives both.
        QString address;
        QString interface;
        // TCP ports. A port that is taken is replaced by a free one (the car
        // learns all of them from the description); 0 = any free port.
        quint16 httpPort = 8080;
        quint16 vncPort = 5900;
        quint16 attestationPort = 5510;
        quint16 ssdpPort = mirrorlink::kSsdpPort; // only tests change it

        // How the phone names itself to the car.
        QString friendlyName = QStringLiteral("carfish-lib");
        QString manufacturer = QStringLiteral("carfish-lib");
        QString modelName = QStringLiteral("Linux phone");
        QString modelNumber = QStringLiteral("1");
        // Stable id of this phone ("xxxxxxxx-xxxx-..."); the car remembers the
        // phone by it. Empty = a random one for this session.
        QString uuid;
        // The phone's Bluetooth address. When set, the car is told that the
        // phone's own Bluetooth (A2DP, hands-free) carries the audio. Not yet
        // tried in a car.
        QString bluetoothAddress;
        // Shown in the car's application list; null = a plain blue disc.
        QImage icon;

        // The shape of what is announced; see mirrorlink::Profile.
        mirrorlink::Profile profile;
        // The screens the car lists and launches. Empty = one home screen
        // named friendlyName (mirrorlink::kAppHomeScreen). Other ids start at
        // mirrorlink::kAppFirstCustom.
        QVector<mirrorlink::App> apps;

        // Report the applications as CCC-certified: the certified trust level
        // (mirrorlink::kTrustCertified) in the application list and the VNC
        // context, and "true" to the car's certification queries. The phone
        // has no CCC certificate and cannot get one (the CCC has wound down);
        // this changes only what the phone says about itself, and a head unit
        // that reads the self-reported state then shows the picture while
        // driving. That lock is a distraction-safety feature: lifting it is
        // the driver's decision about their own car. Off by default. Device
        // attestation and the signed application list stay as they are:
        // neither can be passed without a CCC key, and the session keeps
        // answering attestation truthfully.
        bool claimCertified = false;

        // The answer to the car's GetApplicationCertificateInfo, sent as it
        // is (the SOAP layer escapes it once); empty = no certificate, the
        // default. For a head unit on a test bench that was set up to trust
        // a certificate of the operator's own: a unit that checks the CCC's
        // signature rejects any other. Applies to every application.
        QByteArray appCertificate;

        // The size of the picture. 800 x 480 is what every head unit takes.
        QSize framebufferSize = QSize(800, 480);
        // More than 1 offers the car multi-touch (touchPoint()); head units
        // then send touch events instead of pointer events.
        int touchPoints = 1;
        // Keyboard layout and UI language told to the car (ISO 639-1 / 3166-1).
        QString language = QStringLiteral("en");
        QString country = QStringLiteral("US");
    };

    // How far the car got, in the order a healthy connection goes through.
    enum Stage {
        Idle,        // not started
        Announced,   // listening and announcing; nothing from the car yet
        Searched,    // the car searched for MirrorLink servers (SSDP)
        Described,   // it fetched the device description
        ProfileSet,  // it sent its client profile
        Listed,      // it fetched the application list
        Launched,    // it launched the VNC server or an application
        Connected,   // it connected to the VNC server
        Streaming,   // it has been sent a picture
    };
    Q_ENUM(Stage)

    enum TouchAction { TouchDown, TouchUp, TouchMove };
    Q_ENUM(TouchAction)

    // The session takes ownership of the stream (it becomes its child) and
    // starts it whenever the car connects to the screen, stops it when the car
    // disconnects.
    MirrorLinkSession(const Config &config, ScreenStream *screen, QObject *parent = nullptr);
    ~MirrorLinkSession() override;

    // Opens the sockets and starts announcing. False (with *error) when the
    // configuration is unusable or nothing can listen.
    bool start(QString *error = nullptr);
    // Says goodbye (SSDP byebye, VNC ByeBye) and closes everything.
    void shutdown();

    Stage stage() const;          // the latest step the car took
    Stage furthestStage() const;  // the furthest since start()
    // True once the car has been sent a picture: a real session.
    bool reachedCar() const { return furthestStage() >= Streaming; }

    quint16 httpPort() const;
    quint16 vncPort() const;
    QString descriptionUrl() const;

    // Announce again now. Call it when the car has just joined the network
    // (MirrorLinkGadgetClient::carAddress()): the first announcements went
    // out before it could hear them.
    void announce();

    // Use another profile from the next time the car fetches the device
    // description (an application may try the profiles in turn until a head
    // unit gets to Connected).
    void setProfile(const mirrorlink::Profile &profile);

    // What the picture shows now. The car decides from it whether it may show
    // the picture (e.g. only navigation while driving). Launching an
    // application sets it from the application's entry.
    void setContext(const mirrorlink::ContextInformation &context);
    // The phone itself brought another of its applications to the front.
    void setForegroundApp(quint32 appId);
    // Ends the VNC connection in the polite way (ByeBye); the car may connect again.
    void closeScreen();

signals:
    void stateChanged(const QString &state);
    void logMessage(const QString &line);
    void stageChanged(carfish::MirrorLinkSession::Stage stage);

    // The car named itself (SetClientProfile).
    void headUnitIdentified(const QString &manufacturer, const QString &model);
    // The car launched / terminated one of Config::apps: show that screen.
    void launchRequested(quint32 appId);
    void terminateRequested(quint32 appId);
    // The car connected to / left the VNC server.
    void screenConnected();
    void screenDisconnected(const QString &reason);

    // Touch on the picture, in framebuffer pixels. With several touch points,
    // touch() follows the first finger and touchPoint() reports every finger.
    void touch(carfish::MirrorLinkSession::TouchAction action, const QPointF &pos);
    void touchPoint(int id, carfish::MirrorLinkSession::TouchAction action, const QPointF &pos, int pressure);

    // Keys. key() reports every key event as it came (X11 and MirrorLink key
    // symbols); the others say what the user meant (mirrorlink::keyAction()).
    void key(quint32 keysym, bool down);
    void navKey(const QString &action);    // back, home, menu, up, down, left, right, select, rotary-cw, rotary-ccw, ...
    void mediaKey(const QString &action);  // play, pause, stop, next, prev, ff, rew, mute, unmute
    void phoneAnswer();
    void phoneReject();
    void textInput(const QString &text);   // the car's keyboard; "\b" = backspace, "\n" = return

    // The car's wish for night mode, and its driving mode (restricted = the
    // car is moving and limits what it shows).
    void nightMode(bool night);
    void drivingMode(bool restricted);
    // The car hides the picture (reason says why, e.g. not certified for
    // driving) or shows it again.
    void blocked(bool blocked, const QString &reason);

private:
    class Private;
    std::unique_ptr<Private> d;
};

} // namespace carfish
