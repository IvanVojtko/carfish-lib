#pragma once

#include <QObject>
#include <QString>

namespace carfish {

// App-side proxy for the privileged USB gadget switch (UsbGadget, exported on
// the system bus as interface org.carfish.Usb1 at /org/carfish/Usb). The app
// runs as the unprivileged device user and cannot touch configfs / usb-moded;
// it asks the helper to wait for the car's AOA START and rebuild the gadget as
// a FunctionFS accessory, then receives the FunctionFS mount dir to open with
// UsbFfsTransport. See docs/dbus-helper.md.
class UsbGadgetClient : public QObject
{
    Q_OBJECT
public:
    // service: the bus name the helper owns (see system/usbgadget.h).
    explicit UsbGadgetClient(QObject *parent = nullptr,
                             const QString &service = QStringLiteral("org.carfish.Helper"));
    ~UsbGadgetClient() override;

    void start(); // begin the AOA wait + gadget switch
    void stop();  // end the session (the helper restores usb-moded once the cable is out)
    // The car sent its first bytes over the transport opened on ready() or
    // unasked(). After unasked() this is what keeps the accessory: without it
    // the helper takes it away again and retracted() follows.
    void carAnswered();

signals:
    void ready(const QString &ffsDir);          // gadget bound; ep0/ep1/ep2 ready
    // The car set the phone up without asking for Android Auto, and the helper
    // put the accessory on the bus all the same (a head unit that was answered
    // "yes" once with nobody waiting does not ask again). Open a transport on
    // ffsDir as for ready(); whether the car talks to it is not known yet.
    void unasked(const QString &ffsDir);
    // The car said nothing to the unasked accessory: it is gone again, and the
    // helper is back to waiting for the car. Drop the transport.
    void retracted(const QString &reason);
    void startRequested(const QString &model);  // AOA START seen (diagnostic)
    void failed(const QString &reason);
    void log(const QString &line);

private:
    QString m_service;
    bool m_started = false;
};

} // namespace carfish
