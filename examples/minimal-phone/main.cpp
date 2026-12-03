// The smallest phone side: listens on TCP 5277 (the "head unit server" port),
// runs the handshake with a head unit (or tools/fake_hu.py) and logs what the
// car offers. Its video stream renders nothing, so the head unit gets no frames;
// replace TestVideo with a real renderer + H.264 encoder (see
// docs/integration.md).
//
// Without cert.pem/key.pem it uses an IdentityStore in the application data
// directory: a generated self-signed identity, or an imported one, switching
// to the other after a head unit refuses one.
//
//   carfish-minimal-phone [cert.pem key.pem]
//   python3 tools/fake_hu.py --host 127.0.0.1 --port 5277 --frames 0
#include <carfish/identitystore.h>
#include <carfish/session.h>
#include <carfish/tcptransport.h>

#include <QCoreApplication>
#include <QStandardPaths>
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
    app.setApplicationName(QStringLiteral("carfish-minimal-phone"));
    if (argc != 1 && argc != 3) {
        QTextStream(stderr) << "usage: carfish-minimal-phone [cert.pem key.pem]\n";
        return 2;
    }
    QTextStream out(stdout);
    carfish::Session::Config config;
    carfish::IdentityStore *identities = nullptr;
    if (argc == 3) {
        config.certPath = QString::fromLocal8Bit(argv[1]);
        config.keyPath = QString::fromLocal8Bit(argv[2]);
    } else {
        identities = new carfish::IdentityStore(
            QStandardPaths::writableLocation(QStandardPaths::AppDataLocation), &app);
        QObject::connect(identities, &carfish::IdentityStore::log,
                         [&out](const QString &l) { out << l << "\n"; out.flush(); });
        QString error;
        if (!identities->load(QStringLiteral("carfish minimal phone"), &error)) {
            QTextStream(stderr) << error << "\n";
            return 1;
        }
        config.certPath = identities->currentCertPath();
        config.keyPath = identities->currentKeyPath();
    }
    config.label = QStringLiteral("Minimal phone");

    auto *transport = carfish::TcpTransport::server(5277, &app);
    auto *session = new carfish::Session(transport, config, new TestVideo, nullptr, &app);
    if (identities) {
        // A real application would reconnect with the other identity.
        QObject::connect(session, &carfish::Session::certificateRefused, identities,
                         &carfish::IdentityStore::refused);
        QObject::connect(session, &carfish::Session::stateChanged, identities,
                         [identities, session](const QString &) {
                             if (session->reachedCar())
                                 identities->worked();
                         });
    }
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
