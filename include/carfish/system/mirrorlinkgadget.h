#pragma once

#include "dhcp.h"

#include <QByteArray>
#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QString>
#include <QThread>
#include <QVector>
#include <atomic>
#include <memory>

class QDBusMessage;
class QDBusServiceWatcher;

namespace carfish {

namespace gadgetutil {
class KernelUsbLog;
}

// Root-side MirrorLink bring-up over USB.
//
// MirrorLink is IP: the car (the USB host) expects the phone to be a CDC-NCM
// network adapter with a DHCP server behind it, and finds the phone's
// MirrorLink server on that network (ETSI TS 103 544-1). This helper:
//
//   1. stops usb-moded (it would rewrite the gadget back to charging / MTP),
//   2. rebuilds the configfs gadget with one network function ("ncm.ml") and,
//      to answer the car's MirrorLink USB command (vendor request 0xF0), a
//      FunctionFS function ("ffs.ml") that sees the device's control requests,
//   3. gives the new interface the phone's address (192.168.<subnet>.2/24),
//   4. serves the car an address by DHCP, and
//   5. puts the gadget back and restarts usb-moded on stop.
//
// The unprivileged app then runs a MirrorLinkSession on the address. Only one
// of UsbGadget (Android Auto) and MirrorLinkGadget can hold the USB at a time.
// See docs/transport-mirrorlink.md.
//
// For logs from cars nobody of us can reach, the worker writes down what the
// phone sees of the USB port: the bus state before it touches anything (was a
// USB host talking to the phone?), each change of it afterwards, the USB role
// and charger port type, and the kernel's lines about the controller. A port
// that stays silent is reported (noUsbHost()).

class MirrorLinkGadgetWorker : public QThread
{
    Q_OBJECT
public:
    struct Options {
        QString function = QStringLiteral("ncm"); // configfs function type
        int subnet = 7;                           // 192.168.<subnet>.0/24
        bool answerUsbCommand = true;
        QString interface;                        // not empty: no gadget, this interface
    };
    explicit MirrorLinkGadgetWorker(const Options &options, QObject *parent = nullptr);
    ~MirrorLinkGadgetWorker() override;

    void requestStop() { m_stop.store(true); }

signals:
    void log(const QString &line);
    void ready(const QString &interface, const QString &address);
    void carAddress(const QString &address);
    void usbCommand(const QString &version);
    void busState(const QString &state);
    void noUsbHost();
    void failed(const QString &reason);

protected:
    void run() override;

private:
    bool setUdc(const QString &udc, const char *why);
    // Unbind, show the car only the network function (+ the command function)
    // and bind again.
    bool buildGadget(bool withCommand, QString *error);
    bool addCommandFunction(QString *error);
    void removeOwnFunctions();
    // Wait for the network interface, give it the phone's address, open the
    // DHCP socket.
    bool bringUpNetwork(QString *error);
    void closeNetwork();
    void serve();                    // until stop is requested
    void handleDhcp();
    void handleEp0();
    void handleSetup(const unsigned char *setup);
    void restore();
    void logSome(const QString &key, const QString &line);
    void logBefore();                // the port before the gadget is touched
    void logKernel();                // new kernel lines about the USB
    void reportNoHost(qint64 forMs);
    QString portSummary() const;     // USB role and power

    Options m_options;
    std::atomic_bool m_stop{false};
    QString m_gadget;
    QString m_config;
    QString m_udc;
    QString m_interface;
    quint32 m_address = 0;
    bool m_usbModedStopped = false;
    bool m_wasBound = false;
    bool m_udcStuck = false;
    bool m_built = false;
    bool m_commandFunction = false;
    QVector<QPair<QString, QByteArray>> m_hidden; // config links taken out: name, target
    int m_ep0 = -1;
    int m_dhcp = -1;
    std::unique_ptr<dhcp::Server> m_dhcpServer;
    int m_commands = 0;
    QHash<QString, int> m_logCounts;
    bool m_hostBefore = false;       // a USB host was talking to the phone before the switch
    bool m_hostAfter = false;        // and one has since
    std::unique_ptr<gadgetutil::KernelUsbLog> m_kernel;
    int m_kernelLines = 0;           // logged this session
};

// Owns the worker and re-emits its signals; exposed on D-Bus by
// MirrorLinkGadgetAdaptor.
class MirrorLinkGadget : public QObject
{
    Q_OBJECT
public:
    explicit MirrorLinkGadget(QObject *parent = nullptr);
    ~MirrorLinkGadget() override;

    // The third number of the USB network, 192.168.<subnet>.0/24 (2..127; the
    // phone is .2, the car gets .44). Another one is taken when the phone
    // already has that network on another interface. Default 7.
    void setSubnet(int subnet) { m_options.subnet = subnet; }
    // The configfs network function: "ncm" (what MirrorLink specifies), or
    // "ecm" / "rndis" for experiments with a head unit that wants those.
    void setNetworkFunction(const QString &function) { m_options.function = function; }
    // Answer the car's MirrorLink USB command (default). It takes a second,
    // vendor-specific USB interface; without it the command is refused
    // (STALL), which the specification reads as "not a MirrorLink phone",
    // though a VW MIB2 went on regardless. If the car does not configure the
    // phone with that interface present, it is dropped automatically.
    void setAnswerUsbCommand(bool answer) { m_options.answerUsbCommand = answer; }
    // For tests without a car: leave the USB gadget alone and only give this
    // existing network interface the phone's address and serve DHCP on it
    // (one end of a veth pair, a network cable to a machine playing the car).
    void setInterface(const QString &interface) { m_options.interface = interface; }

    void start();
    void stop();
    // A session is on (from start() until it stopped or failed).
    bool running() const { return m_worker && m_worker->isRunning(); }

signals:
    void log(const QString &line);
    // The network is up: interface name and the phone's address on it.
    void ready(const QString &interface, const QString &address);
    // The car was given this address.
    void carAddress(const QString &address);
    // The car sent the MirrorLink USB command; version as "major.minor".
    void usbCommand(const QString &version);
    // What the car does on the bus, each time it changes: the USB device
    // state as the kernel names it ("not attached" while no USB host talks to
    // the phone, "default" and "addressed" while one sets it up, "configured"
    // once it has).
    void busState(const QString &state);
    // No USB host has talked to the phone for 20 s (after the switch, or
    // after the last one left): the cable is not in, or it or the car's
    // socket carries power only, or the car ignores the phone. The session
    // goes on waiting; busState() tells when a host does turn up.
    void noUsbHost();
    void failed(const QString &reason);

private:
    void recoverLeftover();

    MirrorLinkGadgetWorker::Options m_options;
    MirrorLinkGadgetWorker *m_worker = nullptr;
    // Workers that did not stop in time (blocked in the kernel); they delete
    // themselves when they finish.
    QList<QPointer<MirrorLinkGadgetWorker>> m_abandoned;
};

// D-Bus face of MirrorLinkGadget (interface org.carfish.MirrorLink1).
//
// A session belongs to the client that called Start(): when that client
// leaves the bus without Stop() (it crashed or was killed), the session is
// stopped for it, so that the phone does not stay a network adapter with
// usb-moded stopped. `bus` is the connection the gadget is exported on.
class MirrorLinkGadgetAdaptor : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.carfish.MirrorLink1")
public:
    explicit MirrorLinkGadgetAdaptor(MirrorLinkGadget *gadget,
                                     const QDBusConnection &bus = QDBusConnection::systemBus());

public slots:
    void Start(const QDBusMessage &message);
    void Stop(const QDBusMessage &message);

signals:
    void Ready(const QString &interface, const QString &address);
    void CarAddress(const QString &address);
    void UsbCommand(const QString &version);
    void BusState(const QString &state);
    void NoUsbHost();
    void Failed(const QString &reason);
    void Log(const QString &line);

private:
    MirrorLinkGadget *m_gadget;
    QDBusConnection m_bus;
    QDBusServiceWatcher *m_client;   // the client the running session belongs to
};

// The MirrorLink version in the wValue of the USB command ("1.1"): low byte
// major, high byte minor; 0.1 is what early head units send for 1.0.
QString mirrorLinkUsbCommandVersion(quint16 wValue);
// FunctionFS descriptors of the command function: one vendor-specific
// interface, and the flags that route the device's control requests to it.
QByteArray mirrorLinkCommandDescriptors();

} // namespace carfish
