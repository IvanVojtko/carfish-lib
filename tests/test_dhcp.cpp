// The DHCP server of the MirrorLink USB network (system/dhcp.h): what the car
// asks and what the phone answers, without sockets. And the pure parts of the
// USB gadget (system/mirrorlinkgadget.h).
#include <carfish/system/dhcp.h>
#include <carfish/system/mirrorlinkgadget.h>

#include "../src/system/gadgetutil_p.h"

#include <QtEndian>
#include <QtTest>

using namespace carfish::dhcp;

static const quint32 kServer = 0xc0a80702; // 192.168.7.2
static const quint32 kFirst = 0xc0a8072c;  // 192.168.7.44

static QByteArray be32(quint32 v)
{
    QByteArray b(4, '\0');
    qToBigEndian(v, reinterpret_cast<uchar *>(b.data()));
    return b;
}

// A client message as a head unit's DHCP client builds it.
static QByteArray clientMessage(int type, const QByteArray &mac, quint32 xid, bool broadcast = false,
                                quint32 requested = 0, quint32 serverId = 0, quint32 ciaddr = 0)
{
    QByteArray d(236, '\0');
    d[0] = 1;
    d[1] = 1;
    d[2] = 6;
    d.replace(4, 4, be32(xid));
    if (broadcast)
        d[10] = char(0x80);
    d.replace(12, 4, be32(ciaddr));
    d.replace(28, 6, mac);
    d.append("\x63\x82\x53\x63", 4);
    d.append(char(53)).append(char(1)).append(char(type));
    if (requested)
        d.append(char(50)).append(char(4)).append(be32(requested));
    if (serverId)
        d.append(char(54)).append(char(4)).append(be32(serverId));
    d.append(char(12)).append(char(4)).append("mib2");
    d.append(char(0)); // padding inside the options is allowed
    d.append(char(60)).append(char(3)).append("QNX");
    d.append(char(255));
    return d;
}

class TestDhcp : public QObject
{
    Q_OBJECT
private slots:
    void addresses()
    {
        QCOMPARE(addressText(kServer), QStringLiteral("192.168.7.2"));
        quint32 a = 0;
        QVERIFY(parseAddress(QStringLiteral("192.168.7.44"), &a));
        QCOMPARE(a, kFirst);
        QVERIFY(!parseAddress(QStringLiteral("192.168.7"), &a));
        QVERIFY(!parseAddress(QStringLiteral("192.168.7.256"), &a));
        QVERIFY(!parseAddress(QStringLiteral("a.b.c.d"), &a));
    }

    void parsing()
    {
        const QByteArray mac = QByteArray::fromHex("020000001234");
        Packet p;
        QVERIFY(parse(clientMessage(Discover, mac, 0x12345678, true), &p));
        QCOMPARE(int(p.op), 1);
        QCOMPARE(p.xid, 0x12345678u);
        QVERIFY(p.wantsBroadcast());
        QCOMPARE(p.messageType(), int(Discover));
        QCOMPARE(p.mac(), QStringLiteral("02:00:00:00:12:34"));
        QCOMPARE(p.hostName(), QStringLiteral("mib2"));
        QCOMPARE(p.vendorClass(), QStringLiteral("QNX"));
        QVERIFY(!parse(QByteArray(300, '\0'), &p));       // no magic cookie
        QVERIFY(!parse(QByteArray("M-SEARCH * HTTP/1.1"), &p));
        // An option that runs past the end is not read.
        QByteArray cut = clientMessage(Discover, mac, 1);
        cut.chop(3);
        QVERIFY(parse(cut, &p));
        QCOMPARE(p.vendorClass(), QString());
    }

    // DISCOVER -> OFFER, REQUEST -> ACK, with everything the car needs in it.
    void leaseSequence()
    {
        Server server(kServer, kFirst);
        const QByteArray mac = QByteArray::fromHex("020000001234");
        Packet request;
        Reply reply;
        QVERIFY(parse(clientMessage(Discover, mac, 7), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.type, int(Offer));
        QCOMPARE(reply.yiaddr, kFirst);
        // No broadcast flag: straight to the new address, which needs a
        // neighbour entry (the client cannot answer ARP for it yet).
        QCOMPARE(reply.destination, kFirst);
        QVERIFY(reply.needsNeighbour);
        QVERIFY(reply.datagram.size() >= 300);

        Packet offer;
        QVERIFY(parse(reply.datagram, &offer));
        QCOMPARE(int(offer.op), 2);
        QCOMPARE(offer.xid, 7u);
        QCOMPARE(offer.yiaddr, kFirst);
        QCOMPARE(offer.chaddr, mac);
        QCOMPARE(offer.messageType(), int(Offer));
        QCOMPARE(offer.addressOption(OptServerId), kServer);
        QCOMPARE(offer.addressOption(OptSubnetMask), 0xffffff00u);
        QCOMPARE(offer.addressOption(OptBroadcast), 0xc0a807ffu);
        QCOMPARE(offer.addressOption(OptRouter), kServer);
        QCOMPARE(offer.addressOption(OptLeaseTime), 3600u);

        QVERIFY(parse(clientMessage(Request, mac, 7, false, kFirst, kServer), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.type, int(Ack));
        QCOMPARE(reply.yiaddr, kFirst);
        QCOMPARE(server.leaseOf(mac), kFirst);

        // The same client asking again keeps its address; another gets the next.
        QVERIFY(parse(clientMessage(Discover, mac, 8), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.yiaddr, kFirst);
        QVERIFY(parse(clientMessage(Discover, QByteArray::fromHex("020000005678"), 9, true), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.yiaddr, kFirst + 1);
        QCOMPARE(reply.destination, 0xffffffffu); // it asked for a broadcast
        QVERIFY(!reply.needsNeighbour);
    }

    void refusalsAndSilence()
    {
        Server server(kServer, kFirst);
        const QByteArray mac = QByteArray::fromHex("020000001234");
        Packet request;
        Reply reply;
        // An address from another network (the car's last one): NAK, broadcast.
        QVERIFY(parse(clientMessage(Request, mac, 1, false, 0xc0a80105), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.type, int(Nak));
        QCOMPARE(reply.destination, 0xffffffffu);
        Packet nak;
        QVERIFY(parse(reply.datagram, &nak));
        QCOMPARE(nak.yiaddr, 0u);
        QCOMPARE(nak.addressOption(OptSubnetMask), 0u);
        // A request addressed to another server is not ours to answer.
        QVERIFY(parse(clientMessage(Request, mac, 2, false, kFirst, 0xc0a80101), &request));
        QVERIFY(!server.handle(request, &reply));
        // Replies and messages without a type are ignored.
        QByteArray bootReply = clientMessage(Discover, mac, 3);
        bootReply[0] = 2;
        QVERIFY(parse(bootReply, &request));
        QVERIFY(!server.handle(request, &reply));
        // A renewal from a client that has its address: answered to that address.
        QVERIFY(parse(clientMessage(Request, mac, 4, false, 0, 0, kFirst), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.type, int(Ack));
        QCOMPARE(reply.destination, kFirst);
        QVERIFY(!reply.needsNeighbour);
        // INFORM: the settings without an address.
        QVERIFY(parse(clientMessage(Inform, mac, 5, false, 0, 0, kFirst), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.type, int(Ack));
        QCOMPARE(reply.yiaddr, 0u);
        Packet inform;
        QVERIFY(parse(reply.datagram, &inform));
        QCOMPARE(inform.ciaddr, kFirst);
        QCOMPARE(inform.addressOption(OptLeaseTime), 0u);
    }

    // A client that finds its address in use elsewhere is offered another one.
    void decline()
    {
        Server server(kServer, kFirst);
        const QByteArray mac = QByteArray::fromHex("020000001234");
        Packet request;
        Reply reply;
        QVERIFY(parse(clientMessage(Discover, mac, 1), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.yiaddr, kFirst);
        QVERIFY(parse(clientMessage(Decline, mac, 1, false, kFirst, kServer), &request));
        QVERIFY(!server.handle(request, &reply));
        QVERIFY(parse(clientMessage(Discover, mac, 2), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.yiaddr, kFirst + 1);
        QVERIFY(parse(clientMessage(Release, mac, 3), &request));
        QVERIFY(!server.handle(request, &reply));
        QCOMPARE(server.leaseOf(mac), 0u);
    }

    // The car's MirrorLink USB command carries its version in wValue: low
    // byte major, high byte minor.
    void usbCommandVersion()
    {
        QCOMPARE(carfish::mirrorLinkUsbCommandVersion(0x0001), QStringLiteral("1.0"));
        QCOMPARE(carfish::mirrorLinkUsbCommandVersion(0x0101), QStringLiteral("1.1"));
        QCOMPARE(carfish::mirrorLinkUsbCommandVersion(0x0301), QStringLiteral("1.3"));
        QCOMPARE(carfish::mirrorLinkUsbCommandVersion(0x0100), QStringLiteral("1.0")); // "0.1" of early head units
    }

    // A power supply's usb_type file marks the detected port type.
    void usbType()
    {
        using carfish::gadgetutil::selectedUsbType;
        QCOMPARE(selectedUsbType(QStringLiteral("Unknown [SDP] DCP CDP")), QStringLiteral("SDP"));
        QCOMPARE(selectedUsbType(QStringLiteral("[Unknown] SDP DCP CDP PD PD_PPS")), QStringLiteral("Unknown"));
        QCOMPARE(selectedUsbType(QStringLiteral("Unknown SDP DCP")), QString());
        QCOMPARE(selectedUsbType(QString()), QString());
        QCOMPARE(selectedUsbType(QStringLiteral("] [")), QString());
    }

    // Which kernel lines go into the session's log: what happens to the USB
    // connection (lines of a MediaTek phone being plugged into a computer),
    // and not what the same drivers repeat all the time.
    void kernelLines()
    {
        using carfish::gadgetutil::KernelUsbLog;
        for (const char *line : {
                 "<32730.012>TCPC-TYPEC:** Attached.SNK",
                 "mtk_ctd mtk-ctd: handle_typec_pd_attach port0 attach = 0 --> 2",
                 "mt6379-charger 11282000.i2c:mt6720@34:chg: mt6379_charger_bc12_work_func power_supply_changed, "
                 "port stat: 13(SDP), attach: 2(Type-C)",
                 "mtu3 11201000.usb0: ssusb_set_mode device",
                 "mtu3 11201000.usb0: gadget (high-speed) pullup D+",
                 "mtu3 11201000.usb0: gadget RESET",
                 "musb-hdrc musb-hdrc.0.auto: configfs-gadget: high-speed config #1: b",
             })
            QVERIFY2(KernelUsbLog::ofInterest(QString::fromLatin1(line)), line);
        for (const char *line : {
                 "<32700.671>11282000.i2c:mt6720@34:mt6720-tcpc: mt6379_transmit: -- delta = 133231ns",
                 "<32703.644>TCPC-PE:PD -> SNK_READY (CUN)",
                 "<32703.644>TCPC-TCPC:Alert:0x0001, Mask:0x8e7d",
                 "mt6379-charger 11282000.i2c:mt6720@34:chg: mt6379_get_charger_status, online/attach_type: 2(Type-C), "
                 "ic_stat: 4, chg_en: 1",
                 "Vbat=3868 vbats=3839 vbus:4820 ibus:496 I=299 T=27 uisoc:43 type:usb>usb idx:0",
                 "[name:spm&] Pending Wakeup Sources: mce_display_on ttyCMIPC1 11201000.usb0 disp_crtc0_wakelock",
                 "mtu3 11201000.usb0: ssusb_hwrscs_req_v2_v3 state=1, spm_ctrl=0x6005007f",
                 "USB_BOOST, <boost_work(), 328> id:3, begin of work, timeout:60",
                 "[wlan] gadget of some kind",
             })
            QVERIFY2(!KernelUsbLog::ofInterest(QString::fromLatin1(line)), line);
    }

    // FunctionFS descriptors (v2): header with the flags that route the
    // device's control requests to the function, then the same three
    // descriptors for full and high speed.
    void commandDescriptors()
    {
        const QByteArray d = carfish::mirrorLinkCommandDescriptors();
        auto le32 = [&d](int off) { return qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(d.constData()) + off); };
        QCOMPARE(le32(0), 3u);                    // FUNCTIONFS_DESCRIPTORS_MAGIC_V2
        QCOMPARE(le32(4), quint32(d.size()));
        QCOMPARE(le32(8), 1u | 2u | 64u | 128u);  // FS, HS, ALL_CTRL_RECIP, CONFIG0_SETUP
        QCOMPARE(le32(12), 3u);
        QCOMPARE(le32(16), 3u);
        QCOMPARE(d.size(), 20 + 2 * (9 + 7 + 7));
        // Interface: vendor specific, two endpoints.
        QCOMPARE(d.mid(20, 9).toHex(), QByteArray("0904000002ff000001"));
        // Bulk IN 0x81 and bulk OUT 0x02: 64 bytes at full speed, 512 at high speed.
        QCOMPARE(d.mid(29, 7).toHex(), QByteArray("07058102400000"));
        QCOMPARE(d.mid(36, 7).toHex(), QByteArray("07050202400000"));
        QCOMPARE(d.mid(52, 7).toHex(), QByteArray("07058102000200"));
    }

    void poolEnds()
    {
        // Two addresses left in the /24: .253 and .254 (never .255, never the server).
        Server server(0xc0a807fe, 0xc0a807fd);
        Packet request;
        Reply reply;
        QVERIFY(parse(clientMessage(Discover, QByteArray::fromHex("020000000001"), 1), &request));
        QVERIFY(server.handle(request, &reply));
        QCOMPARE(reply.yiaddr, 0xc0a807fdu);
        QVERIFY(parse(clientMessage(Discover, QByteArray::fromHex("020000000002"), 2), &request));
        QVERIFY(!server.handle(request, &reply));
    }
};

QTEST_GUILESS_MAIN(TestDhcp)
#include "test_dhcp.moc"
