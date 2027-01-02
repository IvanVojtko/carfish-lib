#pragma once

#include <QByteArray>
#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QElapsedTimer>
#include <QTimer>
#include <QObject>
#include <QPointer>
#include <QList>
#include <QString>
#include <QStringList>
#include <QThread>
#include <atomic>

class QDBusMessage;
class QDBusServiceWatcher;

namespace carfish {

// Root-side wired Android Auto bring-up for a stock Sailfish OS.
//
// Reverse-engineered from mrcyjanek/cargadgetd. On these kernels the car (the
// USB host) switches the phone into Android Open Accessory mode, but the
// f_accessory function answers the AOA control requests WITHOUT re-enumerating
// as 18d1:2d00 — so the head unit never sees an accessory interface and never
// sends AAP bytes. This helper:
//
//   1. stops usb-moded (it would rewrite the gadget back to charging/MTP),
//   2. links the accessory function so the car's GET_PROTOCOL is answered,
//   3. waits for AOA START (poll /dev/usb_accessory ioctls) for Android Auto,
//   4. rebuilds the configfs gadget as 18d1:2d00 with a FunctionFS accessory
//      interface (one vendor interface FF/FF/00, bulk IN ep1 + bulk OUT ep2),
//      binds the UDC, and hands the app the FunctionFS mount dir, and
//   5. restores the gadget and restarts usb-moded on stop / cable unplug.
//
// The unprivileged app then drives AAP over ep1/ep2 (UsbFfsTransport).
//
// Two things a car must never be left with (docs/transport-usb.md, "A car
// that stops asking"):
//
//   - Its AOA START answered and no accessory: the kernel says yes to the
//     request whenever a car makes it, also while nobody waits for it, and a
//     Bosch head unit (Suzuki) then never asked again. So a car that sets the
//     phone up without asking gets the accessory anyway (signal unasked()),
//     kept when the client reports that the car talks to it (carAnswered())
//     and taken away again otherwise (retracted()).
//   - The phone back as a plain USB device while the cable is still in: after
//     a session it stays the accessory until the cable is pulled, as an
//     Android phone does, and the next session takes over from there.

class UsbGadgetWorker : public QThread
{
    Q_OBJECT
public:
    // deviceUser: the account the unprivileged app runs as; it is given the
    // FunctionFS endpoint nodes once the accessory gadget is built.
    explicit UsbGadgetWorker(const QString &deviceUser, QObject *parent = nullptr);

    void requestStop() { m_stop.store(true); }
    bool stopping() const { return m_stop.load(); }
    // The client read something from the car on the accessory it was given.
    void carAnswered() { m_answered.store(true); }
    // False: put the normal USB back when stopped, cable in or not (the helper
    // is going away). Default: stay the car's accessory while the cable is in.
    void setKeepAccessory(bool keep) { m_keep.store(keep); }

signals:
    void log(const QString &line);
    void startRequested(const QString &model, const QString &serial);
    void ready(const QString &ffsDir);
    // The accessory is on the bus though the car did not ask for it just now.
    // Nothing is known about the car yet: carAnswered() keeps the accessory,
    // retracted() follows when that does not come in time.
    void unasked(const QString &ffsDir);
    void retracted(const QString &reason);
    void failed(const QString &reason);
    void stopped();

protected:
    void run() override;

private:
    // Discovery
    QString findGadget();
    QString firstUdc();
    QString firstConfig(const QString &gadget);
    QString accessoryFunction(const QString &gadget); // e.g. "accessory.gs2", created if absent

    // Recover from a previous accessory session that was interrupted (e.g. the
    // helper was restarted by an upgrade) and left the gadget as 18d1:2d00 — the
    // car would then never re-do the AOA handshake. Tear it down and let usb-moded
    // rebuild a normal gadget so the car enumerates fresh.
    bool gadgetIsAccessoryLeftover(const QString &gadget);
    void resetLeftoverAccessory(const QString &gadget);

    // Ask phase: make the car's GET_PROTOCOL be answered.
    void linkAskAccessory(const QString &gadget, const QString &config, const QString &udc);

    // AOA START edge detection via /dev/usb_accessory ioctls. unaskedAfterMs:
    // how long the car may have the phone set up without asking before the
    // wait ends with TryUnasked (0: never, only the re-presents).
    enum class Asked { No, Yes, TryUnasked };
    Asked waitForStart(QString *model, QString *serial, int unaskedAfterMs);
    // Before the gadget is touched: did the car ask while nobody waited?
    void noteEarlierStart();

    // Build the 18d1:2d00 FunctionFS accessory gadget and bind it.
    bool buildAccessoryGadget(const QString &gadget, const QString &config, const QString &udc,
                              QString *ffsDir, QString *err);
    bool writeFfsDescriptors(const QString &ffsDir, QString *err);
    void exposeEndpoints(const QString &ffsDir);

    // Restore usb-moded's gadget.
    void restore();
    // Take the accessory off the bus and out of the gadget; usb-moded stays
    // stopped (the ask gadget comes next).
    void leaveAccessory();
    // Stopped with the cable in: leave the accessory where it is.
    void park();
    bool cableAttached() const;

    // Write the gadget's UDC file with a timeout (see writeUdc in the .cpp).
    bool setUdc(const QString &gadget, const QString &udc, const char *why);
    bool m_udcStuck = false;   // a UDC write of ours never returned

    std::atomic_bool m_stop{false};
    std::atomic_bool m_answered{false};
    std::atomic_bool m_keep{true};
    bool m_askedEarlier = false; // the car's START was there before we waited
    bool m_carKnown = false;     // the car asked for, or talked to, the accessory
    bool m_askOurs = false;      // the ask gadget is ours alone (accessory function only)

    // Gadget bits we need to clean up.
    QString m_gadget;
    QString m_config;
    QString m_udc;
    QString m_ffsDir;
    int m_ep0 = -1; // held open for the FunctionFS bind lifetime
    QByteArray m_savedVendor;
    QByteArray m_savedProduct;
    bool m_usbModedStopped = false;
    bool m_built = false;
    int m_uid = 0;
    int m_gid = 0;
};

// Owns the worker and re-emits its signals; exposed on D-Bus by UsbGadgetAdaptor.
class UsbGadget : public QObject
{
    Q_OBJECT
public:
    explicit UsbGadget(QObject *parent = nullptr);
    ~UsbGadget() override;

    // The account the unprivileged app runs as (default "defaultuser", the
    // Sailfish OS device user). It is given the FunctionFS endpoints.
    void setDeviceUser(const QString &user) { m_deviceUser = user; }
    QString deviceUser() const { return m_deviceUser; }

    void start();
    // keepAccessory: with the cable still in, stay the car's accessory until
    // it is pulled (false: the normal USB is back when this returns).
    void stop(bool keepAccessory = true);
    void carAnswered();
    // A session is on (from start() until it stopped or failed).
    bool running() const { return m_worker && m_worker->isRunning(); }

signals:
    void log(const QString &line);
    void startRequested(const QString &model, const QString &serial);
    void ready(const QString &ffsDir);
    void unasked(const QString &ffsDir);
    void retracted(const QString &reason);
    void failed(const QString &reason);
    // A USB host (a car or a computer, not a plain charger) was just plugged
    // in while no wired session was running.
    void cablePlugged();
    // The cable went away (the bus stayed "not attached" for 3 s, outside our
    // own gadget switching), during a wired session or not.
    void cableUnplugged();

private:
    // Cable watch: kernel uevents (power supply / USB) wake a short poll of the
    // UDC state; "not attached" -> "configured" outside our own gadget work is a
    // plug, and a lasting "not attached" an unplug. carfish-autostartd (a user
    // service) acts on both.
    void setupCableWatch();
    void onUevent();
    void checkCable();
    QString udcState() const;
    bool recentGadgetWork() const;
    bool busy() const;
    int m_uevent = -1;
    QTimer *m_cablePoll = nullptr;
    int m_pollTicks = 0;
    QString m_udcState;
    QElapsedTimer m_lastGadgetWork; // our own unbind/rebind look like replugs

    // After a session the phone may still be the car's accessory: watch for
    // the cable to go, then put the normal USB back.
    void watchParked();
    QTimer *m_parkPoll = nullptr;
    int m_parkGone = 0;            // polls in a row without the car
    QThread *m_unparker = nullptr;

    QString m_deviceUser = QStringLiteral("defaultuser");
    UsbGadgetWorker *m_worker = nullptr;
    // Workers that did not stop in time (blocked in the kernel); they delete
    // themselves when they finish. New attempts refuse to start meanwhile.
    QList<QPointer<UsbGadgetWorker>> m_abandoned;
};

// D-Bus face of UsbGadget (interface org.carfish.Usb1).
//
// A session belongs to the client that called Start(): when that client
// leaves the bus without Stop() (it crashed or was killed), the session is
// stopped for it, so that the phone does not stay an accessory with usb-moded
// stopped. `bus` is the connection the gadget is exported on.
class UsbGadgetAdaptor : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.carfish.Usb1")
public:
    explicit UsbGadgetAdaptor(UsbGadget *usb, const QDBusConnection &bus = QDBusConnection::systemBus());

public slots:
    void Start(const QDBusMessage &message);
    void Stop(const QDBusMessage &message);
    // The client read the car's first bytes from the accessory: after
    // Unasked() this keeps it (see UsbGadgetWorker::unasked).
    void CarAnswered(const QDBusMessage &message);

signals:
    void CablePlugged();
    void CableUnplugged();
    void Ready(const QString &ffsDir);
    void Unasked(const QString &ffsDir);
    void Retracted(const QString &reason);
    void StartRequested(const QString &model, const QString &serial);
    void Failed(const QString &reason);
    void Log(const QString &line);

private:
    UsbGadget *m_usb;
    QDBusConnection m_bus;
    QDBusServiceWatcher *m_client;   // the client the running session belongs to
};

} // namespace carfish
