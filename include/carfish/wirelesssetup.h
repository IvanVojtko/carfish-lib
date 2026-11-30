#pragma once

#include <QByteArray>
#include <QString>
#include <QObject>
#include <QTimer>
#include <QVector>

#include <string>

namespace carfish {

class BluezProfile;
class WifiJoiner;

// Phone side of the Wireless Projection Protocol:
//   1. BlueZ connects RFCOMM to the head unit's AA UUID (phone = client)
//   2. HU -> WifiVersionRequest, phone -> WifiVersionResponse
//   3. HU -> WifiStartRequest{ip, port}, phone -> WifiInfoRequest + WifiStartResponse
//   4. HU -> WifiInfoResponse{ssid, key, bssid}, phone joins the AP
//   5. phone -> WifiConnectStatus, then opens TCP to ip:port (AAP starts)
class WirelessSetup : public QObject
{
    Q_OBJECT
public:
    // helperService: the D-Bus name of the privileged WiFi helper (see
    // WifiJoiner and system/wifihelper.h).
    explicit WirelessSetup(QObject *parent = nullptr,
                           const QString &helperService = QStringLiteral("org.carfish.Helper"));

    // Phone identity sent in WifiVersionResponse. Keep it stable: strict OEM
    // head units withhold WifiStartRequest until the response carries a device
    // serial + instance id, Google's receiver library drops every phone message
    // except pings until it has the instance id, and the head unit uses the
    // instance id to recognise the same phone across USB and wireless.
    struct Identity {
        QString deviceName;  // shown by the car (Bluetooth name)
        QString serial;      // device serial
        QString instanceId;  // stable UUID for this phone; "" = derived from /etc/machine-id
    };
    // Set before start(). Defaults: "Linux phone", "carfish-lib", derived UUID.
    void setIdentity(const Identity &identity);
    Identity identity() const { return m_identity; }

    bool start(QString *error);
    void stop();
    // Connect only to this paired head unit (BlueZ device path), e.g. the car
    // whose Bluetooth connection triggered an automatic start. Empty = every
    // paired device that may be a car. Set before start().
    void setTarget(const QString &devicePath) { m_target = devicePath; }
    // Optional: kick the AA profile on a paired head unit, e.g. from the UI.
    void connectHeadUnit(const QString &devicePath);
    // Re-arm the whole bring-up after a session dropped (called by the application
    // when projection ends) so a lost car reconnects without a manual Stop/Start.
    void retrySoon();

signals:
    void status(const QString &text);
    // Verbose protocol trace routed to the app's durable on-device log (device
    // builds suppress qCInfo), so a failed real-car handshake can be diagnosed.
    void log(const QString &line);
    void readyForProjection(const QString &host, quint16 port);
    void failed(const QString &reason);

private:
    void onRfcommData(const QByteArray &data);
    void handleMessage(quint16 id, const QByteArray &body);
    void send(quint16 id, const std::string &body);   // enqueue, paced
    void writeFrame(quint16 id, const std::string &body);
    void drainSendQueue();
    void onWifiJoined(const QString &localAddress);
    void maybeReady();         // emit readyForProjection once joined + endpoint known
    void scheduleReconnect(const QString &why, int minDelayMs = 0); // auto-retry the bring-up on failure
    void doReconnect();        // re-initiate the RFCOMM connect after a backoff

    BluezProfile *m_profile;
    WifiJoiner *m_wifi;
    Identity m_identity;
    QByteArray m_rx;
    QString m_host;
    quint16 m_port = 0;
    int m_huMajor = 0;
    int m_huMinor = 0;
    bool m_gotMessage = false;
    bool m_haveEndpoint = false;  // WifiStartRequest received
    bool m_joined = false;        // on the head unit's WiFi
    bool m_infoReceived = false;  // WifiInfoResponse received
    bool m_infoRequested = false; // WifiInfoRequest already sent
    bool m_infoRetried = false;
    bool m_ready = false;         // readyForProjection already emitted
    QString m_localAddr;
    QTimer m_infoRetry;           // resend WifiInfoRequest once if credentials are slow
    QTimer m_negotiateTimeout;    // give up if the head unit goes silent mid-bootstrap
    QTimer m_reconnect;           // backoff before re-initiating a failed bring-up
    QTimer m_linkWait;            // ConnectProfile said ok but no RFCOMM socket arrived
    bool m_reconnectPending = false; // a reconnect is already queued (dedupe)
    QString m_target;                // only this device ("" = all candidates)
    void connectTargets();
    bool m_stopped = false;       // user pressed Stop; do not auto-retry
    int m_retryCount = 0;         // consecutive bring-up failures (for backoff)

    // Outgoing frames are paced at least kFrameGapMs apart: some head units
    // (openauto-based) read only one WPP frame per socket read, so two frames
    // in one packet leave the second stuck. Matches F-Auto's officialPhoneOrder.
    struct Outgoing { quint16 id; std::string body; };
    QVector<Outgoing> m_sendQueue;
    QTimer m_sendTimer;
    qint64 m_lastSendMs = 0;

    // Phone-originated WifiPingRequest keepalives. Google-receiver head units
    // drop (or stop talking on) the RFCOMM link if ~10 s pass with no phone ping
    // after the version exchange; a real Android Auto phone pings every 1 s. We
    // start this once we've answered the HU's WifiVersionRequest.
    QTimer m_keepalive;
};

} // namespace carfish
