#pragma once

#include <QByteArray>
#include <QHash>
#include <QString>
#include <QVector>

// The small DHCP server a MirrorLink phone has to be on its USB network: the
// car is the only client, and asks the phone for its address (ETSI TS 103
// 544-1, clause 5.4). This is the protocol only, with no sockets, so that it
// can be tested; MirrorLinkGadget puts it on UDP port 67 of the USB interface.
// Addresses are IPv4 in host byte order.
namespace carfish {
namespace dhcp {

enum MessageType { Discover = 1, Offer = 2, Request = 3, Decline = 4, Ack = 5, Nak = 6, Release = 7, Inform = 8 };

enum Option {
    OptSubnetMask = 1,
    OptRouter = 3,
    OptDns = 6,
    OptHostName = 12,
    OptBroadcast = 28,
    OptRequestedAddress = 50,
    OptLeaseTime = 51,
    OptMessageType = 53,
    OptServerId = 54,
    OptVendorClass = 60,
    OptEnd = 255,
};

QString addressText(quint32 address);             // "192.168.7.2"
bool parseAddress(const QString &text, quint32 *address);

struct Packet {
    quint8 op = 0;                 // 1 = request, 2 = reply
    quint32 xid = 0;
    quint16 flags = 0;
    quint32 ciaddr = 0;
    quint32 yiaddr = 0;
    quint32 giaddr = 0;
    QByteArray chaddr;             // the client's hardware address (6 bytes for Ethernet)
    QHash<int, QByteArray> options;

    int messageType() const;       // 0 when the option is missing
    bool wantsBroadcast() const { return (flags & 0x8000) != 0; }
    QString mac() const;           // "aa:bb:cc:dd:ee:ff"
    QString hostName() const;
    QString vendorClass() const;
    quint32 addressOption(int option) const; // 0 when missing
};

// False for anything that is not a BOOTP / DHCP datagram.
bool parse(const QByteArray &datagram, Packet *packet);

struct Reply {
    int type = 0;                  // Offer, Ack or Nak
    quint32 yiaddr = 0;            // the address given (0 for Nak and for the answer to Inform)
    QByteArray datagram;
    // Where to send it: an address, or 255.255.255.255. A client that has no
    // address yet cannot answer ARP for the one it is being given, so sending
    // to it takes a neighbour entry for (destination, chaddr) first; when
    // that cannot be made, broadcast instead.
    quint32 destination = 0xffffffffu;
    bool needsNeighbour = false;
};

// Leases addresses of one /24 to the clients on one link, starting at
// firstClient. Tells the client the subnet mask, the broadcast address, the
// lease time and the phone as router and DNS server (which says nothing about
// internet access: the phone forwards nothing).
class Server
{
public:
    Server(quint32 serverAddress, quint32 firstClient, int leaseSeconds = 3600);

    // The reply to request; false = say nothing (not for this server, or a
    // message that takes no answer).
    bool handle(const Packet &request, Reply *reply);

    quint32 serverAddress() const { return m_server; }
    quint32 netmask() const { return 0xffffff00u; }
    // The address the client with this hardware address has (0 = none yet).
    quint32 leaseOf(const QByteArray &chaddr) const { return m_leases.value(chaddr); }

private:
    quint32 lease(const QByteArray &chaddr);
    QByteArray build(const Packet &request, int type, quint32 yiaddr, bool withLease) const;

    quint32 m_server;
    quint32 m_first;
    int m_leaseSeconds;
    QHash<QByteArray, quint32> m_leases;
    QVector<quint32> m_declined;   // addresses a client found in use
};

} // namespace dhcp
} // namespace carfish
