// The smallest MirrorLink phone side: a MirrorLinkSession that shows a test
// picture (colour bars, a moving block, a cross where the car's user touches)
// and logs what the car does.
//
//   carfish-minimal-mirrorlink [--address 127.0.0.1] [--interface lo]
//   python3 tools/fake_ml_hu.py --url http://127.0.0.1:8080/description.xml
//
// On a phone the address comes from the root helper (MirrorLinkGadgetClient,
// docs/transport-mirrorlink.md). For a test over a real network without a car,
// --network IFACE (as root) gives IFACE the phone's address and serves DHCP on
// it, as the helper does on the USB network:
//
//   carfish-minimal-mirrorlink --network veth0
//   python3 tools/fake_ml_hu.py --interface veth1 --dhcp      # at the other end
#include <carfish/mirrorlinksession.h>
#ifdef WITH_CARFISH_SYSTEM
#include <carfish/system/mirrorlinkgadget.h>
#endif

#include <QCoreApplication>
#include <QPainter>
#include <QTextStream>
#include <QTimer>

class TestPicture : public carfish::ScreenStream
{
public:
    using ScreenStream::ScreenStream;
    bool start(const carfish::ScreenFormat &f, QString *) override
    {
        emit log(QStringLiteral("screen start: %1x%2, %3").arg(f.size.width()).arg(f.size.height())
                     .arg(f.imageFormat == QImage::Format_RGB16 ? QStringLiteral("RGB16") : QStringLiteral("RGB32")));
        m_image = QImage(f.size, f.imageFormat);
        static const QColor bars[] = { Qt::white, Qt::yellow, Qt::cyan, Qt::green, Qt::magenta, Qt::red, Qt::blue, Qt::black };
        QPainter p(&m_image);
        const int w = f.size.width() / 8;
        for (int i = 0; i < 8; ++i)
            p.fillRect(i * w, 0, i == 7 ? f.size.width() - 7 * w : w, f.size.height(), bars[i]);
        p.end();
        m_timer.start(100, this); // a real stream paints when its UI changes
        emit frame(m_image, QRect());
        return true;
    }
    void stop() override { m_timer.stop(); }
    // A cross where the car's user touched.
    void mark(const QPointF &pos)
    {
        if (m_image.isNull())
            return;
        const QRect area = QRect(pos.toPoint() - QPoint(10, 10), QSize(21, 21)) & m_image.rect();
        QPainter p(&m_image);
        p.setPen(QPen(QColor(255, 128, 0), 3));
        p.drawLine(pos.toPoint() - QPoint(8, 8), pos.toPoint() + QPoint(8, 8));
        p.drawLine(pos.toPoint() - QPoint(8, -8), pos.toPoint() + QPoint(8, -8));
        p.end();
        emit frame(m_image, area);
    }

protected:
    void timerEvent(QTimerEvent *) override
    {
        // A block running along the bottom: only that strip changes.
        const QRect strip(0, m_image.height() - 24, m_image.width(), 24);
        QPainter p(&m_image);
        p.fillRect(strip, QColor(32, 32, 32));
        p.fillRect(QRect(m_x, strip.top() + 4, 40, 16), QColor(255, 128, 0));
        p.end();
        m_x = (m_x + 16) % qMax(1, m_image.width() - 40);
        emit frame(m_image, strip);
    }

private:
    QImage m_image;
    QBasicTimer m_timer;
    int m_x = 0;
};

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("carfish-minimal-mirrorlink"));
    QTextStream out(stdout);
    auto say = [&out](const QString &line) {
        out << line << "\n";
        out.flush();
    };

    carfish::MirrorLinkSession::Config config;
    config.address = QStringLiteral("127.0.0.1");
    config.friendlyName = QStringLiteral("Minimal MirrorLink phone");
    // Keep it stable in a real application: the car remembers the phone by it.
    config.uuid = QStringLiteral("5a1f1c1e-0000-4000-8000-00000000c0de");
    QString network;
    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        const QString value = args.value(i + 1);
        if (args.at(i) == QLatin1String("--address") && !value.isEmpty()) {
            config.address = value;
            ++i;
        } else if (args.at(i) == QLatin1String("--interface") && !value.isEmpty()) {
            config.interface = value;
            ++i;
        } else if (args.at(i) == QLatin1String("--profile") && !value.isEmpty()) {
            for (const carfish::mirrorlink::Profile &p : carfish::mirrorlink::Profile::all()) {
                if (p.name == value)
                    config.profile = p;
            }
            ++i;
        } else if (args.at(i) == QLatin1String("--network") && !value.isEmpty()) {
            network = value;
            ++i;
        } else {
            QTextStream(stderr) << "usage: carfish-minimal-mirrorlink [--address A] [--interface I] "
                                   "[--profile phone-like|spec-1.0|spec-1.1] [--network IFACE]\n";
            return 2;
        }
    }

    carfish::MirrorLinkSession *session = nullptr;
    auto startSession = [&](const QString &interface, const QString &address) {
        if (session)
            return;
        if (!address.isEmpty())
            config.address = address;
        if (!interface.isEmpty())
            config.interface = interface;
        auto *picture = new TestPicture;
        session = new carfish::MirrorLinkSession(config, picture, &app);
        QObject::connect(session, &carfish::MirrorLinkSession::logMessage, say);
        QObject::connect(session, &carfish::MirrorLinkSession::touch, picture,
                         [picture, &say](carfish::MirrorLinkSession::TouchAction action, const QPointF &pos) {
                             say(QStringLiteral("touch %1 at %2,%3").arg(int(action)).arg(pos.x()).arg(pos.y()));
                             if (action == carfish::MirrorLinkSession::TouchDown)
                                 picture->mark(pos);
                         });
        QObject::connect(session, &carfish::MirrorLinkSession::launchRequested,
                         [&say](quint32 id) { say(QStringLiteral("launch requested: application 0x%1").arg(id, 0, 16)); });
        QObject::connect(session, &carfish::MirrorLinkSession::blocked, [&say](bool blocked, const QString &reason) {
            say(blocked ? QStringLiteral("the car hides the picture: ") + reason : QStringLiteral("the car shows the picture"));
        });
        QString error;
        if (!session->start(&error)) {
            QTextStream(stderr) << error << "\n";
            QCoreApplication::exit(1);
        }
    };

    if (network.isEmpty()) {
        QTimer::singleShot(0, &app, [&] { startSession(QString(), QString()); });
    } else {
#ifdef WITH_CARFISH_SYSTEM
        auto *net = new carfish::MirrorLinkGadget(&app);
        net->setInterface(network);
        QObject::connect(net, &carfish::MirrorLinkGadget::log, say);
        QObject::connect(net, &carfish::MirrorLinkGadget::ready, &app, startSession);
        QObject::connect(net, &carfish::MirrorLinkGadget::carAddress, &app, [&](const QString &address) {
            say(QStringLiteral("the car is at ") + address);
            if (session)
                session->announce();
        });
        QObject::connect(net, &carfish::MirrorLinkGadget::failed, &app, [&](const QString &reason) {
            QTextStream(stderr) << reason << "\n";
            QCoreApplication::exit(1);
        });
        net->start();
#else
        QTextStream(stderr) << "--network needs a build with CARFISHLIB_SYSTEM\n";
        return 2;
#endif
    }
    return app.exec();
}
