// The car's sensors in a Session, against a scripted head unit: which ones are
// asked for, the speed and the position.
#include "scriptedheadunit.h"

#include <carfish/session.h>

#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace carfish;
using namespace carfish::test;

namespace {
constexpr quint8 kSensors = 7;
}

class TestSessionSensors : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase()
    {
        // A throwaway identity for both ends of the TLS handshake.
        QVERIFY(m_dir.isValid());
        m_cert = m_dir.path() + QStringLiteral("/cert.pem"); // filePath() is Qt 5.9: Sailfish has 5.6
        m_key = m_dir.path() + QStringLiteral("/key.pem");
        QProcess openssl;
        openssl.start(QStringLiteral("openssl"),
                      QStringList{QStringLiteral("req"), QStringLiteral("-x509"), QStringLiteral("-newkey"),
                                  QStringLiteral("rsa:2048"), QStringLiteral("-nodes"), QStringLiteral("-days"),
                                  QStringLiteral("1"), QStringLiteral("-subj"), QStringLiteral("/CN=carfish-test"),
                                  QStringLiteral("-keyout"), m_key, QStringLiteral("-out"), m_cert});
        if (!openssl.waitForFinished(30000) || openssl.exitCode() != 0)
            QSKIP("openssl can't make a test certificate");
    }

    void speedAndPositionAreAskedForWhenOffered()
    {
        const QVector<int> usual{int(::aap::SENSOR_DRIVING_STATUS), int(::aap::SENSOR_NIGHT_MODE)};
        QCOMPARE(requested({::aap::SENSOR_NIGHT_MODE, ::aap::SENSOR_DRIVING_STATUS}), usual);
        QCOMPARE(requested({::aap::SENSOR_COMPASS, ::aap::SENSOR_SPEED, ::aap::SENSOR_DRIVING_STATUS}),
                 usual + QVector<int>{int(::aap::SENSOR_SPEED)});
        QCOMPARE(requested({::aap::SENSOR_LOCATION}), usual + QVector<int>{int(::aap::SENSOR_LOCATION)});
    }

    void speedInMetresPerSecond()
    {
        LoopbackTransport transport;
        Session session(&transport, config(), new NullVideo);
        ScriptedHeadUnit hu(&transport, m_cert, m_key);
        QVERIFY(open(session, hu, {::aap::SENSOR_SPEED}));
        QSignalSpy speed(&session, &Session::carSpeed), fuel(&session, &Session::energyStatus);

        // As a car writes it: field 3, in it field 1 = 27778 (100 km/h).
        hu.send(kSensors, ::aap::SENSOR_BATCH, QByteArray::fromHex("1a040882d901"));
        hu.runUntil([&] { return speed.count() == 1; });
        QCOMPARE(speed.count(), 1);
        QCOMPARE(speed.at(0).at(0).toDouble(), 27.778);

        // Several in one message: the last one counts. Reverse is negative.
        ::aap::SensorBatch b;
        b.add_speed()->set_speed_e3(1000);
        b.add_speed()->set_speed_e3(-1500);
        hu.send(kSensors, ::aap::SENSOR_BATCH, b.SerializeAsString());
        QCOMPARE(speed.count(), 2);
        QCOMPARE(speed.at(1).at(0).toDouble(), -1.5);

        // None in it, or one without a value: no reading.
        ::aap::SensorBatch none;
        none.add_speed()->set_cruise_engaged(true);
        hu.send(kSensors, ::aap::SENSOR_BATCH, none.SerializeAsString());
        hu.send(kSensors, ::aap::SENSOR_BATCH, QByteArray());
        QCOMPARE(speed.count(), 2);
        QCOMPARE(fuel.count(), 0);
    }

    void position()
    {
        LoopbackTransport transport;
        Session session(&transport, config(), new NullVideo);
        ScriptedHeadUnit hu(&transport, m_cert, m_key);
        QVERIFY(open(session, hu, {::aap::SENSOR_LOCATION}));
        QStringList logged;
        connect(&session, &Session::logMessage, this, [&logged](const QString &l) { logged << l; });
        QVector<CarLocation> got;
        connect(&session, &Session::carLocation, this, [&got](const CarLocation &l) { got << l; });
        auto send = [&](const std::function<void(::aap::LocationData *)> &fill) {
            ::aap::SensorBatch b;
            fill(b.add_location());
            hu.send(kSensors, ::aap::SENSOR_BATCH, b.SerializeAsString());
        };

        // Everything, with a timestamp and an altitude, which are not read.
        ::aap::LocationData l;
        l.set_latitude_e7(-337000001);
        l.set_longitude_e7(-702000003);
        l.set_accuracy_e3(2500);
        l.set_speed_e3(13900);
        l.set_bearing_e6(-90000000);
        std::string body = l.SerializeAsString() + std::string("\x08\x01\x28\xf0\x2e", 5);
        QByteArray msg;
        msg.append(char(0x0a)).append(char(body.size())).append(body.data(), int(body.size()));
        hu.send(kSensors, ::aap::SENSOR_BATCH, msg);
        QCOMPARE(got.size(), 1);
        QCOMPARE(got[0].latitude, -33.7000001);
        QCOMPARE(got[0].longitude, -70.2000003);
        QCOMPARE(got[0].accuracy, 2.5);
        QCOMPARE(got[0].speed, 13.9);
        QCOMPARE(got[0].bearing, 270.0);

        // Only the place.
        send([](::aap::LocationData *d) { d->set_latitude_e7(10000000); d->set_longitude_e7(0); });
        QCOMPARE(got.size(), 2);
        QCOMPARE(got[1].latitude, 1.0);
        QCOMPARE(got[1].accuracy, -1.0);
        QCOMPARE(got[1].speed, -1.0);
        QCOMPARE(got[1].bearing, -1.0);

        // No fix, half a place, off the globe.
        send([](::aap::LocationData *d) { d->set_latitude_e7(0); d->set_longitude_e7(0); });
        send([](::aap::LocationData *d) { d->set_latitude_e7(10000000); });
        send([](::aap::LocationData *d) { d->set_latitude_e7(2147483647); d->set_longitude_e7(1); });
        QCOMPARE(got.size(), 2);

        // Logged once, without the place.
        logged = logged.filter(QStringLiteral("position"));
        QCOMPARE(logged.size(), 1);
        QVERIFY2(!logged[0].contains(QStringLiteral("33.")) && !logged[0].contains(QStringLiteral("70.2")), qPrintable(logged[0]));
    }

private:
    Session::Config config() const
    {
        Session::Config c;
        c.certPath = m_cert;
        c.keyPath = m_key;
        return c;
    }
    static bool open(Session &session, ScriptedHeadUnit &hu, std::initializer_list<::aap::SensorType> sensors)
    {
        const QVector<::aap::SensorType> list(sensors);
        hu.services = [list](::aap::ServiceDiscoveryResponse &r) {
            auto *s = r.add_services();
            s->set_id(kSensors);
            for (::aap::SensorType t : list)
                s->mutable_sensor_source_service()->add_sensors()->set_sensor_type(t);
        };
        session.start();
        hu.begin(1, 6);
        return hu.runUntil([&] { return !hu.received(kSensors, ::aap::SENSOR_REQUEST).isEmpty(); });
    }
    QVector<int> requested(std::initializer_list<::aap::SensorType> sensors) const
    {
        LoopbackTransport transport;
        Session session(&transport, config(), new NullVideo);
        ScriptedHeadUnit hu(&transport, m_cert, m_key);
        QVector<int> types;
        if (!open(session, hu, sensors))
            return types;
        for (const auto &r : hu.received(kSensors, ::aap::SENSOR_REQUEST)) {
            ::aap::SensorRequest req;
            req.ParseFromArray(r.body.constData(), r.body.size());
            types << req.type();
        }
        return types;
    }

    QTemporaryDir m_dir;
    QString m_cert, m_key;
};

QTEST_GUILESS_MAIN(TestSessionSensors)
#include "test_session_sensors.moc"
