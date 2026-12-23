#pragma once

#include "transport.h"

#include <QHostAddress>
#include <QPointer>
#include <QTimer>

class QTcpServer;
class QTcpSocket;

namespace carfish {

// Wireless AA: the phone connects to the head unit (address/port received in
// WifiStartRequest over RFCOMM, port is normally 5288).
// Server mode: the phone listens (like Android's "head unit server" on 5277)
// and a head unit / Desktop Head Unit connects to it - handy for testing.
class TcpTransport : public Transport
{
    Q_OBJECT
public:
    static TcpTransport *client(const QString &host, quint16 port, QObject *parent = nullptr);
    static TcpTransport *server(quint16 port, QObject *parent = nullptr);

    // Report disconnected() when the head unit's TCP stack has acknowledged
    // nothing for this long (it drove off, lost power, its WiFi went down);
    // 0 = leave it to the kernel, about 15 minutes. Set it before start().
    // A kernel before 5.1 can take up to twice as long when the phone's own
    // side of the link is down.
    void setDeadPeerTimeout(int ms) { m_deadPeerMs = ms; }

    void start() override;
    void stop() override;
    void write(const QByteArray &data) override;
    QString describe() const override;

private:
    explicit TcpTransport(QObject *parent);
    void adopt(QTcpSocket *socket);
    void drop(const QString &why);
    void tuneSocket();                 // options of the connected socket
    void tryConnect();                 // client: one connect attempt (with retry)
    void retryConnect(const QString &why);

    bool m_serverMode = false;
    QString m_host;
    quint16 m_port = 0;
    QPointer<QTcpServer> m_server;
    QPointer<QTcpSocket> m_socket;
    bool m_live = false;               // the connect succeeded; errors now end the session
    int m_deadPeerMs = 15000;
    int m_connectAttempts = 0;
    QTimer m_connectTimer;             // per-attempt connect timeout
    QTimer m_retryTimer;               // backoff between connect attempts
};

} // namespace carfish
