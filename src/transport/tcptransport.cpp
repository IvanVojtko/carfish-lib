#include "carfish/tcptransport.h"

#include <QLoggingCategory>
#include <QTcpServer>
#include <QTcpSocket>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

Q_LOGGING_CATEGORY(lcTcp, "aap.tcp")

// The head unit often opens its AAP TCP listener a moment AFTER it hands us the
// WiFi credentials over RFCOMM, so the first connect can race and fail. Retry a
// few times with a short backoff and a per-attempt timeout before giving up.
static constexpr int kMaxConnectAttempts = 20;
static constexpr int kConnectTimeoutMs = 3000;
static constexpr int kConnectBackoffMs = 700;


namespace carfish {

TcpTransport::TcpTransport(QObject *parent)
    : Transport(parent)
{
    m_connectTimer.setSingleShot(true);
    m_connectTimer.setInterval(kConnectTimeoutMs);
    connect(&m_connectTimer, &QTimer::timeout, this, [this] {
        if (!m_live)
            retryConnect(QStringLiteral("connect timed out"));
    });
    m_retryTimer.setSingleShot(true);
    connect(&m_retryTimer, &QTimer::timeout, this, &TcpTransport::tryConnect);
}

TcpTransport *TcpTransport::client(const QString &host, quint16 port, QObject *parent)
{
    auto *t = new TcpTransport(parent);
    t->m_host = host;
    t->m_port = port;
    return t;
}

TcpTransport *TcpTransport::server(quint16 port, QObject *parent)
{
    auto *t = new TcpTransport(parent);
    t->m_serverMode = true;
    t->m_port = port;
    return t;
}

void TcpTransport::start()
{
    if (m_serverMode) {
        m_server = new QTcpServer(this);
        connect(m_server, &QTcpServer::newConnection, this, [this] {
            QTcpSocket *s = m_server->nextPendingConnection();
            if (m_socket) {
                qCWarning(lcTcp) << "rejecting second connection from" << s->peerAddress();
                s->close();
                s->deleteLater();
                return;
            }
            qCInfo(lcTcp) << "head unit connected from" << s->peerAddress().toString();
            m_live = true;
            adopt(s);
            tuneSocket();
            emit connected();
        });
        if (!m_server->listen(QHostAddress::Any, m_port)) {
            emit disconnected(m_server->errorString());
            return;
        }
        qCInfo(lcTcp) << "listening on port" << m_port;
        return;
    }

    m_live = false;
    m_connectAttempts = 0;
    tryConnect();
}

void TcpTransport::tryConnect()
{
    ++m_connectAttempts;
    auto *s = new QTcpSocket(this);
    adopt(s); // wires readyRead/disconnected/error; while !m_live, errors retry
    connect(s, &QTcpSocket::connected, this, [this] {
        m_live = true;
        m_connectTimer.stop();
        tuneSocket();
        qCInfo(lcTcp) << "connected to" << m_host << m_port << "on attempt" << m_connectAttempts;
        emit connected();
    });
    qCInfo(lcTcp) << "connecting to" << m_host << m_port << "(attempt" << m_connectAttempts << ")";
    s->connectToHost(m_host, m_port);
    m_connectTimer.start();
}

void TcpTransport::retryConnect(const QString &why)
{
    if (m_live || m_retryTimer.isActive())
        return;
    m_connectTimer.stop();
    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->abort();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    if (m_connectAttempts >= kMaxConnectAttempts) {
        emit disconnected(QStringLiteral("could not reach head unit AAP server %1:%2 (%3)")
                              .arg(m_host).arg(m_port).arg(why));
        return;
    }
    qCInfo(lcTcp).noquote() << "connect attempt" << m_connectAttempts << "failed:" << why
                            << "— retrying";
    m_retryTimer.start(kConnectBackoffMs);
}

void TcpTransport::adopt(QTcpSocket *socket)
{
    m_socket = socket;
    connect(socket, &QTcpSocket::readyRead, this, [this] {
        emit dataReceived(m_socket->readAll());
    });
    connect(socket, &QTcpSocket::disconnected, this, [this] {
        if (m_live)
            drop(QStringLiteral("socket closed"));
    });
    connect(socket, static_cast<void (QAbstractSocket::*)(QAbstractSocket::SocketError)>(&QAbstractSocket::error),
            this, [this](QAbstractSocket::SocketError) {
        const QString err = m_socket ? m_socket->errorString() : QStringLiteral("socket error");
        // Before the session is live, a connect error just means the head unit's
        // AAP server is not up yet — retry instead of tearing the session down.
        if (m_live)
            drop(err);
        else
            retryConnect(err);
    });
}

// The live connection is gone. Said once: a socket reports an error and then,
// for the same event, that it is disconnected.
void TcpTransport::drop(const QString &why)
{
    m_live = false;
    m_socket->disconnect(this);
    emit disconnected(why);
}

// For a connected socket: before that there is none to set options on, and Qt
// drops them without a word.
void TcpTransport::tuneSocket()
{
    m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    if (m_deadPeerMs <= 0)
        return;
    // A car that drives off, or loses power, closes nothing: the kernel would
    // go on resending for about 15 minutes, and with nothing to send never
    // notice. Its TCP stack acknowledges what we send, and keepalive probes
    // when we send nothing, whatever its Android Auto software is busy with;
    // when that stops for this long the connection is gone.
    const int fd = int(m_socket->socketDescriptor());
    const int on = 1;
    const int probeS = qMax(1, m_deadPeerMs / 5000);
    const int probes = qMax(2, m_deadPeerMs / 1000 / probeS - 1);
    const unsigned int timeout = unsigned(m_deadPeerMs);
    if (::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on) != 0
            || ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &probeS, sizeof probeS) != 0
            || ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &probeS, sizeof probeS) != 0
            || ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof probes) != 0
            || ::setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &timeout, sizeof timeout) != 0)
        qCWarning(lcTcp) << "cannot watch the connection for a dead peer:" << qt_error_string();
}

void TcpTransport::stop()
{
    m_connectTimer.stop();
    m_retryTimer.stop();
    m_live = false;
    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->flush(); // e.g. a final BYEBYE_RESPONSE
        m_socket->abort();
        m_socket->deleteLater();
    }
    if (m_server)
        m_server->close();
}

void TcpTransport::write(const QByteArray &data)
{
    if (m_socket)
        m_socket->write(data);
}

QString TcpTransport::describe() const
{
    return m_serverMode ? QStringLiteral("TCP server :%1").arg(m_port)
                        : QStringLiteral("TCP %1:%2").arg(m_host).arg(m_port);
}

} // namespace carfish
