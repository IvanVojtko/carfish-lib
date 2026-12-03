#pragma once

#include <QDBusMessage>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

namespace carfish {

class Session;

// The phone's side of the Bluetooth pairing a car asks for over Android Auto,
// through BlueZ (ported from Autosail's CarBluetooth).
//
// The session sends the phone's address on the car's Bluetooth channel and the
// car answers "accepted", maybe "already paired". Then the phone connects to
// the car when it has a pairing with it, else pairs. A pairing the phone has
// is forgotten only when connecting shows the car lost the key, never on the
// car's answer alone (a Honda says "not paired" first about a phone it knows).
// While pairing, the car sends the passkey it shows over
// Android Auto; BluetoothPairer compares it with the one BlueZ asks to confirm
// and tells the car the result, and the car completes its side only then.
// Without that, a car that dropped the phone's key (a Mazda Connect unit
// showing "couldn't pair device") never pairs again, and keeps its own screen.
//
// It registers an org.bluez.Agent1 (KeyboardDisplay) at
// /org/carfish/bluetoothagent for the pairings it starts, and rejects requests
// for any device other than the car. On Sailfish OS only processes in the
// privileged group may register a BlueZ agent (see docs/integration.md).
//
//   carfish::BluetoothPairer pairer;
//   pairer.attach(session);   // per session; detaches when it finishes
class BluetoothPairer : public QObject
{
    Q_OBJECT
public:
    explicit BluetoothPairer(QObject *parent = nullptr);
    ~BluetoothPairer() override;

    // The phone's Bluetooth address from BlueZ (Adapter1.Address of the first
    // of hci0..hci3; the number varies, hci1 on a Jolla Phone 2026), upper case,
    // or empty without BlueZ. The adapter has an address even when powered off.
    static QString localAddress();

    // Follow a session: its pairing response and authentication data drive this
    // object, and authenticationResult() goes back to it. reset() when the
    // session finishes. Attaching another session detaches the previous one.
    void attach(Session *session);

    // Or wire it by hand:
    // The car's answer to the pairing request (Session::bluetoothPairingResponse).
    void pairingResponse(bool ok, bool alreadyPaired, const QString &carAddress);
    // The passkey or PIN the car shows (Session::bluetoothAuthenticationData).
    void authenticationData(const QString &authData);
    // The session ended: forget the car, stop discovering, cancel a pending ask.
    void reset();

signals:
    // Tell the car whether its passkey matched (Session::sendBluetoothAuthenticationResult).
    void authenticationResult(bool match);
    // The car's Bluetooth (HFP/A2DP) is connected.
    void carConnected(const QString &carAddress);
    void log(const QString &line);

private:
    friend class BluetoothAgentAdaptor;
    enum class Ask { None, Confirmation, PinCode, Passkey };

    // org.bluez.Agent1, through BluetoothAgentAdaptor.
    void agentRelease();
    QString agentRequestPinCode(const QString &device, const QDBusMessage &msg);
    quint32 agentRequestPasskey(const QString &device, const QDBusMessage &msg);
    void agentRequestConfirmation(const QString &device, quint32 passkey, const QDBusMessage &msg);
    void agentAuthorize(const QString &device, const QDBusMessage &msg);
    void agentCancel();
    bool isCar(const QString &device, const QDBusMessage &msg);
    void ask(Ask what, const QDBusMessage &msg);

    static QString adapterPath();
    QString devicePath() const;
    QVariant deviceProperty(const QString &name) const;
    bool deviceExists() const;
    bool registerAgent();
    void stopDiscovery();
    void connectCar();
    void removeAndPair();
    void pair();
    void startPairing();
    void answerPending();
    void onDiscoveryTick();
    void onAuthTimeout();

    QPointer<Session> m_session;
    QMetaObject::Connection m_conns[4];
    QString m_adapter;
    QString m_car;           // the car's address, upper case
    bool m_carSaysPaired = false; // "already paired" in the car's latest answer
    bool m_busy = false;     // looking for the car, pairing or connecting
    bool m_connected = false; // the car's Bluetooth is connected (reported once per car)
    bool m_agentRegistered = false;
    bool m_discovering = false;
    int m_waited = 0;
    QTimer m_discoveryTimer;
    QString m_authData;      // from the car
    Ask m_ask = Ask::None;
    quint32 m_passkey = 0;   // from BlueZ (RequestConfirmation)
    QDBusMessage m_pendingReply;
    QTimer m_authTimer;
    int m_generation = 0;    // bumped by reset(), so late D-Bus answers are dropped
};

} // namespace carfish
