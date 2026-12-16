#include "carfish/system/dhcp.h"

#include <QStringList>
#include <QtEndian>

namespace carfish {
namespace dhcp {

static const char kMagicCookie[] = "\x63\x82\x53\x63";
static constexpr int kFixedSize = 236;   // BOOTP header up to the magic cookie
static constexpr int kMinReplySize = 300; // the BOOTP minimum; some clients insist

static quint32 get32(const QByteArray &b, int off)
{
    return qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(b.constData()) + off);
}

static QByteArray be32(quint32 v)
{
    QByteArray b(4, '\0');
    qToBigEndian(v, reinterpret_cast<uchar *>(b.data()));
    return b;
}

QString addressText(quint32 a)
{
    return QStringLiteral("%1.%2.%3.%4").arg(a >> 24).arg((a >> 16) & 0xff).arg((a >> 8) & 0xff).arg(a & 0xff);
}

bool parseAddress(const QString &text, quint32 *address)
{
    const QStringList parts = text.trimmed().split(QLatin1Char('.'));
    if (parts.size() != 4)
        return false;
    quint32 a = 0;
    for (const QString &part : parts) {
        bool ok = false;
        const uint v = part.toUInt(&ok);
        if (!ok || v > 255)
            return false;
        a = (a << 8) | v;
    }
    *address = a;
    return true;
}

int Packet::messageType() const
{
    const QByteArray v = options.value(OptMessageType);
    return v.isEmpty() ? 0 : quint8(v.at(0));
}

QString Packet::mac() const
{
    QStringList parts;
    for (int i = 0; i < chaddr.size(); ++i)
        parts << QStringLiteral("%1").arg(quint8(chaddr.at(i)), 2, 16, QLatin1Char('0'));
    return parts.join(QLatin1Char(':'));
}

QString Packet::hostName() const
{
    return QString::fromLatin1(options.value(OptHostName));
}

QString Packet::vendorClass() const
{
    return QString::fromLatin1(options.value(OptVendorClass));
}

quint32 Packet::addressOption(int option) const
{
    const QByteArray v = options.value(option);
    return v.size() == 4 ? get32(v, 0) : 0;
}

bool parse(const QByteArray &d, Packet *p)
{
    if (d.size() < kFixedSize + 4 || d.mid(kFixedSize, 4) != QByteArray(kMagicCookie, 4))
        return false;
    p->op = quint8(d.at(0));
    const int hlen = qMin(int(quint8(d.at(2))), 16);
    p->xid = get32(d, 4);
    p->flags = qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(d.constData()) + 10);
    p->ciaddr = get32(d, 12);
    p->yiaddr = get32(d, 16);
    p->giaddr = get32(d, 24);
    p->chaddr = d.mid(28, hlen);
    p->options.clear();
    int i = kFixedSize + 4;
    while (i < d.size()) {
        const int code = quint8(d.at(i));
        if (code == 0) { // pad
            ++i;
            continue;
        }
        if (code == OptEnd || i + 1 >= d.size())
            break;
        const int length = quint8(d.at(i + 1));
        if (i + 2 + length > d.size())
            break;
        p->options[code] += d.mid(i + 2, length); // an option may come in pieces
        i += 2 + length;
    }
    return true;
}

Server::Server(quint32 serverAddress, quint32 firstClient, int leaseSeconds)
    : m_server(serverAddress)
    , m_first(firstClient)
    , m_leaseSeconds(leaseSeconds)
{
}

quint32 Server::lease(const QByteArray &chaddr)
{
    const quint32 known = m_leases.value(chaddr);
    if (known)
        return known;
    const quint32 network = m_server & netmask();
    const QList<quint32> used = m_leases.values();
    for (quint32 candidate = m_first; (candidate & netmask()) == network && (candidate & 0xff) != 0xff; ++candidate) {
        if (candidate == m_server || (candidate & 0xff) == 0 || used.contains(candidate) || m_declined.contains(candidate))
            continue;
        m_leases.insert(chaddr, candidate);
        return candidate;
    }
    return 0; // nothing left
}

QByteArray Server::build(const Packet &request, int type, quint32 yiaddr, bool withLease) const
{
    QByteArray r(kFixedSize, '\0');
    r[0] = 2;  // BOOTREPLY
    r[1] = 1;  // Ethernet
    r[2] = 6;
    r.replace(4, 4, be32(request.xid));
    qToBigEndian(request.flags, reinterpret_cast<uchar *>(r.data()) + 10);
    if (type == Ack && request.messageType() == Inform)
        r.replace(12, 4, be32(request.ciaddr));
    r.replace(16, 4, be32(yiaddr));
    r.replace(20, 4, be32(m_server));       // siaddr
    r.replace(24, 4, be32(request.giaddr));
    r.replace(28, qMin(request.chaddr.size(), 16), request.chaddr.left(16));

    r.append(kMagicCookie, 4);
    auto option = [&r](int code, const QByteArray &value) {
        r.append(char(code));
        r.append(char(value.size()));
        r.append(value);
    };
    option(OptMessageType, QByteArray(1, char(type)));
    option(OptServerId, be32(m_server));
    if (type != Nak) {
        option(OptSubnetMask, be32(netmask()));
        option(OptBroadcast, be32((m_server & netmask()) | ~netmask()));
        option(OptRouter, be32(m_server));
        option(OptDns, be32(m_server));
        if (withLease)
            option(OptLeaseTime, be32(quint32(m_leaseSeconds)));
    }
    r.append(char(OptEnd));
    if (r.size() < kMinReplySize)
        r.append(QByteArray(kMinReplySize - r.size(), '\0'));
    return r;
}

bool Server::handle(const Packet &request, Reply *reply)
{
    const int type = request.messageType();
    if (request.op != 1 || type == 0 || request.chaddr.isEmpty())
        return false;
    *reply = Reply();

    if (type == Decline) {
        // The client found the address in use on another of its networks:
        // never offer it again.
        const quint32 bad = request.addressOption(OptRequestedAddress);
        if (bad && !m_declined.contains(bad))
            m_declined << bad;
        m_leases.remove(request.chaddr);
        return false;
    }
    if (type == Release) {
        m_leases.remove(request.chaddr);
        return false;
    }
    if (type == Inform) {
        reply->type = Ack;
        reply->datagram = build(request, Ack, 0, false);
        reply->destination = request.ciaddr ? request.ciaddr : 0xffffffffu;
        return true;
    }
    if (type != Discover && type != Request)
        return false;

    const quint32 serverId = request.addressOption(OptServerId);
    if (type == Request && serverId && serverId != m_server)
        return false; // the client chose another server
    const quint32 address = lease(request.chaddr);
    if (!address)
        return false;

    if (type == Discover) {
        reply->type = Offer;
    } else {
        quint32 wanted = request.addressOption(OptRequestedAddress);
        if (!wanted)
            wanted = request.ciaddr ? request.ciaddr : address;
        reply->type = wanted == address ? Ack : Nak;
    }
    if (reply->type == Nak) {
        reply->datagram = build(request, Nak, 0, false);
        return true; // always broadcast
    }
    reply->yiaddr = address;
    reply->datagram = build(request, reply->type, address, true);
    if (request.ciaddr) {
        reply->destination = request.ciaddr;
    } else if (!request.wantsBroadcast()) {
        reply->destination = address;
        reply->needsNeighbour = true;
    }
    return true;
}

} // namespace dhcp
} // namespace carfish
