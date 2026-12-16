// The UPnP side of MirrorLink (mirrorlinkupnp.h): what the phone announces,
// describes and answers. Several cases come from what a VW MIB2 head unit sent
// and needed (see docs/head-units.md).
#include <carfish/mirrorlinkupnp.h>

#include <QtTest>
#include <QXmlStreamReader>

using namespace carfish::mirrorlink;

static bool wellFormed(const QByteArray &xml, QString *error = nullptr)
{
    QXmlStreamReader reader(xml);
    while (!reader.atEnd())
        reader.readNext();
    if (error)
        *error = reader.errorString();
    return !reader.hasError();
}

static Device testDevice()
{
    Device d;
    d.address = QStringLiteral("192.168.7.2");
    d.httpPort = 8080;
    d.friendlyName = QStringLiteral("Tom & Jerry's phone");
    d.uuid = QStringLiteral("c8cba096-5abe-47ac-9c14-3267d7c94ce6");
    return d;
}

static QVector<App> homeApp()
{
    App a;
    a.name = QStringLiteral("Home");
    return { a };
}

class TestMirrorLinkUpnp : public QObject
{
    Q_OBJECT
private slots:
    void escaping()
    {
        QCOMPARE(xmlEscape(QStringLiteral("a<b>&\"c'")), QStringLiteral("a&lt;b&gt;&amp;&quot;c&apos;"));
        QCOMPARE(xmlUnescape(QStringLiteral("a&lt;b&gt;&amp;&quot;c&apos;&#65;&#x42;")), QStringLiteral("a<b>&\"c'AB"));
        // Not entities: left alone.
        QCOMPARE(xmlUnescape(QStringLiteral("AT&T; a & b &unknown;")), QStringLiteral("AT&T; a & b &unknown;"));
        // Once only: an escaped document inside an escaped document stays escaped.
        QCOMPARE(xmlUnescape(QStringLiteral("&amp;lt;")), QStringLiteral("&lt;"));
    }

    void elementText()
    {
        const QString xml = QStringLiteral("<a><ns:modelName attr=\"1\"> VW &amp; Co </ns:modelName><x/></a>");
        QCOMPARE(xmlElementText(xml, QStringLiteral("modelName")), QStringLiteral("VW & Co"));
        QCOMPARE(xmlElementText(xml, QStringLiteral("missing")), QString());
    }

    void appIds()
    {
        quint32 id = 0;
        QVERIFY(parseAppId(QStringLiteral("0x00000001"), &id));
        QCOMPARE(id, 1u);
        QVERIFY(parseAppId(QStringLiteral("0x1"), &id)); // a MIB2 launches 0x00000001 and then asks about 0x1
        QCOMPARE(id, 1u);
        QVERIFY(parseAppId(QStringLiteral(" 0X45aB "), &id));
        QCOMPARE(id, 0x45abu);
        QVERIFY(!parseAppId(QStringLiteral("1"), &id));
        QVERIFY(!parseAppId(QStringLiteral("0x"), &id));
        QVERIFY(!parseAppId(QStringLiteral("0xzz"), &id));
        QVERIFY(!parseAppId(QStringLiteral("*"), &id));
        QCOMPARE(appIdText(0x2), QStringLiteral("0x00000002"));
        QCOMPARE(appIdList({ 1, 2 }), QStringLiteral("0x00000001,0x00000002"));
    }

    void description()
    {
        const Device device = testDevice();
        const QByteArray xml = deviceDescription(device, Profile::phoneLike());
        QString error;
        QVERIFY2(wellFormed(xml, &error), qPrintable(error));
        const QString text = QString::fromUtf8(xml);
        QVERIFY(text.contains(QStringLiteral("<deviceType>urn:schemas-upnp-org:device:TmServerDevice:1</deviceType>")));
        QVERIFY(text.contains(QStringLiteral("<friendlyName>Tom &amp; Jerry&apos;s phone</friendlyName>")));
        QVERIFY(text.contains(QStringLiteral("<UDN>uuid:c8cba096-5abe-47ac-9c14-3267d7c94ce6</UDN>")));
        QVERIFY(text.contains(QStringLiteral("<URLBase>http://192.168.7.2:8080/</URLBase>")));
        QVERIFY(text.contains(QStringLiteral("<serviceId>urn:upnp-org:serviceId:TmApplicationServer1</serviceId>")));
        QVERIFY(text.contains(QStringLiteral("<controlURL>/ctrl/TmClientProfile</controlURL>")));
        QVERIFY(text.contains(QStringLiteral("TmNotificationServer")));
        // No version: the head unit assumes MirrorLink 1.0, which needs no attestation.
        QVERIFY(!text.contains(QStringLiteral("X_mirrorLinkVersion")));
        QVERIFY(!text.contains(QStringLiteral("X_connectivity")));

        const QString v11 = QString::fromUtf8(deviceDescription(device, Profile::specification11()));
        QVERIFY(v11.contains(QStringLiteral("<X_mirrorLinkVersion xmlns=\"urn:schemas-carconnectivity-org:ml-1-1\">"
                                            "<majorVersion>1</majorVersion><minorVersion>1</minorVersion>")));
        QVERIFY(!v11.contains(QStringLiteral("TmNotificationServer")));

        Device bt = device;
        bt.bluetoothAddress = QStringLiteral("aa:bb:cc:00:11:22");
        const QByteArray withBt = deviceDescription(bt, Profile::phoneLike());
        QVERIFY(wellFormed(withBt));
        QVERIFY(withBt.contains("<X_connectivity xmlns=\"urn:schemas-carconnectivity-org:ml-1-0\"><bluetooth>"
                                "<bdAddr>AABBCC001122</bdAddr><startConnection>false</startConnection>"));
        QCOMPARE(bluetoothAddressDigits(QStringLiteral("not an address")), QString());
    }

    void serviceDescriptions()
    {
        for (const char *name : { "TmApplicationServer", "TmClientProfile", "TmNotificationServer" }) {
            const QByteArray scpd = serviceDescription(QString::fromLatin1(name));
            QString error;
            QVERIFY2(wellFormed(scpd, &error), qPrintable(error));
        }
        const QByteArray app = serviceDescription(QStringLiteral("TmApplicationServer"));
        for (const char *action : { "GetApplicationList", "LaunchApplication", "TerminateApplication",
                                    "GetApplicationStatus", "GetApplicationCertificateInfo" })
            QVERIFY2(app.contains(QByteArray("<name>") + action + "</name>"), action);
        QVERIFY(app.contains("<stateVariable sendEvents=\"yes\"><name>AppStatusUpdate</name>"));
        QVERIFY(app.contains("<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_AppID</name><dataType>string</dataType>"));
        const QByteArray client = serviceDescription(QStringLiteral("TmClientProfile"));
        QVERIFY(client.contains("<name>SetClientProfile</name>"));
        QVERIFY(client.contains("<name>NumProfilesAllowed</name><direction>out</direction>"
                                "<relatedStateVariable>MaxNumProfiles</relatedStateVariable>"));
        QVERIFY(client.contains("<stateVariable sendEvents=\"yes\"><name>UnusedProfileIDs</name>"));
        QVERIFY(serviceDescription(QStringLiteral("../etc/passwd")).isEmpty());
    }

    void appListPhoneLike()
    {
        const Device device = testDevice();
        const Profile profile = Profile::phoneLike();
        QHash<quint32, QString> status;
        const QString list = appListing(device, profile, homeApp(), status);
        QString error;
        QVERIFY2(wellFormed(list.toUtf8(), &error), qPrintable(error));
        // The VNC server first: protocol VNC, category "server functionality".
        QVERIFY(list.startsWith(QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?><appList><app><appID>0x00000001</appID>")));
        QVERIFY(list.contains(QStringLiteral("<remotingInfo><protocolID>VNC</protocolID></remotingInfo>"
                                             "<appInfo><appCategory>0xF0000001</appCategory><trustLevel>0x80</trustLevel></appInfo>"
                                             "<resourceStatus>free</resourceStatus>")));
        QVERIFY(list.contains(QStringLiteral("<url>http://192.168.7.2:8080/icon/app.png</url>")));
        QVERIFY(list.contains(QStringLiteral("<allowedProfileIDs>0</allowedProfileIDs>")));
        // The home screen application.
        QVERIFY(list.contains(QStringLiteral("<appID>0x00000002</appID><name>Home</name>")));
        QVERIFY(list.contains(QStringLiteral("<appInfo><appCategory>0x00010001</appCategory><trustLevel>0x0080</trustLevel></appInfo>")));
        // RTP: the server for payload type 99 before every other RTP entry.
        const int rtp99 = list.indexOf(QStringLiteral("<name>RTP Server 99</name>"));
        QVERIFY(rtp99 > 0);
        QVERIFY(rtp99 < list.indexOf(QStringLiteral("<name>RTP Server 98</name>")));
        QVERIFY(rtp99 < list.indexOf(QStringLiteral("<name>RTP Client 99</name>")));
        QVERIFY(list.contains(QStringLiteral("<protocolID>RTP</protocolID><format>99</format><direction>out</direction>")));
        QVERIFY(!list.contains(QStringLiteral("DAP")));
        QVERIFY(!list.contains(QStringLiteral("BTA2DP")));
        QCOMPARE(advertisedApps(device, profile, homeApp()), (QVector<quint32> { 1, 2, 5, 6, 7, 8 }));

        // A running VNC server is "busy", so the list never contradicts the status.
        status.insert(kAppVncServer, QLatin1String(kStatusForeground));
        QVERIFY(appListing(device, profile, homeApp(), status).contains(QStringLiteral("<resourceStatus>busy</resourceStatus>")));
    }

    void appListOtherProfiles()
    {
        Device device = testDevice();
        const QString spec = appListing(device, Profile::specification10(), homeApp(), {});
        QVERIFY(wellFormed(spec.toUtf8()));
        QVERIFY(spec.contains(QStringLiteral("<appList xmlns=\"urn:schemas-upnp-org:tmapplicationserver:applist-1-0\">")));
        QVERIFY(!spec.contains(QStringLiteral("RTP")));
        QVERIFY(!spec.contains(QStringLiteral("allowedProfileIDs")));
        QVERIFY(spec.contains(QStringLiteral("<appInfo><appCategory>0xF0000001</appCategory></appInfo>")));

        const QString v11 = appListing(device, Profile::specification11(), homeApp(), {});
        QVERIFY(v11.contains(QStringLiteral("<appID>0x00000003</appID><name>Device Attestation</name>"
                                            "<remotingInfo><protocolID>DAP</protocolID><format>1.1</format>")));
        QCOMPARE(advertisedApps(device, Profile::specification11(), homeApp()), (QVector<quint32> { 1, 2, 3 }));

        device.bluetoothAddress = QStringLiteral("AABBCC001122");
        const QString bt = appListing(device, Profile::specification10(), homeApp(), {});
        QVERIFY(wellFormed(bt.toUtf8()));
        QVERIFY(bt.contains(QStringLiteral("<protocolID>BTA2DP</protocolID><direction>out</direction>")));
        QVERIFY(bt.contains(QStringLiteral("<protocolID>BTHFP</protocolID><direction>bi</direction>")));
        QCOMPARE(advertisedApps(device, Profile::specification10(), homeApp()), (QVector<quint32> { 1, 2, 9, 10 }));

        // Names are text: escaped once.
        App odd;
        odd.id = kAppFirstCustom;
        odd.name = QStringLiteral("Maps & <more>");
        const QString escaped = appListing(testDevice(), Profile::specification10(), { odd }, {});
        QVERIFY(wellFormed(escaped.toUtf8()));
        QVERIFY(escaped.contains(QStringLiteral("<name>Maps &amp; &lt;more&gt;</name>")));
    }

    void appStatus()
    {
        const QString xml = appStatusList({ qMakePair(QStringLiteral("0x1"), QLatin1String(kStatusForeground)) });
        QVERIFY(wellFormed(xml.toUtf8()));
        QVERIFY(xml.contains(QStringLiteral("<appStatus><appID>0x1</appID><status><profileID>0</profileID>"
                                            "<statusType>Foreground</statusType></status></appStatus>")));
    }

    // The request exactly as a VW MIB2 sends it: the profile entity-escaped once.
    void soapSetClientProfile()
    {
        const QByteArray body =
            "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
            "<u:SetClientProfile xmlns:u=\"urn:schemas-upnp-org:service:TmClientProfile:1\"><ProfileID>0</ProfileID>"
            "<ClientProfile>&lt;clientProfile&gt;&lt;clientID&gt;VWAG_VOLKSWAGEN&lt;/clientID&gt;"
            "&lt;manufacturer&gt;VWAG_VOLKSWAGEN&lt;/manufacturer&gt;&lt;modelName&gt;VW-Mibstd2&lt;/modelName&gt;"
            "&lt;modelNumber&gt;0&lt;/modelNumber&gt;&lt;connectivity&gt;&lt;bluetooth&gt;&lt;bdAddr&gt;020000001234"
            "&lt;/bdAddr&gt;&lt;/bluetooth&gt;&lt;/connectivity&gt;&lt;rtpStreaming&gt;&lt;payloadType&gt;98,99"
            "&lt;/payloadType&gt;&lt;/rtpStreaming&gt;&lt;/clientProfile&gt;</ClientProfile>"
            "</u:SetClientProfile></s:Body></s:Envelope>\r\n";
        SoapRequest request;
        QString error;
        QVERIFY2(parseSoapRequest(body, QStringLiteral("\"urn:schemas-upnp-org:service:TmClientProfile:1#SetClientProfile\""),
                                  &request, &error), qPrintable(error));
        QCOMPARE(request.serviceType, QStringLiteral("urn:schemas-upnp-org:service:TmClientProfile:1"));
        QCOMPARE(request.action, QStringLiteral("SetClientProfile"));
        QCOMPARE(request.argument(QStringLiteral("ProfileID")), QStringLiteral("0"));
        const QString profileXml = request.argument(QStringLiteral("ClientProfile"));
        QVERIFY(profileXml.startsWith(QStringLiteral("<clientProfile><clientID>VWAG_VOLKSWAGEN</clientID>")));

        const ClientProfile profile = parseClientProfile(profileXml);
        QCOMPARE(profile.manufacturer, QStringLiteral("VWAG_VOLKSWAGEN"));
        QCOMPARE(profile.modelName, QStringLiteral("VW-Mibstd2"));
        QCOMPARE(profile.bluetoothAddress, QStringLiteral("020000001234"));
        QCOMPARE(profile.rtpPayloadTypes, QStringLiteral("98,99"));
        QVERIFY(profile.describe().contains(QStringLiteral("VW-Mibstd2")));

        // The profile goes back escaped exactly once: the head unit must get
        // its profile, not "&amp;lt;clientProfile".
        const QByteArray response = soapResponse(request, { { QStringLiteral("ResultProfile"), profileXml } });
        QVERIFY(wellFormed(response));
        QVERIFY(response.contains("<u:SetClientProfileResponse xmlns:u=\"urn:schemas-upnp-org:service:TmClientProfile:1\">"));
        QVERIFY(response.contains("<ResultProfile>&lt;clientProfile&gt;&lt;clientID&gt;VWAG_VOLKSWAGEN&lt;/clientID&gt;"));
        QVERIFY(!response.contains("&amp;lt;"));
        QCOMPARE(xmlElementText(QString::fromUtf8(response), QStringLiteral("ResultProfile")), profileXml);
    }

    void soapVariants()
    {
        SoapRequest request;
        QString error;
        // Unquoted header, another prefix, an argument that is nested XML and an empty one.
        const QByteArray nested = "<e:Envelope><e:Body><m:SetClientProfile xmlns:m=\"x\"><ProfileID>0</ProfileID>"
                                  "<ClientProfile><clientProfile><clientID>A &amp; B</clientID></clientProfile></ClientProfile>"
                                  "<Empty/></m:SetClientProfile></e:Body></e:Envelope>";
        QVERIFY(parseSoapRequest(nested, QStringLiteral("urn:x:service:TmClientProfile:1#SetClientProfile"), &request, &error));
        QCOMPARE(request.argument(QStringLiteral("ClientProfile")),
                 QStringLiteral("<clientProfile><clientID>A &amp; B</clientID></clientProfile>"));
        QVERIFY(request.arguments.contains(QStringLiteral("Empty")));
        QCOMPARE(parseClientProfile(request.argument(QStringLiteral("ClientProfile"))).clientId, QStringLiteral("A & B"));

        const QByteArray noArgs = "<s:Envelope><s:Body><u:GetMaxNumProfiles xmlns:u=\"x\"/></s:Body></s:Envelope>";
        QVERIFY(parseSoapRequest(noArgs, QStringLiteral("\"urn:x#GetMaxNumProfiles\""), &request, &error));
        QVERIFY(request.arguments.isEmpty());
        const QByteArray noArgs2 = "<s:Envelope><s:Body><u:GetMaxNumProfiles xmlns:u=\"x\"></u:GetMaxNumProfiles></s:Body></s:Envelope>";
        QVERIFY(parseSoapRequest(noArgs2, QStringLiteral("\"urn:x#GetMaxNumProfiles\""), &request, &error));

        QVERIFY(!parseSoapRequest(noArgs, QString(), &request, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!parseSoapRequest(noArgs, QStringLiteral("no-hash"), &request, &error));
        QVERIFY(!parseSoapRequest("<s:Envelope/>", QStringLiteral("urn:x#LaunchApplication"), &request, &error));
    }

    void soapFaults()
    {
        const QByteArray fault = soapFault(810, QStringLiteral("Bad AppId"));
        QVERIFY(wellFormed(fault));
        QVERIFY(fault.contains("<errorCode>810</errorCode>"));
        QVERIFY(fault.contains("<errorDescription>Bad AppId</errorDescription>"));
    }

    void ssdp()
    {
        const Device device = testDevice();
        const Profile profile = Profile::phoneLike();
        const QStringList targets = ssdpTargets(device, profile);
        QCOMPARE(targets.size(), 6);
        QCOMPARE(targets.at(0), QStringLiteral("upnp:rootdevice"));
        QCOMPARE(targets.at(1), QStringLiteral("uuid:c8cba096-5abe-47ac-9c14-3267d7c94ce6"));
        QVERIFY(targets.contains(QStringLiteral("urn:schemas-upnp-org:device:TmServerDevice:1")));
        QVERIFY(targets.contains(QStringLiteral("urn:schemas-upnp-org:service:TmApplicationServer:1")));
        QCOMPARE(ssdpTargets(device, Profile::specification10()).size(), 5);

        const QByteArray alive = ssdpNotify(device, targets.at(2), true);
        QVERIFY(alive.startsWith("NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"));
        QVERIFY(alive.contains("\r\nLOCATION: http://192.168.7.2:8080/description.xml\r\n"));
        QVERIFY(alive.contains("\r\nNT: urn:schemas-upnp-org:device:TmServerDevice:1\r\nNTS: ssdp:alive\r\n"));
        QVERIFY(alive.contains("\r\nUSN: uuid:c8cba096-5abe-47ac-9c14-3267d7c94ce6::urn:schemas-upnp-org:device:TmServerDevice:1\r\n"));
        QVERIFY(alive.endsWith("\r\n\r\n"));
        // The uuid target's USN is the uuid alone.
        QVERIFY(ssdpNotify(device, targets.at(1), true).contains("\r\nUSN: uuid:c8cba096-5abe-47ac-9c14-3267d7c94ce6\r\n"));
        const QByteArray bye = ssdpNotify(device, targets.at(0), false);
        QVERIFY(bye.contains("NTS: ssdp:byebye"));
        QVERIFY(!bye.contains("LOCATION"));

        const QByteArray search = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\n"
                                  "MX: 3\r\nst: urn:schemas-upnp-org:device:TmServerDevice:1\r\n\r\n";
        const QString st = ssdpSearchTarget(search);
        QCOMPARE(st, QStringLiteral("urn:schemas-upnp-org:device:TmServerDevice:1"));
        QCOMPARE(ssdpSearchTarget(alive), QString()); // not a search
        QCOMPARE(ssdpMatches(device, profile, st), QStringList { st });
        QCOMPARE(ssdpMatches(device, profile, QStringLiteral("ssdp:all")), targets);
        QVERIFY(ssdpMatches(device, profile, QStringLiteral("urn:schemas-upnp-org:device:MediaServer:1")).isEmpty());
        QVERIFY(ssdpMatches(device, profile, QStringLiteral("uuid:someone-else")).isEmpty());

        const QByteArray response = ssdpSearchResponse(device, st);
        QVERIFY(response.startsWith("HTTP/1.1 200 OK\r\n"));
        QVERIFY(response.contains("\r\nEXT:\r\n"));
        QVERIFY(response.contains("\r\nST: urn:schemas-upnp-org:device:TmServerDevice:1\r\n"));
        QVERIFY(response.contains("\r\nLOCATION: http://192.168.7.2:8080/description.xml\r\n"));
    }

    void events()
    {
        QCOMPARE(parseCallbackHeader(QStringLiteral("<http://192.168.7.44:49152/>")),
                 QStringList { QStringLiteral("http://192.168.7.44:49152/") });
        QCOMPARE(parseCallbackHeader(QStringLiteral("<http://a/x> <http://b:81/y>")).size(), 2);
        QVERIFY(parseCallbackHeader(QStringLiteral("http://no-brackets/")).isEmpty());

        const QByteArray body = eventPropertySet({ { QStringLiteral("AppStatusUpdate"), QStringLiteral("0x00000001,0x00000002") } });
        QVERIFY(wellFormed(body));
        QVERIFY(body.contains("<e:property><AppStatusUpdate>0x00000001,0x00000002</AppStatusUpdate></e:property>"));

        QString host;
        quint16 port = 0;
        const QByteArray notify = eventNotifyRequest(QStringLiteral("http://192.168.7.44:49152/evt?x=1"),
                                                     QStringLiteral("uuid:abc"), 3, body, &host, &port);
        QCOMPARE(host, QStringLiteral("192.168.7.44"));
        QCOMPARE(int(port), 49152);
        QVERIFY(notify.startsWith("NOTIFY /evt?x=1 HTTP/1.1\r\nHOST: 192.168.7.44:49152\r\n"));
        QVERIFY(notify.contains("\r\nNT: upnp:event\r\nNTS: upnp:propchange\r\nSID: uuid:abc\r\nSEQ: 3\r\n"));
        QVERIFY(notify.contains("\r\nCONTENT-LENGTH: " + QByteArray::number(body.size()) + "\r\n"));
        QVERIFY(notify.endsWith(body));
        QVERIFY(eventNotifyRequest(QStringLiteral("http://car/"), QStringLiteral("s"), 0, body).startsWith("NOTIFY / HTTP/1.1\r\nHOST: car:80\r\n"));
        QVERIFY(eventNotifyRequest(QStringLiteral("https://car/"), QStringLiteral("s"), 0, body).isEmpty());
        QVERIFY(eventNotifyRequest(QStringLiteral("nonsense"), QStringLiteral("s"), 0, body).isEmpty());
    }

    void httpRequests()
    {
        HttpRequest r;
        // A MIB2 joins URLBase and the control URL: two slashes.
        const QByteArray post = "POST //ctrl/TmApplicationServer HTTP/1.1\r\nHost: 192.168.7.2:8080\r\n"
                                "SOAPAction: \"urn:x#GetApplicationList\"\r\nContent-Length: 5\r\n\r\nhelloEXTRA";
        QCOMPARE(parseHttpRequest(post, &r), post.size() - 5);
        QCOMPARE(r.method, QByteArray("POST"));
        QCOMPARE(r.path, QStringLiteral("/ctrl/TmApplicationServer"));
        QCOMPARE(r.header("SOAPACTION"), QByteArray("\"urn:x#GetApplicationList\""));
        QCOMPARE(r.body, QByteArray("hello"));

        // Byte by byte: incomplete until the last one.
        const QByteArray complete = post.left(post.size() - 5);
        for (int i = 1; i < complete.size(); ++i)
            QCOMPARE(parseHttpRequest(complete.left(i), &r), 0);

        const QByteArray get = "GET http://192.168.7.2:8080/description.xml HTTP/1.1\r\n\r\n";
        QCOMPARE(parseHttpRequest(get, &r), get.size());
        QCOMPARE(r.path, QStringLiteral("/description.xml"));
        QVERIFY(r.body.isEmpty());
        const QByteArray subscribe = "SUBSCRIBE /evt/TmApplicationServer HTTP/1.1\r\nCALLBACK: <http://192.168.7.44:5000/>\r\n"
                                     "NT: upnp:event\r\nTIMEOUT: Second-1800\r\n\r\n";
        QCOMPARE(parseHttpRequest(subscribe, &r), subscribe.size());
        QCOMPARE(r.method, QByteArray("SUBSCRIBE"));
        QCOMPARE(r.header("callback"), QByteArray("<http://192.168.7.44:5000/>"));

        QCOMPARE(parseHttpRequest("RFB 003.008\n\r\n\r\n", &r), -1);
        QCOMPARE(parseHttpRequest("GET /\r\n\r\n", &r), -1);
        QCOMPARE(parseHttpRequest("POST / HTTP/1.1\r\nContent-Length: 99999999\r\n\r\n", &r), -1);
        QCOMPARE(parseHttpRequest("POST / HTTP/1.1\r\nContent-Length: abc\r\n\r\n", &r), -1);
        QCOMPARE(parseHttpRequest(QByteArray(70000, 'a'), &r), -1);
    }

    void httpResponses()
    {
        const QByteArray ok = httpResponse(200, "text/xml", "<a/>", { { "EXT", "" } });
        QVERIFY(ok.startsWith("HTTP/1.1 200 OK\r\n"));
        QVERIFY(ok.contains("\r\nCONTENT-TYPE: text/xml\r\n"));
        QVERIFY(ok.contains("\r\nEXT: \r\n"));
        QVERIFY(ok.contains("\r\nCONTENT-LENGTH: 4\r\nCONNECTION: close\r\n\r\n"));
        QVERIFY(ok.endsWith("\r\n\r\n<a/>"));
        const QByteArray head = httpResponse(200, "text/xml", "<a/>", {}, false);
        QVERIFY(head.contains("CONTENT-LENGTH: 4"));
        QVERIFY(head.endsWith("\r\n\r\n"));
        QVERIFY(httpResponse(412, "text/plain", "x").startsWith("HTTP/1.1 412 Precondition Failed\r\n"));
    }

    void attestation()
    {
        QByteArray stream = "<attestationRequest><version><majorVersion>1</majorVersion><minorVersion>0</minorVersion>"
                            "</version><trustRoot>abc</trustRoot><nonce>xyz</nonce><componentID>*</componentID>"
                            "</attestationRequest><attestationReq";
        QString request;
        QVERIFY(takeAttestationRequest(&stream, &request));
        QVERIFY(request.endsWith(QStringLiteral("</attestationRequest>")));
        QCOMPARE(stream, QByteArray("<attestationReq"));
        QVERIFY(!takeAttestationRequest(&stream, &request));

        // The answer is in the lower of the two versions, and says "not available".
        const QByteArray answer = attestationUnavailable(request, QStringLiteral("1.1"));
        QVERIFY(wellFormed(answer));
        QVERIFY(answer.contains("<majorVersion>1</majorVersion><minorVersion>0</minorVersion>"));
        QVERIFY(answer.contains("<result>1</result>"));
        QVERIFY(attestationUnavailable(QStringLiteral("<attestationRequest/>"), QStringLiteral("1.1"))
                    .contains("<minorVersion>1</minorVersion>"));
    }

    void profiles()
    {
        QCOMPARE(Profile().name, Profile::phoneLike().name);
        QCOMPARE(Profile::all().size(), 3);
        QVERIFY(Profile::phoneLike().mirrorLinkVersion.isEmpty());
        QVERIFY(Profile::specification11().attestationEntry);
        QVERIFY(wellFormed(defaultClientProfile().toUtf8()));
    }
};

QTEST_GUILESS_MAIN(TestMirrorLinkUpnp)
#include "test_mirrorlink_upnp.moc"
