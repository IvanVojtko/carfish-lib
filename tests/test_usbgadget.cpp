// The root helper's wired bring-up, against a directory of plain files that
// stands in for configfs, sysfs, the accessory driver and usb-moded
// (gadgetutil::setTestRoot). The "car" is a timer that looks at what the
// gadget presents and sets the bus state and the accessory driver's start
// flag as a head unit would.
#include <carfish/system/usbgadget.h>

#include "gadgetutil_p.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <thread>
#include <unistd.h>

// In the SDK's build engine a write to the gadget's UDC file can take half a
// second (milliseconds on a phone), and a session is a dozen of them.
static const int kSlow = 20000;

using carfish::UsbGadget;
using namespace carfish::gadgetutil;

class TestUsbGadget : public QObject
{
    Q_OBJECT

    QScopedPointer<QTemporaryDir> m_dir;
    QString m_root, m_gadget, m_config, m_state, m_acc;
    QStringList m_log;

    // The car, on a thread of its own: the helper's calls block the test's.
    std::thread m_bus;
    std::atomic_bool m_busRuns{false};
    std::atomic_bool m_cable{true}; // plugged into the car
    std::atomic_bool m_asks{true};  // the car starts Android Auto on a phone it has just set up
    std::atomic_bool m_carHasAccessory{false}; // the car has the accessory set up
    QString m_shape;       // what the phone last looked like on the bus
    QString m_seen;        // ... and on the last look (the helper's writes take two steps)
    QElapsedTimer m_since; // ... and since when
    bool m_asked = false;
    std::atomic_int m_accessories{0}; // times the phone arrived as an accessory

    void stopBus()
    {
        m_busRuns = false;
        if (m_bus.joinable())
            m_bus.join();
    }

    // In one step, so that the helper's threads never read half a file.
    static void put(const QString &path, const QString &text)
    {
        if (QFileInfo::exists(path) && readTrim(path) == text)
            return;
        const QString tmp = path + QStringLiteral(".new");
        {
            QFile f(tmp);
            if (!f.open(QIODevice::WriteOnly))
                qFatal("cannot write %s", qPrintable(tmp));
            f.write(text.toLatin1() + '\n');
        }
        if (::rename(tmp.toLocal8Bit().constData(), path.toLocal8Bit().constData()) != 0)
            qFatal("cannot rename %s", qPrintable(tmp));
    }
    static QString get(const QString &path) { return readTrim(path); }

    bool linked(const QString &function) const
    {
        return QFileInfo(m_config + QLatin1Char('/') + function).isSymLink();
    }
    bool isAccessory() const { return get(m_gadget + QStringLiteral("/idProduct")).contains(QLatin1String("2d00")); }
    bool usbModedRuns() const { return get(m_root + QStringLiteral("/usb-moded")) == QLatin1String("active"); }
    bool logged(const QString &part) const
    {
        for (const QString &l : m_log)
            if (l.contains(part))
                return true;
        return false;
    }

    // usb-moded, when it runs: its own function in the config, on the bus.
    void usbModed()
    {
        if (!usbModedRuns() || !get(m_gadget + QStringLiteral("/UDC")).isEmpty())
            return;
        const QByteArray link = (m_config + QStringLiteral("/mass_storage.usb0")).toLocal8Bit();
        ::unlink((m_config + QStringLiteral("/accessory.gs2")).toLocal8Bit().constData());
        if (!linked(QStringLiteral("mass_storage.usb0")))
            ::symlink((m_gadget + QStringLiteral("/functions/mass_storage.usb0")).toLocal8Bit().constData(),
                      link.constData());
        put(m_gadget + QStringLiteral("/UDC"), QStringLiteral("udc0"));
    }

    void tick()
    {
        const bool bound = !get(m_gadget + QStringLiteral("/UDC")).isEmpty();
        const QString shape = !bound || !m_cable ? QStringLiteral("gone")
                              : isAccessory() ? QStringLiteral("accessory")
                              : linked(QStringLiteral("accessory.gs2")) ? QStringLiteral("ask") : QStringLiteral("plain");
        const bool settled = shape == m_seen;
        m_seen = shape;
        if (!settled)
            return;
        if (shape == QLatin1String("gone"))
            usbModed();
        put(m_state, shape == QLatin1String("gone") ? QStringLiteral("not attached") : QStringLiteral("configured"));
        m_carHasAccessory = shape == QLatin1String("accessory");
        if (shape != m_shape) {
            m_shape = shape;
            m_since.start();
            m_asked = false;
            if (shape == QLatin1String("accessory"))
                ++m_accessories;
            if (shape == QLatin1String("ask"))
                put(m_acc, QStringLiteral("0")); // binding the accessory function clears the flag
            return;
        }
        // (The kernel answers a car on usb-moded's gadget as well: the test
        // for that sets the flag itself.)
        if (m_asks && !m_asked && m_since.elapsed() > 30 && shape == QLatin1String("ask")) {
            m_asked = true;
            put(m_acc + QStringLiteral(".model"), QStringLiteral("Android Auto"));
            put(m_acc, QStringLiteral("1"));
        }
    }

private slots:
    void init()
    {
        m_dir.reset(new QTemporaryDir);
        QVERIFY(m_dir->isValid());
        m_root = m_dir->path();
        m_gadget = m_root + QStringLiteral("/sys/kernel/config/usb_gadget/g1");
        m_config = m_gadget + QStringLiteral("/configs/b.1");
        m_state = m_root + QStringLiteral("/sys/class/udc/udc0/state");
        m_acc = m_root + QStringLiteral("/dev/usb_accessory");
        for (const QString &d : { m_config, m_gadget + QStringLiteral("/functions/mass_storage.usb0"),
                                  m_gadget + QStringLiteral("/functions/accessory.gs2"),
                                  m_root + QStringLiteral("/sys/class/udc/udc0"),
                                  m_root + QStringLiteral("/dev/usb-ffs/aa") })
            QVERIFY(QDir().mkpath(d));
        put(m_gadget + QStringLiteral("/idVendor"), QStringLiteral("0x0fce"));
        put(m_gadget + QStringLiteral("/idProduct"), QStringLiteral("0x0afe"));
        put(m_gadget + QStringLiteral("/UDC"), QString());
        put(m_acc, QStringLiteral("0"));
        put(m_acc + QStringLiteral(".model"), QString());
        put(m_root + QStringLiteral("/usb-moded"), QStringLiteral("active"));
        for (const char *ep : { "ep0", "ep1", "ep2" })
            put(m_root + QStringLiteral("/dev/usb-ffs/aa/") + QLatin1String(ep), QString());
        setTestRoot(m_root);

        m_cable = true;
        m_asks = true;
        m_shape.clear();
        m_seen.clear();
        m_carHasAccessory = false;
        m_asked = false;
        m_accessories = 0;
        m_log.clear();
        put(m_state, QStringLiteral("not attached"));
        for (int i = 0; i < 4; ++i)
            tick(); // usb-moded's gadget, on the bus
        m_busRuns = true;
        m_bus = std::thread([this] {
            while (m_busRuns) {
                tick();
                ::usleep(25000);
            }
        });
    }

    void cleanup()
    {
        stopBus();
        setTestRoot(QString());
        m_dir.reset();
    }

    // The regular order: the car asks, the accessory comes. Stopped with the
    // cable in, the phone stays the accessory; the next session takes over
    // from there, and the normal USB is back once the cable is out.
    void carAsks_staysAccessoryUntilUnplugged()
    {
        UsbGadget usb;
        connect(&usb, &UsbGadget::log, this, [this](const QString &l) { m_log << l; });
        QSignalSpy asked(&usb, &UsbGadget::startRequested);
        QSignalSpy ready(&usb, &UsbGadget::ready);

        usb.start();
        QVERIFY(ready.wait(kSlow));
        QCOMPARE(asked.count(), 1);
        QVERIFY(isAccessory());
        QVERIFY(linked(QStringLiteral("ffs.aa")));
        QVERIFY(!linked(QStringLiteral("accessory.gs2")));

        QTRY_VERIFY_WITH_TIMEOUT(m_carHasAccessory, kSlow); // a car takes a few tenths of a second
        usb.stop();
        QVERIFY(!usb.running());
        QTRY_VERIFY_WITH_TIMEOUT(logged(QStringLiteral("stays the car's accessory")), kSlow);
        QVERIFY(isAccessory());
        QVERIFY(!usbModedRuns());
        QCOMPARE(get(m_gadget + QStringLiteral("/UDC")), QStringLiteral("udc0"));

        // The car never saw a plain phone in between.
        usb.start();
        QVERIFY(ready.wait(kSlow));
        QVERIFY(logged(QStringLiteral("still the car's accessory from the session before")));
        QCOMPARE(asked.count(), 2);
        QVERIFY(isAccessory());
        QVERIFY(!usbModedRuns());

        QTRY_VERIFY_WITH_TIMEOUT(m_carHasAccessory, kSlow); // a car takes a few tenths of a second
        usb.stop();
        QVERIFY(isAccessory());
        m_cable = false;
        QTRY_VERIFY_WITH_TIMEOUT(usbModedRuns(), kSlow);
        QTRY_VERIFY_WITH_TIMEOUT(logged(QStringLiteral("gets its normal USB back")), kSlow);
        QTRY_VERIFY_WITH_TIMEOUT(!isAccessory(), kSlow);
        QVERIFY(!QFileInfo::exists(m_gadget + QStringLiteral("/functions/ffs.aa")));
        QCOMPARE(get(m_gadget + QStringLiteral("/idProduct")), QStringLiteral("0x0afe"));
    }

    // The cable went during the session: nothing to stay for.
    void stoppedWithTheCableOut_normalUsbAtOnce()
    {
        UsbGadget usb;
        QSignalSpy ready(&usb, &UsbGadget::ready);
        usb.start();
        QVERIFY(ready.wait(kSlow));
        m_cable = false;
        QTRY_COMPARE_WITH_TIMEOUT(get(m_state), QStringLiteral("not attached"), kSlow);
        usb.stop();
        QVERIFY(usbModedRuns());
        QTRY_VERIFY_WITH_TIMEOUT(!isAccessory(), kSlow);
    }

    // A car that sets the phone up and never asks gets the accessory once;
    // it says nothing to it, so it is taken away and the wait goes on.
    void carNeverAsks_accessoryOfferedAndTakenBack()
    {
        m_asks = false;
        UsbGadget usb;
        connect(&usb, &UsbGadget::log, this, [this](const QString &l) { m_log << l; });
        QSignalSpy ready(&usb, &UsbGadget::ready);
        QSignalSpy unasked(&usb, &UsbGadget::unasked);
        QSignalSpy retracted(&usb, &UsbGadget::retracted);
        QSignalSpy failed(&usb, &UsbGadget::failed);

        usb.start();
        QVERIFY(unasked.wait(kSlow));
        QVERIFY(isAccessory());
        QVERIFY(logged(QStringLiteral("has not started Android Auto")));
        QVERIFY(retracted.wait(kSlow));
        QTRY_VERIFY_WITH_TIMEOUT(!isAccessory(), kSlow);
        QTRY_VERIFY_WITH_TIMEOUT(linked(QStringLiteral("accessory.gs2")), kSlow);
        // Once only: from here on it is the replug-like reconnects.
        QTRY_VERIFY_WITH_TIMEOUT(logged(QStringLiteral("reconnecting to it like a replug (1 of 3)")), kSlow);
        QCOMPARE(unasked.count(), 1);
        QCOMPARE(ready.count(), 0);
        QCOMPARE(m_accessories.load(), 1);

        // Nothing of the car's to stay for.
        usb.stop();
        QVERIFY(usbModedRuns());
        QCOMPARE(failed.count(), 0);
    }

    // ... and a car that does talk to the unasked accessory keeps it.
    void carTakesTheUnaskedAccessory()
    {
        m_asks = false;
        UsbGadget usb;
        connect(&usb, &UsbGadget::log, this, [this](const QString &l) { m_log << l; });
        QSignalSpy unasked(&usb, &UsbGadget::unasked);
        QSignalSpy retracted(&usb, &UsbGadget::retracted);
        connect(&usb, &UsbGadget::unasked, &usb, [&usb] { usb.carAnswered(); });

        usb.start();
        QVERIFY(unasked.wait(kSlow));
        QTRY_VERIFY_WITH_TIMEOUT(logged(QStringLiteral("the car talks to the accessory")), kSlow);
        QTest::qWait(600); // past the 8 s (here 0.4 s) the answer may take
        QCOMPARE(retracted.count(), 0);
        QVERIFY(isAccessory());
        QVERIFY(usb.running());

        QTRY_VERIFY_WITH_TIMEOUT(m_carHasAccessory, kSlow); // a car takes a few tenths of a second
        usb.stop();
        QTRY_VERIFY_WITH_TIMEOUT(logged(QStringLiteral("stays the car's accessory")), kSlow);
        QVERIFY(isAccessory());
    }

    // The car asked while nobody waited (the phone was usb-moded's and the
    // kernel said yes): it will not ask again, so the accessory comes sooner.
    void carAskedBeforeWeWaited()
    {
        put(m_acc + QStringLiteral(".model"), QStringLiteral("Android Auto"));
        put(m_acc, QStringLiteral("1")); // the car's start, unanswered
        m_asks = false;
        UsbGadget usb;
        connect(&usb, &UsbGadget::log, this, [this](const QString &l) { m_log << l; });
        QSignalSpy asked(&usb, &UsbGadget::startRequested);
        QSignalSpy unasked(&usb, &UsbGadget::unasked);
        usb.start();
        QTRY_VERIFY_WITH_TIMEOUT(logged(QStringLiteral("a car asked for \"Android Auto\" before Carfish was waiting")), kSlow);
        put(m_acc, QStringLiteral("0")); // the kernel clears it when the accessory function is bound
        QVERIFY(unasked.wait(kSlow));
        QCOMPARE(asked.count(), 0);
        usb.stop();
    }

    // Another gadget session (MirrorLink) gets the normal USB back first.
    void anotherSessionUndoesTheStay()
    {
        UsbGadget usb;
        QSignalSpy ready(&usb, &UsbGadget::ready);
        usb.start();
        QVERIFY(ready.wait(kSlow));
        QTRY_VERIFY_WITH_TIMEOUT(m_carHasAccessory, kSlow); // a car takes a few tenths of a second
        usb.stop();
        QVERIFY(isAccessory());
        QVERIFY(!usbModedRuns());

        stopBus(); // usb-moded's gadget is not the point here
        QVERIFY(claim("MirrorLink"));
        QVERIFY(usbModedRuns());
        QVERIFY(!isAccessory());
        QVERIFY(!QFileInfo::exists(m_gadget + QStringLiteral("/functions/ffs.aa")));
        release();
    }

    // The helper going away leaves nothing switched.
    void helperGoesAway_normalUsb()
    {
        {
            UsbGadget usb;
            QSignalSpy ready(&usb, &UsbGadget::ready);
            usb.start();
            QVERIFY(ready.wait(kSlow));
            QTRY_VERIFY_WITH_TIMEOUT(m_carHasAccessory, kSlow); // a car takes a few tenths of a second
            usb.stop();
            QVERIFY(isAccessory());
        }
        QVERIFY(usbModedRuns());
        QVERIFY(!isAccessory());
    }
};

QTEST_GUILESS_MAIN(TestUsbGadget)
#include "test_usbgadget.moc"
