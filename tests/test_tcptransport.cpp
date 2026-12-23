// The TCP transport (wireless Android Auto) with a head unit that stops
// answering without closing the connection: the session must hear of it in
// seconds, not after the kernel's quarter of an hour. A car that is merely
// quiet keeps its connection.
#include <carfish/tcptransport.h>

#include <QElapsedTimer>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>

#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

using namespace carfish;

class TestTcpTransport : public QObject
{
    Q_OBJECT
private slots:
    void init()
    {
        m_server.reset(new QTcpServer);
        QVERIFY(m_server->listen(QHostAddress::LocalHost));
    }

    // A peer whose TCP takes nothing more: as close to a vanished car as the
    // loopback interface allows (its kernel always acknowledges).
    void deadPeerEndsTheConnection()
    {
        std::unique_ptr<TcpTransport> t(TcpTransport::client(QStringLiteral("127.0.0.1"), m_server->serverPort()));
        t->setDeadPeerTimeout(2000);
        QSignalSpy up(t.get(), &Transport::connected), down(t.get(), &Transport::disconnected);
        t->start();
        QVERIFY(up.wait(2000));
        QVERIFY(m_server->hasPendingConnections() || m_server->waitForNewConnection(2000));
        QTcpSocket *car = m_server->nextPendingConnection();
        car->setReadBufferSize(1); // reads one byte and then no more
        const QByteArray video(1 << 20, 'v');
        for (int i = 0; i < 32; ++i)
            t->write(video);
        QElapsedTimer clock;
        clock.start();
        QVERIFY(down.wait(15000));
        QVERIFY2(clock.elapsed() >= 1500, "given up too early");
        QCOMPARE(down.size(), 1);
    }

    void quietPeerStaysConnected()
    {
        std::unique_ptr<TcpTransport> t(TcpTransport::client(QStringLiteral("127.0.0.1"), m_server->serverPort()));
        t->setDeadPeerTimeout(2000);
        QSignalSpy up(t.get(), &Transport::connected), down(t.get(), &Transport::disconnected),
                rx(t.get(), &Transport::dataReceived);
        t->start();
        QVERIFY(up.wait(2000));
        QVERIFY(m_server->hasPendingConnections() || m_server->waitForNewConnection(2000));
        QTcpSocket *car = m_server->nextPendingConnection();
        QTest::qWait(7000); // several times the timeout, not a byte either way
        QCOMPARE(down.size(), 0);
        car->write("hello");
        QVERIFY(rx.wait(2000));
        QCOMPARE(rx.first().first().toByteArray(), QByteArray("hello"));
    }

    // Set on the socket once it is connected; before that Qt drops them.
    void optionsAreInForce_data()
    {
        QTest::addColumn<bool>("server");
        QTest::newRow("client") << false;
        QTest::newRow("server") << true;
    }
    void optionsAreInForce()
    {
        QFETCH(bool, server);
        std::unique_ptr<TcpTransport> t;
        QTcpSocket peer;
        if (server) {
            const quint16 port = m_server->serverPort();
            m_server->close();
            t.reset(TcpTransport::server(port));
        } else {
            t.reset(TcpTransport::client(QStringLiteral("127.0.0.1"), m_server->serverPort()));
        }
        QSignalSpy up(t.get(), &Transport::connected);
        t->start();
        if (server)
            peer.connectToHost(QStringLiteral("127.0.0.1"), t->describe().section(QLatin1Char(':'), -1).toUShort());
        QVERIFY(up.wait(2000));
        const auto sockets = t->findChildren<QTcpSocket *>();
        QCOMPARE(sockets.size(), 1);
        const int fd = int(sockets.first()->socketDescriptor());
        const auto option = [fd](int level, int name) {
            int v = -1;
            socklen_t len = sizeof v;
            return ::getsockopt(fd, level, name, &v, &len) == 0 ? v : -1;
        };
        QVERIFY(option(IPPROTO_TCP, TCP_NODELAY) > 0);
        QVERIFY(option(SOL_SOCKET, SO_KEEPALIVE) > 0);
        QCOMPARE(option(IPPROTO_TCP, TCP_USER_TIMEOUT), 15000);
        QCOMPARE(option(IPPROTO_TCP, TCP_KEEPIDLE) + option(IPPROTO_TCP, TCP_KEEPINTVL)
                     * option(IPPROTO_TCP, TCP_KEEPCNT), 15);
    }

private:
    std::unique_ptr<QTcpServer> m_server;
};

QTEST_GUILESS_MAIN(TestTcpTransport)
#include "test_tcptransport.moc"
