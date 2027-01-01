// The USB transport's end of a session. Named pipes stand in for the
// FunctionFS endpoint files: a write is done once it is in the pipe, and a
// full pipe is a car that stopped reading.
#include <carfish/usbffstransport.h>

#include <QElapsedTimer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using carfish::UsbFfsTransport;

class TestUsbFfsTransport : public QObject
{
    Q_OBJECT

    QScopedPointer<QTemporaryDir> m_dir;
    int m_in = -1;  // the car's end of ep1
    int m_out = -1; // the car's end of ep2

    QByteArray carReads()
    {
        QByteArray all;
        char buf[65536];
        ssize_t n;
        while ((n = ::read(m_in, buf, sizeof(buf))) > 0)
            all.append(buf, int(n));
        return all;
    }

    // The car speaks first; only then is there a session to say goodbye to.
    void carSpeaks(UsbFfsTransport &t)
    {
        QSignalSpy spy(&t, &carfish::Transport::dataReceived);
        QCOMPARE(::write(m_out, "hello", 5), ssize_t(5));
        QVERIFY(spy.wait(2000));
    }

private slots:
    void init()
    {
        m_dir.reset(new QTemporaryDir);
        QVERIFY(m_dir->isValid());
        for (const char *ep : { "ep0", "ep1", "ep2" })
            QCOMPARE(::mkfifo((m_dir->path() + QLatin1Char('/') + QLatin1String(ep)).toLocal8Bit().constData(), 0600), 0);
        m_in = ::open((m_dir->path() + QStringLiteral("/ep1")).toLocal8Bit().constData(), O_RDWR | O_NONBLOCK);
        m_out = ::open((m_dir->path() + QStringLiteral("/ep2")).toLocal8Bit().constData(), O_RDWR | O_NONBLOCK);
        QVERIFY(m_in >= 0 && m_out >= 0);
    }

    void cleanup()
    {
        ::close(m_in);
        ::close(m_out);
        m_dir.reset();
    }

    // Everything written before stop() reaches the car, the goodbye last.
    void lastMessagesReachTheCar()
    {
        UsbFfsTransport t(m_dir->path());
        t.start();
        carSpeaks(t);
        QByteArray sent;
        for (int i = 0; i < 40; ++i) {
            const QByteArray frame(1000 + i, char('a' + i % 26));
            sent += frame;
            t.write(frame);
        }
        t.write("BYEBYE");
        sent += "BYEBYE";
        t.stop();
        QCOMPARE(carReads(), sent);
    }

    // A car that no longer reads does not hold the phone up.
    void carThatStoppedReading()
    {
        UsbFfsTransport t(m_dir->path());
        t.start();
        carSpeaks(t);
        for (int i = 0; i < 40; ++i)
            t.write(QByteArray(16000, 'x'));
        QElapsedTimer took;
        took.start();
        t.stop();
        QVERIFY2(took.elapsed() < 3000, qPrintable(QString::number(took.elapsed())));
    }

    // No session yet: stop() does not wait.
    void nothingSaidYet()
    {
        UsbFfsTransport t(m_dir->path());
        t.start();
        QElapsedTimer took;
        took.start();
        t.stop();
        QVERIFY2(took.elapsed() < 190, qPrintable(QString::number(took.elapsed())));
    }
};

QTEST_GUILESS_MAIN(TestUsbFfsTransport)
#include "test_usbffstransport.moc"
