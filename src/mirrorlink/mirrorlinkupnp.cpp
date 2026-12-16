#include "carfish/mirrorlinkupnp.h"

#include <QRegularExpression>
#include <QUrl>

namespace carfish {
namespace mirrorlink {

const char *const kDescriptionPath = "/description.xml";
const char *const kIconPath = "/icon/app.png";
const char *const kServiceTypePrefix = "urn:schemas-upnp-org:service:";
const char *const kStatusForeground = "Foreground";
const char *const kStatusBackground = "Background";
const char *const kStatusNotRunning = "Notrunning";
const char *const kSsdpGroup = "239.255.255.250";
const char *const kServerHeader = "Linux/UPnP/1.0 carfish-lib/0.1";

static const char *const kDeviceType = "urn:schemas-upnp-org:device:TmServerDevice:1";
static const char *const kRootDevice = "upnp:rootdevice";

// -------------------------------------------------------------------- XML

QString xmlEscape(const QString &text)
{
    QString out;
    out.reserve(text.size() + 16);
    for (const QChar c : text) {
        switch (c.unicode()) {
        case '&': out += QLatin1String("&amp;"); break;
        case '<': out += QLatin1String("&lt;"); break;
        case '>': out += QLatin1String("&gt;"); break;
        case '"': out += QLatin1String("&quot;"); break;
        case '\'': out += QLatin1String("&apos;"); break;
        default: out += c;
        }
    }
    return out;
}

QString xmlUnescape(const QString &text)
{
    if (!text.contains(QLatin1Char('&')))
        return text;
    QString out;
    out.reserve(text.size());
    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        const int end = c == QLatin1Char('&') ? text.indexOf(QLatin1Char(';'), i) : -1;
        if (end < 0 || end - i > 10) {
            out += c;
            continue;
        }
        const QString name = text.mid(i + 1, end - i - 1);
        QString value;
        if (name == QLatin1String("lt")) {
            value = QStringLiteral("<");
        } else if (name == QLatin1String("gt")) {
            value = QStringLiteral(">");
        } else if (name == QLatin1String("amp")) {
            value = QStringLiteral("&");
        } else if (name == QLatin1String("quot")) {
            value = QStringLiteral("\"");
        } else if (name == QLatin1String("apos")) {
            value = QStringLiteral("'");
        } else if (name.startsWith(QLatin1Char('#'))) {
            bool ok = false;
            const bool hex = name.size() > 1 && (name.at(1) == QLatin1Char('x') || name.at(1) == QLatin1Char('X'));
            const uint code = hex ? name.mid(2).toUInt(&ok, 16) : name.mid(1).toUInt(&ok, 10);
            if (ok && code > 0 && code <= 0x10ffff)
                value = QString::fromUcs4(&code, 1);
        }
        if (value.isEmpty()) {
            out += c; // not an entity: leave the text as it is
            continue;
        }
        out += value;
        i = end;
    }
    return out;
}

QString xmlElementText(const QString &xml, const QString &name)
{
    const QString n = QRegularExpression::escape(name);
    const QRegularExpression re(
        QStringLiteral("<(?:[\\w.-]+:)?%1(?:\\s[^>]*)?>(.*?)</(?:[\\w.-]+:)?%1\\s*>").arg(n),
        QRegularExpression::DotMatchesEverythingOption);
    const QRegularExpressionMatch m = re.match(xml);
    return m.hasMatch() ? xmlUnescape(m.captured(1).trimmed()) : QString();
}

static QString hex(quint32 v, int width)
{
    return QStringLiteral("0x") + QStringLiteral("%1").arg(v, width, 16, QLatin1Char('0')).toUpper();
}

static QString element(const char *name, const QString &text)
{
    const QLatin1String n(name);
    return QLatin1Char('<') + n + QLatin1Char('>') + xmlEscape(text) + QLatin1String("</") + n + QLatin1Char('>');
}

// ---------------------------------------------------------------- the phone

Profile Profile::phoneLike()
{
    return Profile();
}

Profile Profile::specification10()
{
    Profile p;
    p.name = QStringLiteral("spec-1.0");
    p.serverTrustLevel = 0;
    p.rtpEntries = false;
    p.allowedProfileIds = false;
    p.appListNamespace = true;
    p.notificationService = false;
    return p;
}

Profile Profile::specification11()
{
    Profile p = specification10();
    p.name = QStringLiteral("spec-1.1");
    p.mirrorLinkVersion = QStringLiteral("1.1");
    p.attestationEntry = true;
    return p;
}

QVector<Profile> Profile::all()
{
    return { phoneLike(), specification10(), specification11() };
}

QString Device::baseUrl() const
{
    return QStringLiteral("http://%1:%2").arg(address).arg(httpPort);
}

QString bluetoothAddressDigits(const QString &address)
{
    QString digits = address.toUpper();
    digits.remove(QLatin1Char(':')).remove(QLatin1Char('-')).remove(QLatin1Char(' '));
    static const QRegularExpression twelveHex(QStringLiteral("^[0-9A-F]{12}$"));
    return twelveHex.match(digits).hasMatch() ? digits : QString();
}

QString controlPath(const QString &service)
{
    return QStringLiteral("/ctrl/") + service;
}

QString eventPath(const QString &service)
{
    return QStringLiteral("/evt/") + service;
}

QString serviceType(const QString &service)
{
    return QLatin1String(kServiceTypePrefix) + service + QStringLiteral(":1");
}

static QStringList services(const Profile &profile)
{
    QStringList s { QStringLiteral("TmApplicationServer"), QStringLiteral("TmClientProfile") };
    if (profile.notificationService)
        s << QStringLiteral("TmNotificationServer");
    return s;
}

QByteArray deviceDescription(const Device &device, const Profile &profile)
{
    QString x = QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                               "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
                               "<specVersion><major>1</major><minor>0</minor></specVersion>\n");
    // Head units resolve the service URLs against URLBase (a VW MIB2 then asks
    // for "//ctrl/...": parseHttpRequest() folds the slashes).
    x += element("URLBase", device.baseUrl() + QLatin1Char('/')) + QLatin1Char('\n');
    x += QStringLiteral("<device>\n");
    x += element("deviceType", QLatin1String(kDeviceType)) + QLatin1Char('\n');
    x += element("friendlyName", device.friendlyName) + QLatin1Char('\n');
    x += element("manufacturer", device.manufacturer) + QLatin1Char('\n');
    x += element("modelName", device.modelName) + QLatin1Char('\n');
    x += element("modelNumber", device.modelNumber) + QLatin1Char('\n');
    x += element("UDN", QStringLiteral("uuid:") + device.uuid) + QLatin1Char('\n');
    x += QStringLiteral("<serviceList>\n");
    for (const QString &service : services(profile)) {
        x += QStringLiteral("<service>")
            + element("serviceType", serviceType(service))
            + element("serviceId", QStringLiteral("urn:upnp-org:serviceId:") + service + QLatin1Char('1'))
            + element("SCPDURL", QStringLiteral("/scpd/") + service + QStringLiteral(".xml"))
            + element("controlURL", controlPath(service))
            + element("eventSubURL", eventPath(service))
            + QStringLiteral("</service>\n");
    }
    x += QStringLiteral("</serviceList>\n");
    x += QStringLiteral("<presentationURL>/presentation</presentationURL>\n");
    const QString bt = bluetoothAddressDigits(device.bluetoothAddress);
    if (!bt.isEmpty()) {
        // startConnection false: the car connects (the phone is paired with it).
        x += QStringLiteral("<X_connectivity xmlns=\"urn:schemas-carconnectivity-org:ml-1-0\"><bluetooth>")
            + element("bdAddr", bt)
            + QStringLiteral("<startConnection>false</startConnection></bluetooth></X_connectivity>\n");
    }
    if (!profile.mirrorLinkVersion.isEmpty()) {
        const QStringList v = profile.mirrorLinkVersion.split(QLatin1Char('.'));
        x += QStringLiteral("<X_mirrorLinkVersion xmlns=\"urn:schemas-carconnectivity-org:ml-1-1\">")
            + element("majorVersion", v.value(0))
            + element("minorVersion", v.value(1, QStringLiteral("0")))
            + QStringLiteral("</X_mirrorLinkVersion>\n");
    }
    // No <X_Signature>: it needs the key device attestation certifies.
    x += QStringLiteral("</device>\n</root>\n");
    return x.toUtf8();
}

namespace {
struct Arg {
    const char *name;
    bool in;
    const char *variable;
};
struct Action {
    const char *name;
    QVector<Arg> args;
};
struct Variable {
    const char *name;
    const char *type;
    bool evented;
};
} // namespace

static QByteArray scpd(const QVector<Action> &actions, const QVector<Variable> &variables)
{
    QString x = QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                               "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\n"
                               "<specVersion><major>1</major><minor>0</minor></specVersion>\n");
    if (actions.isEmpty()) {
        x += QStringLiteral("<actionList/>\n");
    } else {
        x += QStringLiteral("<actionList>\n");
        for (const Action &a : actions) {
            x += QStringLiteral("<action><name>%1</name><argumentList>").arg(QLatin1String(a.name));
            for (const Arg &arg : a.args) {
                x += QStringLiteral("<argument><name>%1</name><direction>%2</direction>"
                                    "<relatedStateVariable>%3</relatedStateVariable></argument>")
                         .arg(QLatin1String(arg.name), arg.in ? QStringLiteral("in") : QStringLiteral("out"),
                              QLatin1String(arg.variable));
            }
            x += QStringLiteral("</argumentList></action>\n");
        }
        x += QStringLiteral("</actionList>\n");
    }
    if (variables.isEmpty()) {
        x += QStringLiteral("<serviceStateTable/>\n");
    } else {
        x += QStringLiteral("<serviceStateTable>\n");
        for (const Variable &v : variables) {
            x += QStringLiteral("<stateVariable sendEvents=\"%1\"><name>%2</name><dataType>%3</dataType></stateVariable>\n")
                     .arg(v.evented ? QStringLiteral("yes") : QStringLiteral("no"), QLatin1String(v.name),
                          QLatin1String(v.type));
        }
        x += QStringLiteral("</serviceStateTable>\n");
    }
    x += QStringLiteral("</scpd>\n");
    return x.toUtf8();
}

QByteArray serviceDescription(const QString &service)
{
    if (service == QLatin1String("TmApplicationServer")) {
        const char *id = "A_ARG_TYPE_AppID", *profile = "A_ARG_TYPE_ProfileID", *string = "A_ARG_TYPE_String";
        return scpd({
            { "GetApplicationList", { { "AppListingFilter", true, string }, { "ProfileID", true, profile },
                                      { "AppListing", false, "A_ARG_TYPE_AppList" } } },
            { "LaunchApplication", { { "AppID", true, id }, { "ProfileID", true, profile },
                                     { "AppURI", false, "A_ARG_TYPE_URI" } } },
            { "TerminateApplication", { { "AppID", true, id }, { "ProfileID", true, profile },
                                        { "TerminationResult", false, "A_ARG_TYPE_Bool" } } },
            { "GetApplicationStatus", { { "AppID", true, id }, { "AppStatus", false, "A_ARG_TYPE_AppStatus" } } },
            { "GetApplicationCertificateInfo", { { "AppID", true, id },
                                                 { "AppCertification", false, "A_ARG_TYPE_AppCertificateInfo" } } },
            { "GetCertifiedApplicationsList", { { "AppCertFilter", true, string }, { "ProfileID", true, profile },
                                                { "CertifiedAppList", false, string } } },
            { "GetAppCertificationStatus", { { "AppID", true, id }, { "AppCertFilter", true, string },
                                             { "ProfileID", true, profile },
                                             { "AppCertified", false, "A_ARG_TYPE_Bool" } } },
            { "SetAllowedApplicationsList", { { "AllowedAppListNonRestricted", true, string },
                                              { "AllowedAppListRestricted", true, string },
                                              { "ProfileID", true, profile } } },
        }, {
            { "AppStatusUpdate", "string", true },
            { "AppListUpdate", "string", true },
            { "A_ARG_TYPE_AppStatus", "string", false },
            { "A_ARG_TYPE_AppID", "string", false },
            { "A_ARG_TYPE_ProfileID", "ui4", false },
            { "A_ARG_TYPE_URI", "string", false },
            { "A_ARG_TYPE_AppList", "string", false },
            { "A_ARG_TYPE_String", "string", false },
            { "A_ARG_TYPE_Bool", "string", false },
            { "A_ARG_TYPE_INT", "ui4", false },
            { "A_ARG_TYPE_AppCertificateInfo", "string", false },
        });
    }
    if (service == QLatin1String("TmClientProfile")) {
        const char *profile = "A_ARG_TYPE_ProfileID", *client = "A_ARG_TYPE_ClientProfile";
        return scpd({
            { "GetMaxNumProfiles", { { "NumProfilesAllowed", false, "MaxNumProfiles" } } },
            { "SetClientProfile", { { "ProfileID", true, profile }, { "ClientProfile", true, client },
                                    { "ResultProfile", false, client } } },
            { "GetClientProfile", { { "ProfileID", true, profile }, { "ClientProfile", false, client } } },
        }, {
            { "UnusedProfileIDs", "string", true },
            { "A_ARG_TYPE_ClientProfile", "string", false },
            { "A_ARG_TYPE_ProfileID", "ui4", false },
            { "A_ARG_TYPE_String", "string", false },
            { "A_ARG_TYPE_INT", "int", false },
            { "A_ARG_TYPE_Bool", "string", false },
            { "MaxNumProfiles", "ui2", false },
        });
    }
    if (service == QLatin1String("TmNotificationServer"))
        return scpd({}, {});
    return QByteArray();
}

// ------------------------------------------------------------ applications

QString appIdText(quint32 id)
{
    return QStringLiteral("0x%1").arg(id, 8, 16, QLatin1Char('0'));
}

bool parseAppId(const QString &text, quint32 *id)
{
    const QString t = text.trimmed();
    if (!t.startsWith(QLatin1String("0x"), Qt::CaseInsensitive) || t.size() < 3)
        return false;
    bool ok = false;
    const quint32 v = t.mid(2).toUInt(&ok, 16);
    if (ok)
        *id = v;
    return ok;
}

QVector<RtpEntry> rtpEntries()
{
    // The server for payload type 99 goes first: older head units take the
    // first RTP entry for the server.
    return {
        { kAppRtpFirst, 99, true, 10500 },
        { kAppRtpFirst + 1, 98, true, 10500 },
        { kAppRtpFirst + 2, 99, false, 10600 },
        { kAppRtpFirst + 3, 98, false, 10600 },
    };
}

QVector<quint32> advertisedApps(const Device &device, const Profile &profile, const QVector<App> &apps)
{
    QVector<quint32> ids { kAppVncServer };
    for (const App &app : apps)
        ids << app.id;
    if (profile.rtpEntries) {
        for (const RtpEntry &e : rtpEntries())
            ids << e.id;
    }
    if (!bluetoothAddressDigits(device.bluetoothAddress).isEmpty())
        ids << kAppBluetoothA2dp << kAppBluetoothHfp;
    if (profile.attestationEntry)
        ids << kAppAttestation;
    return ids;
}

QString appListing(const Device &device, const Profile &profile, const QVector<App> &apps,
                   const QHash<quint32, QString> &status)
{
    const QString icon = QStringLiteral("<iconList><icon><mimetype>image/png</mimetype><width>128</width>"
                                        "<height>128</height><depth>24</depth>")
        + element("url", device.baseUrl() + QLatin1String(kIconPath)) + QStringLiteral("</icon></iconList>");
    const QString allowed = profile.allowedProfileIds ? QStringLiteral("<allowedProfileIDs>0</allowedProfileIDs>")
                                                      : QString();
    auto busy = [&status](quint32 id) {
        const QString s = status.value(id);
        return s == QLatin1String(kStatusForeground) || s == QLatin1String(kStatusBackground);
    };

    QString x = QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>");
    x += profile.appListNamespace
        ? QStringLiteral("<appList xmlns=\"urn:schemas-upnp-org:tmapplicationserver:applist-1-0\">")
        : QStringLiteral("<appList>");

    // The stand-alone VNC server: protocol VNC, category "server functionality".
    x += QStringLiteral("<app>") + element("appID", appIdText(kAppVncServer))
        + element("name", device.friendlyName + QStringLiteral(" VNC Server")) + icon + allowed
        + QStringLiteral("<remotingInfo><protocolID>VNC</protocolID></remotingInfo><appInfo>")
        + element("appCategory", hex(0xF0000001, 8));
    if (profile.serverTrustLevel)
        x += element("trustLevel", QStringLiteral("0x%1").arg(profile.serverTrustLevel, 0, 16));
    x += QStringLiteral("</appInfo>")
        + element("resourceStatus", busy(kAppVncServer) ? QStringLiteral("busy") : QStringLiteral("free"))
        + QStringLiteral("</app>");

    // The application's screens, remoted over that VNC server.
    for (const App &app : apps) {
        const QString trust = QStringLiteral("0x%1").arg(app.trustLevel, 4, 16, QLatin1Char('0'));
        x += QStringLiteral("<app>") + element("appID", appIdText(app.id)) + element("name", app.name);
        if (!app.description.isEmpty())
            x += element("description", app.description);
        x += icon + allowed + QStringLiteral("<remotingInfo><protocolID>VNC</protocolID></remotingInfo><appInfo>")
            + element("appCategory", hex(app.category, 8)) + element("trustLevel", trust)
            + QStringLiteral("</appInfo><displayInfo>") + element("contentCategory", hex(app.contentCategory, 8))
            + element("trustLevel", trust) + QStringLiteral("</displayInfo></app>");
    }

    if (profile.rtpEntries) {
        for (const RtpEntry &e : rtpEntries()) {
            const QString kind = e.server ? QStringLiteral("Server") : QStringLiteral("Client");
            x += QStringLiteral("<app>") + element("appID", appIdText(e.id))
                + element("name", QStringLiteral("RTP %1 %2").arg(kind).arg(e.payloadType))
                + element("description", QStringLiteral("RTP Audio ") + kind) + allowed
                + QStringLiteral("<remotingInfo><protocolID>RTP</protocolID>")
                + element("format", QString::number(e.payloadType))
                + element("direction", e.server ? QStringLiteral("out") : QStringLiteral("in"))
                + QStringLiteral("<audioIPL>4800</audioIPL><audioMPL>9600</audioMPL></remotingInfo><appInfo>")
                + element("appCategory", e.server ? hex(0xF0000001, 8) : hex(0xF0000002, 8))
                + QStringLiteral("<trustLevel>0x80</trustLevel></appInfo><audioInfo>")
                + element("audioType", e.server ? QStringLiteral("application") : QStringLiteral("phone"))
                // Media audio out for the server, voice command in for the client.
                + element("contentCategory", e.server ? QStringLiteral("0x2") : QStringLiteral("0x10"))
                + QStringLiteral("<contentRules>0x0</contentRules><trustLevel>0x80</trustLevel></audioInfo>"
                                 "<resourceStatus>free</resourceStatus></app>");
        }
    }

    // The phone's own Bluetooth audio, so the car can pick it as the audio link.
    if (!bluetoothAddressDigits(device.bluetoothAddress).isEmpty()) {
        x += QStringLiteral("<app>") + element("appID", appIdText(kAppBluetoothA2dp))
            + QStringLiteral("<name>Bluetooth Audio</name>") + allowed
            + QStringLiteral("<remotingInfo><protocolID>BTA2DP</protocolID><direction>out</direction></remotingInfo>"
                             "<audioInfo><audioType>application</audioType><contentCategory>0x2</contentCategory>"
                             "</audioInfo><resourceStatus>free</resourceStatus></app>");
        x += QStringLiteral("<app>") + element("appID", appIdText(kAppBluetoothHfp))
            + QStringLiteral("<name>Bluetooth Phone</name>") + allowed
            + QStringLiteral("<remotingInfo><protocolID>BTHFP</protocolID><direction>bi</direction></remotingInfo>"
                             "<audioInfo><audioType>phone</audioType><contentCategory>0x11</contentCategory>"
                             "</audioInfo><resourceStatus>free</resourceStatus></app>");
    }

    if (profile.attestationEntry) {
        x += QStringLiteral("<app>") + element("appID", appIdText(kAppAttestation))
            + QStringLiteral("<name>Device Attestation</name><remotingInfo><protocolID>DAP</protocolID>")
            + element("format", profile.mirrorLinkVersion.isEmpty() ? QStringLiteral("1.0") : profile.mirrorLinkVersion)
            + QStringLiteral("</remotingInfo><appInfo>") + element("appCategory", hex(0xF0000001, 8))
            + QStringLiteral("</appInfo></app>");
    }
    x += QStringLiteral("</appList>");
    return x;
}

QString appStatusList(const QVector<QPair<QString, QString>> &entries)
{
    QString x = QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                               "<appStatusList xmlns=\"urn:schemas-upnp-org:tmapplicationserver:appstatus-1-0\">");
    for (const auto &e : entries) {
        x += QStringLiteral("<appStatus>") + element("appID", e.first)
            + QStringLiteral("<status><profileID>0</profileID>") + element("statusType", e.second)
            + QStringLiteral("</status></appStatus>");
    }
    x += QStringLiteral("</appStatusList>");
    return x;
}

QString appIdList(const QVector<quint32> &ids)
{
    QStringList l;
    for (quint32 id : ids)
        l << appIdText(id);
    return l.join(QLatin1Char(','));
}

QString ClientProfile::describe() const
{
    QStringList parts;
    if (!manufacturer.isEmpty())
        parts << manufacturer;
    if (!modelName.isEmpty())
        parts << modelName;
    if (!modelNumber.isEmpty() && modelNumber != QLatin1String("0"))
        parts << modelNumber;
    QString s = parts.isEmpty() ? QStringLiteral("unnamed head unit") : parts.join(QLatin1Char(' '));
    if (!mirrorLinkVersion.isEmpty())
        s += QStringLiteral(", MirrorLink ") + mirrorLinkVersion;
    if (!rtpPayloadTypes.isEmpty())
        s += QStringLiteral(", RTP payload types ") + rtpPayloadTypes;
    if (!bluetoothAddress.isEmpty())
        s += QStringLiteral(", has Bluetooth");
    return s;
}

ClientProfile parseClientProfile(const QString &xml)
{
    ClientProfile p;
    p.clientId = xmlElementText(xml, QStringLiteral("clientID"));
    p.friendlyName = xmlElementText(xml, QStringLiteral("friendlyName"));
    p.manufacturer = xmlElementText(xml, QStringLiteral("manufacturer"));
    p.modelName = xmlElementText(xml, QStringLiteral("modelName"));
    p.modelNumber = xmlElementText(xml, QStringLiteral("modelNumber"));
    p.bluetoothAddress = xmlElementText(xml, QStringLiteral("bdAddr"));
    p.rtpPayloadTypes = xmlElementText(xml, QStringLiteral("payloadType"));
    const QRegularExpression version(
        QStringLiteral("<(?:[\\w.-]+:)?mirrorLinkVersion(?:\\s[^>]*)?>(.*?)</(?:[\\w.-]+:)?mirrorLinkVersion\\s*>"),
        QRegularExpression::DotMatchesEverythingOption);
    const QRegularExpressionMatch m = version.match(xml);
    if (m.hasMatch()) {
        const QString major = xmlElementText(m.captured(1), QStringLiteral("majorVersion"));
        const QString minor = xmlElementText(m.captured(1), QStringLiteral("minorVersion"));
        if (!major.isEmpty())
            p.mirrorLinkVersion = major + QLatin1Char('.') + (minor.isEmpty() ? QStringLiteral("0") : minor);
    }
    return p;
}

QString defaultClientProfile()
{
    return QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                          "<clientProfile xmlns=\"urn:schemas-upnp-org:tmclientprofile:clientprofile-1-0\">"
                          "<clientID>default</clientID><manufacturer>default</manufacturer>"
                          "<modelNumber>0</modelNumber></clientProfile>");
}

// ------------------------------------------------------------------- SOAP

bool parseSoapRequest(const QByteArray &body, const QString &soapAction, SoapRequest *request, QString *error)
{
    auto fail = [error](const QString &why) {
        if (error)
            *error = why;
        return false;
    };
    QString header = soapAction.trimmed();
    if (header.startsWith(QLatin1Char('"')) && header.endsWith(QLatin1Char('"')) && header.size() >= 2)
        header = header.mid(1, header.size() - 2);
    const int hash = header.lastIndexOf(QLatin1Char('#'));
    if (hash <= 0 || hash == header.size() - 1)
        return fail(QStringLiteral("no usable SOAPACTION header (\"%1\")").arg(soapAction));
    request->serviceType = header.left(hash);
    request->action = header.mid(hash + 1);
    request->arguments.clear();

    // The arguments are the children of <u:Action>. Their values are XML
    // documents more often than not, entity-escaped once (the specification)
    // or nested as they are (some head units), so they are cut out as text
    // rather than parsed as a tree.
    const QString text = QString::fromUtf8(body);
    const QString action = QRegularExpression::escape(request->action);
    const QRegularExpression block(
        QStringLiteral("<(?:[\\w.-]+:)?%1(?:\\s[^>]*)?>(.*?)</(?:[\\w.-]+:)?%1\\s*>").arg(action),
        QRegularExpression::DotMatchesEverythingOption);
    const QRegularExpressionMatch m = block.match(text);
    if (!m.hasMatch()) {
        // <u:Action/> carries no arguments; anything else is not this action.
        const QRegularExpression empty(QStringLiteral("<(?:[\\w.-]+:)?%1(?:\\s[^>]*)?/>").arg(action));
        if (empty.match(text).hasMatch())
            return true;
        return fail(QStringLiteral("the body has no <%1> element").arg(request->action));
    }
    static const QRegularExpression argument(
        QStringLiteral("<([\\w.-]+)(?:\\s[^>]*)?>(.*?)</\\1\\s*>|<([\\w.-]+)(?:\\s[^>]*)?/>"),
        QRegularExpression::DotMatchesEverythingOption);
    QRegularExpressionMatchIterator it = argument.globalMatch(m.captured(1));
    while (it.hasNext()) {
        const QRegularExpressionMatch a = it.next();
        if (!a.captured(3).isEmpty()) {
            request->arguments.insert(a.captured(3), QString());
            continue;
        }
        QString value = a.captured(2);
        const QString trimmed = value.trimmed();
        if (trimmed.startsWith(QLatin1String("<![CDATA[")) && trimmed.endsWith(QLatin1String("]]>")))
            value = trimmed.mid(9, trimmed.size() - 12);
        else if (!trimmed.startsWith(QLatin1Char('<')))
            value = xmlUnescape(value); // nested XML is taken as it is
        request->arguments.insert(a.captured(1), value);
    }
    return true;
}

QByteArray soapResponse(const SoapRequest &request, const Arguments &out)
{
    QString x = QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                               "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                               "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n<s:Body>\n");
    x += QStringLiteral("<u:%1Response xmlns:u=\"%2\">\n").arg(request.action, xmlEscape(request.serviceType));
    for (const auto &arg : out) {
        // Element content: quotes stay as they are, so a document passed as a
        // value is escaped exactly once.
        QString value = arg.second;
        value.replace(QLatin1Char('&'), QLatin1String("&amp;"))
            .replace(QLatin1Char('<'), QLatin1String("&lt;"))
            .replace(QLatin1Char('>'), QLatin1String("&gt;"));
        x += QStringLiteral("<%1>%2</%1>\n").arg(arg.first, value);
    }
    x += QStringLiteral("</u:%1Response>\n</s:Body>\n</s:Envelope>\n").arg(request.action);
    return x.toUtf8();
}

QByteArray soapFault(int errorCode, const QString &description)
{
    return QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                          "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                          "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n<s:Body>\n<s:Fault>\n"
                          "<faultcode>s:Client</faultcode>\n<faultstring>UPnPError</faultstring>\n<detail>\n"
                          "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">\n"
                          "<errorCode>%1</errorCode>\n<errorDescription>%2</errorDescription>\n"
                          "</UPnPError>\n</detail>\n</s:Fault>\n</s:Body>\n</s:Envelope>\n")
        .arg(errorCode).arg(xmlEscape(description)).toUtf8();
}

// ------------------------------------------------------------------- SSDP

static QString uuidTarget(const Device &device)
{
    return QStringLiteral("uuid:") + device.uuid;
}

static QString usn(const Device &device, const QString &target)
{
    const QString uuid = uuidTarget(device);
    return target == uuid ? uuid : uuid + QStringLiteral("::") + target;
}

static QString location(const Device &device)
{
    return device.baseUrl() + QLatin1String(kDescriptionPath);
}

QStringList ssdpTargets(const Device &device, const Profile &profile)
{
    QStringList t { QLatin1String(kRootDevice), uuidTarget(device), QLatin1String(kDeviceType) };
    for (const QString &service : services(profile))
        t << serviceType(service);
    return t;
}

QByteArray ssdpNotify(const Device &device, const QString &target, bool alive, int maxAgeSeconds)
{
    QString m = QStringLiteral("NOTIFY * HTTP/1.1\r\nHOST: %1:%2\r\n").arg(QLatin1String(kSsdpGroup)).arg(kSsdpPort);
    if (alive) {
        m += QStringLiteral("CACHE-CONTROL: max-age=%1\r\nLOCATION: %2\r\n").arg(maxAgeSeconds).arg(location(device));
        m += QStringLiteral("NT: %1\r\nNTS: ssdp:alive\r\nSERVER: %2\r\n").arg(target, QLatin1String(kServerHeader));
    } else {
        m += QStringLiteral("NT: %1\r\nNTS: ssdp:byebye\r\n").arg(target);
    }
    m += QStringLiteral("USN: %1\r\n\r\n").arg(usn(device, target));
    return m.toUtf8();
}

QString ssdpSearchTarget(const QByteArray &datagram)
{
    if (!datagram.startsWith("M-SEARCH"))
        return QString();
    const QList<QByteArray> lines = datagram.split('\n');
    for (const QByteArray &raw : lines) {
        const QByteArray line = raw.trimmed();
        if (line.size() > 3 && line.left(3).toUpper() == "ST:")
            return QString::fromUtf8(line.mid(3).trimmed());
    }
    return QLatin1String(kRootDevice); // a search without ST: answer as the root device
}

QStringList ssdpMatches(const Device &device, const Profile &profile, const QString &searchTarget)
{
    const QStringList targets = ssdpTargets(device, profile);
    if (searchTarget == QLatin1String("ssdp:all"))
        return targets;
    return targets.contains(searchTarget) ? QStringList { searchTarget } : QStringList();
}

QByteArray ssdpSearchResponse(const Device &device, const QString &target, int maxAgeSeconds)
{
    return QStringLiteral("HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=%1\r\nEXT:\r\nLOCATION: %2\r\n"
                          "SERVER: %3\r\nST: %4\r\nUSN: %5\r\n\r\n")
        .arg(maxAgeSeconds).arg(location(device), QLatin1String(kServerHeader), target, usn(device, target))
        .toUtf8();
}

// ------------------------------------------------------------- GENA events

QStringList parseCallbackHeader(const QString &value)
{
    QStringList urls;
    static const QRegularExpression url(QStringLiteral("<([^>]+)>"));
    QRegularExpressionMatchIterator it = url.globalMatch(value);
    while (it.hasNext())
        urls << it.next().captured(1).trimmed();
    return urls;
}

QByteArray eventPropertySet(const Arguments &properties)
{
    QString x = QStringLiteral("<?xml version=\"1.0\"?><e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">");
    for (const auto &p : properties) {
        QString value = p.second;
        value.replace(QLatin1Char('&'), QLatin1String("&amp;"))
            .replace(QLatin1Char('<'), QLatin1String("&lt;"))
            .replace(QLatin1Char('>'), QLatin1String("&gt;"));
        x += QStringLiteral("<e:property><%1>%2</%1></e:property>").arg(p.first, value);
    }
    x += QStringLiteral("</e:propertyset>");
    return x.toUtf8();
}

QByteArray eventNotifyRequest(const QString &callbackUrl, const QString &sid, quint32 sequence,
                              const QByteArray &body, QString *host, quint16 *port)
{
    const QUrl url(callbackUrl);
    if (!url.isValid() || url.scheme().toLower() != QLatin1String("http") || url.host().isEmpty())
        return QByteArray();
    const quint16 p = quint16(url.port(80));
    if (host)
        *host = url.host();
    if (port)
        *port = p;
    QString path = url.path(QUrl::FullyEncoded);
    if (path.isEmpty())
        path = QStringLiteral("/");
    if (url.hasQuery())
        path += QLatin1Char('?') + url.query(QUrl::FullyEncoded);
    QByteArray r = QStringLiteral("NOTIFY %1 HTTP/1.1\r\nHOST: %2:%3\r\nCONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
                                  "NT: upnp:event\r\nNTS: upnp:propchange\r\nSID: %4\r\nSEQ: %5\r\n"
                                  "CONTENT-LENGTH: %6\r\nCONNECTION: close\r\n\r\n")
                       .arg(path, url.host()).arg(p).arg(sid).arg(sequence).arg(body.size()).toUtf8();
    r += body;
    return r;
}

// ------------------------------------------------------------------- HTTP

static constexpr int kMaxHttpHeader = 64 * 1024;
static constexpr int kMaxHttpBody = 1024 * 1024;

int parseHttpRequest(const QByteArray &buffer, HttpRequest *request)
{
    const int headEnd = buffer.indexOf("\r\n\r\n");
    if (headEnd < 0)
        return buffer.size() > kMaxHttpHeader ? -1 : 0;
    const QList<QByteArray> lines = buffer.left(headEnd).split('\n');
    const QList<QByteArray> start = lines.value(0).trimmed().split(' ');
    if (start.size() != 3 || !start.at(2).startsWith("HTTP/") || start.at(0).isEmpty())
        return -1;
    for (const char c : start.at(0)) {
        if (c < 'A' || c > 'Z')
            return -1;
    }
    request->method = start.at(0);
    // Origin form, or the absolute form a proxy-minded client sends. Head units
    // join URLBase and a path that both carry a slash ("//ctrl/...").
    QByteArray target = start.at(1);
    if (target.startsWith("http://")) {
        const int slash = target.indexOf('/', 7);
        target = slash < 0 ? QByteArray("/") : target.mid(slash);
    }
    int lead = 0;
    while (lead < target.size() && target.at(lead) == '/')
        ++lead;
    request->path = QLatin1Char('/') + QString::fromUtf8(target.mid(lead));
    request->headers.clear();
    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        const int colon = line.indexOf(':');
        if (colon <= 0)
            continue;
        request->headers.insert(line.left(colon).trimmed().toLower(), line.mid(colon + 1).trimmed());
    }
    bool ok = true;
    const QByteArray lengthText = request->headers.value("content-length");
    const int length = lengthText.isEmpty() ? 0 : lengthText.toInt(&ok);
    if (!ok || length < 0 || length > kMaxHttpBody)
        return -1;
    const int total = headEnd + 4 + length;
    if (buffer.size() < total)
        return 0;
    request->body = buffer.mid(headEnd + 4, length);
    return total;
}

static const char *reasonPhrase(int status)
{
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 412: return "Precondition Failed";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    default: return "Status";
    }
}

QByteArray httpResponse(int status, const QByteArray &contentType, const QByteArray &body,
                        const HttpHeaders &headers, bool withBody)
{
    QByteArray r = "HTTP/1.1 " + QByteArray::number(status) + ' ' + reasonPhrase(status) + "\r\n";
    r += QByteArray("SERVER: ") + kServerHeader + "\r\n";
    if (!contentType.isEmpty())
        r += "CONTENT-TYPE: " + contentType + "\r\n";
    for (const auto &h : headers)
        r += h.first + ": " + h.second + "\r\n";
    r += "CONTENT-LENGTH: " + QByteArray::number(body.size()) + "\r\nCONNECTION: close\r\n\r\n";
    if (withBody)
        r += body;
    return r;
}

// ------------------------------------------------- device attestation (DAP)

bool takeAttestationRequest(QByteArray *buffer, QString *request)
{
    // Bare XML documents on the stream, with no length in front.
    static const QRegularExpression end(QStringLiteral("</(?:[\\w.-]+:)?attestationRequest\\s*>"));
    const QString text = QString::fromLatin1(*buffer);
    const QRegularExpressionMatch m = end.match(text);
    if (!m.hasMatch())
        return false;
    *request = QString::fromUtf8(buffer->left(m.capturedEnd()));
    buffer->remove(0, m.capturedEnd());
    return true;
}

QByteArray attestationUnavailable(const QString &request, const QString &serverVersion)
{
    const QStringList ours = serverVersion.split(QLatin1Char('.'));
    int major = ours.value(0, QStringLiteral("1")).toInt();
    int minor = ours.value(1, QStringLiteral("0")).toInt();
    bool okMajor = false, okMinor = false;
    const int theirMajor = xmlElementText(request, QStringLiteral("majorVersion")).toInt(&okMajor);
    const int theirMinor = xmlElementText(request, QStringLiteral("minorVersion")).toInt(&okMinor);
    if (okMajor && okMinor && (theirMajor < major || (theirMajor == major && theirMinor < minor))) {
        major = theirMajor;
        minor = theirMinor;
    }
    // Result 1: component not existing or attestation not available.
    return QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?><attestationResponse><version>"
                          "<majorVersion>%1</majorVersion><minorVersion>%2</minorVersion></version>"
                          "<result>1</result></attestationResponse>")
        .arg(major).arg(minor).toUtf8();
}

} // namespace mirrorlink
} // namespace carfish
