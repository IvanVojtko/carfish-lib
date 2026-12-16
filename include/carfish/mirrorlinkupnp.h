#pragma once

#include <QByteArray>
#include <QHash>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVector>

// The UPnP side of a MirrorLink server (the phone): what it announces over
// SSDP, the device and service descriptions it serves, the SOAP actions of the
// TmApplicationServer and TmClientProfile services, and GENA events
// (ETSI TS 103 544-9, -10, -12). Pure functions of text and bytes, usable on
// their own; MirrorLinkSession puts them on sockets. See docs/mirrorlink.md.
namespace carfish {
namespace mirrorlink {

// -------------------------------------------------------------------- XML

QString xmlEscape(const QString &text);
QString xmlUnescape(const QString &text);
// The text of the first <name> element (with any namespace prefix), entities
// resolved; empty when there is none.
QString xmlElementText(const QString &xml, const QString &name);

// ---------------------------------------------------------------- the phone

// What head units differ on: the shape of what the phone announces. The
// default is the only shape known to work in a car (see docs/head-units.md);
// the others follow the specification more literally.
struct Profile {
    QString name = QStringLiteral("phone-like");
    // <X_mirrorLinkVersion> in the device description. Empty = left out: the
    // head unit then assumes MirrorLink 1.0, which needs no device attestation.
    QString mirrorLinkVersion;
    // Trust level on the VNC server entry of the application list (0 = none).
    quint16 serverTrustLevel = 0x0080;
    // RTP audio server and client entries for payload types 99 and 98, as
    // certified phones list them. No audio is streamed; a VW MIB2 stopped
    // after the application list when they were missing.
    bool rtpEntries = true;
    // A device attestation (DAP) entry. Its server answers "attestation not
    // available": passing needs a key certified by the CCC.
    bool attestationEntry = false;
    // <allowedProfileIDs>0</allowedProfileIDs> in each entry (deprecated, but
    // certified MirrorLink 1.1 phones send it).
    bool allowedProfileIds = true;
    // The namespace on <appList> (in the schema, not in certified phones' lists).
    bool appListNamespace = false;
    // Announce the optional TmNotificationServer service (with no actions).
    bool notificationService = true;
    // Scheme of the URI LaunchApplication returns for the screen.
    QString uriScheme = QStringLiteral("VNC");

    static Profile phoneLike();      // the default
    static Profile specification10(); // MirrorLink 1.0, VNC server and applications only
    static Profile specification11(); // declares 1.1, adds the attestation entry
    static QVector<Profile> all();
};

// Application ids the library uses itself; an application's own start at
// kAppFirstCustom.
constexpr quint32 kAppVncServer = 0x00000001;
constexpr quint32 kAppHomeScreen = 0x00000002;
constexpr quint32 kAppAttestation = 0x00000003;
constexpr quint32 kAppRtpFirst = 0x00000005; // .. 0x08
constexpr quint32 kAppBluetoothA2dp = 0x00000009;
constexpr quint32 kAppBluetoothHfp = 0x0000000a;
constexpr quint32 kAppFirstCustom = 0x00000010;

// A screen of the projected UI that the head unit lists and can launch.
struct App {
    quint32 id = kAppHomeScreen;
    QString name;
    QString description;
    quint32 category = 0x00010001;    // home screen (mirrorlinkvnc.h: kCategory...)
    quint16 trustLevel = 0x0080;      // registered application
    quint32 contentCategory = 0;
};

// The phone as the head unit sees it.
struct Device {
    QString address;                  // the phone's address on the link to the car
    quint16 httpPort = 0;
    QString friendlyName = QStringLiteral("carfish-lib");
    QString manufacturer = QStringLiteral("carfish-lib");
    QString modelName = QStringLiteral("Linux phone");
    QString modelNumber = QStringLiteral("1");
    QString uuid;                     // without "uuid:"; keep it stable, the car remembers the phone by it
    // The phone's Bluetooth address, with or without colons; empty = not
    // announced (the car then does not look for the phone's Bluetooth).
    QString bluetoothAddress;

    QString baseUrl() const;          // "http://address:port"
};

QString bluetoothAddressDigits(const QString &address); // "AABBCC001122", empty when not an address

// The root device description (GET /description.xml).
QByteArray deviceDescription(const Device &device, const Profile &profile);
// The description of "TmApplicationServer", "TmClientProfile" or
// "TmNotificationServer"; empty for anything else.
QByteArray serviceDescription(const QString &service);

// URL paths the description hands out.
extern const char *const kDescriptionPath;      // "/description.xml"
extern const char *const kIconPath;             // "/icon/app.png"
extern const char *const kServiceTypePrefix;    // "urn:schemas-upnp-org:service:"
QString controlPath(const QString &service);    // "/ctrl/<service>"
QString eventPath(const QString &service);      // "/evt/<service>"
QString serviceType(const QString &service);    // "urn:schemas-upnp-org:service:<service>:1"

// ------------------------------------------------------------ applications

QString appIdText(quint32 id);                  // "0x00000001"
// Case and leading zeros do not matter ("0x1", "0X0001"). False when malformed.
bool parseAppId(const QString &text, quint32 *id);

// One RTP entry of the application list.
struct RtpEntry {
    quint32 id;
    int payloadType;
    bool server; // phone -> car
    quint16 port;
};
QVector<RtpEntry> rtpEntries();

// The ids GetApplicationList lists, in order.
QVector<quint32> advertisedApps(const Device &device, const Profile &profile, const QVector<App> &apps);

// Status values of an application.
extern const char *const kStatusForeground;
extern const char *const kStatusBackground;
extern const char *const kStatusNotRunning;

// The A_ARG_TYPE_AppList document. status: the current statusType per id
// (missing = not running), used for <resourceStatus>.
QString appListing(const Device &device, const Profile &profile, const QVector<App> &apps,
                   const QHash<quint32, QString> &status);
// The A_ARG_TYPE_AppStatus document; each entry is the id as the head unit
// wrote it and its statusType.
QString appStatusList(const QVector<QPair<QString, QString>> &entries);
// Value of the AppStatusUpdate / AppListUpdate events: comma-separated ids.
QString appIdList(const QVector<quint32> &ids);

// What the head unit says about itself (SetClientProfile).
struct ClientProfile {
    QString clientId;
    QString friendlyName;
    QString manufacturer;
    QString modelName;
    QString modelNumber;
    QString bluetoothAddress;
    QString rtpPayloadTypes;
    QString mirrorLinkVersion; // "1.1", empty when not stated
    QString describe() const;
};
ClientProfile parseClientProfile(const QString &xml);
// The profile GetClientProfile returns before any was set.
QString defaultClientProfile();

// ------------------------------------------------------------------- SOAP

typedef QVector<QPair<QString, QString>> Arguments;

struct SoapRequest {
    QString serviceType;              // "urn:schemas-upnp-org:service:TmApplicationServer:1"
    QString action;
    QHash<QString, QString> arguments; // values with entities resolved once
    QString argument(const QString &name, const QString &fallback = QString()) const
    {
        return arguments.value(name, fallback);
    }
};
// soapAction: the SOAPACTION header ("urn:...:1#Action", quoted or not).
bool parseSoapRequest(const QByteArray &body, const QString &soapAction, SoapRequest *request,
                      QString *error = nullptr);
QByteArray soapResponse(const SoapRequest &request, const Arguments &out);
QByteArray soapFault(int errorCode, const QString &description);

// ------------------------------------------------------------------- SSDP

constexpr quint16 kSsdpPort = 1900;
extern const char *const kSsdpGroup;            // "239.255.255.250"
extern const char *const kServerHeader;         // "Linux/UPnP/1.0 carfish-lib/x.y"

// Everything the device announces: root device, its uuid, the device type and
// each service type.
QStringList ssdpTargets(const Device &device, const Profile &profile);
// NOTIFY ssdp:alive (or ssdp:byebye) for one target.
QByteArray ssdpNotify(const Device &device, const QString &target, bool alive, int maxAgeSeconds = 1800);
// The ST of an M-SEARCH datagram; empty for anything else.
QString ssdpSearchTarget(const QByteArray &datagram);
// The targets to answer an M-SEARCH for searchTarget with (all of them for
// "ssdp:all", none when it asks for something else).
QStringList ssdpMatches(const Device &device, const Profile &profile, const QString &searchTarget);
QByteArray ssdpSearchResponse(const Device &device, const QString &target, int maxAgeSeconds = 1800);

// ------------------------------------------------------------- GENA events

// URLs of a CALLBACK header ("<http://a/><http://b/>").
QStringList parseCallbackHeader(const QString &value);
QByteArray eventPropertySet(const Arguments &properties);
// The whole NOTIFY request for one callback URL; empty when the URL is not
// plain http.
QByteArray eventNotifyRequest(const QString &callbackUrl, const QString &sid, quint32 sequence,
                              const QByteArray &body, QString *host = nullptr, quint16 *port = nullptr);

// ------------------------------------------------------------------- HTTP

struct HttpRequest {
    QByteArray method;                       // upper case
    QString path;                            // always starts with a single '/'
    QHash<QByteArray, QByteArray> headers;   // names in lower case
    QByteArray body;
    QByteArray header(const char *name) const { return headers.value(QByteArray(name).toLower()); }
};
// Parses one request at the start of buffer. Returns the bytes it took, 0 when
// more are needed and -1 when buffer does not hold an HTTP request.
int parseHttpRequest(const QByteArray &buffer, HttpRequest *request);
typedef QVector<QPair<QByteArray, QByteArray>> HttpHeaders;
// A complete response that closes the connection. withBody = false for HEAD.
QByteArray httpResponse(int status, const QByteArray &contentType, const QByteArray &body,
                        const HttpHeaders &headers = HttpHeaders(), bool withBody = true);

// ------------------------------------------------- device attestation (DAP)

// Removes one complete <attestationRequest> document from the front of buffer.
bool takeAttestationRequest(QByteArray *buffer, QString *request);
// The answer of a phone without a CCC-certified key: result 1, "attestation
// not available", in the lower of the two versions.
QByteArray attestationUnavailable(const QString &request, const QString &serverVersion);

} // namespace mirrorlink
} // namespace carfish
