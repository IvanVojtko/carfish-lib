// The smallest phone side: listens on TCP 5277 (the "head unit server" port),
// runs the handshake with a head unit (or tools/fake_hu.py) and logs what the
// car offers. Its video stream renders nothing, so the head unit gets no frames;
// replace TestVideo with a real renderer + H.264 encoder (see
// docs/integration.md).
//
//   carfish-minimal-phone cert.pem key.pem
//   python3 tools/fake_hu.py --host 127.0.0.1 --port 5277 --frames 0
#include <carfish/session.h>
#include <carfish/tcptransport.h>

#include <QCoreApplication>
#include <QTextStream>

class TestVideo : public carfish::VideoStream
{
public:
    using VideoStream::VideoStream;
    bool start(const carfish::VideoFormat &f, QString *) override
    {
        emit log(QStringLiteral("video start requested: %1x%2@%3, visible %4x%5, %6 kbps")
                     .arg(f.size.width()).arg(f.size.height()).arg(f.fps)
                     .arg(f.contentRect.width()).arg(f.contentRect.height()).arg(f.bitrateKbps));
        return true; // a real stream would start rendering + encoding here
    }
    void stop() override {}
    void requestKeyFrame() override {}
};

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    if (argc < 3) {
        QTextStream(stderr) << "usage: carfish-minimal-phone cert.pem key.pem\n";
        return 2;
    }
    carfish::Session::Config config;
    config.certPath = QString::fromLocal8Bit(argv[1]);
    config.keyPath = QString::fromLocal8Bit(argv[2]);
    config.label = QStringLiteral("Minimal phone");

    auto *transport = carfish::TcpTransport::server(5277, &app);
    auto *session = new carfish::Session(transport, config, new TestVideo, nullptr, &app);
    QTextStream out(stdout);
    QObject::connect(session, &carfish::Session::logMessage, [&out](const QString &l) { out << l << "\n"; out.flush(); });
    QObject::connect(session, &carfish::Session::touch,
                     [&out](carfish::Session::TouchAction a, const QPointF &p) {
                         out << "touch " << int(a) << " at " << p.x() << "," << p.y() << "\n";
                         out.flush();
                     });
    QObject::connect(session, &carfish::Session::finished, &app, [&app](const QString &reason) {
        QTextStream(stdout) << "session finished: " << reason << "\n";
        app.quit();
    });
    session->start();
    return app.exec();
}
