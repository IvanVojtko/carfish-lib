#pragma once

#include <QString>
#include <QStringList>
#include <QVector>

// Header-only Bluetooth helpers for wireless Android Auto. No linking needed,
// so small tools (e.g. an auto-start daemon) can use them without pulling in
// the rest of the library.
namespace carfish {

// The Android Auto wireless service UUID that head units advertise over SDP,
// and the byte-reversed form some (buggy) head units advertise instead.
inline QString androidAutoUuid() { return QStringLiteral("4de17a00-52cb-11e6-bdf4-0800200c9a66"); }
inline QString androidAutoUuidReversed() { return QStringLiteral("669a0c20-0008-f4bd-e611-cb52007ae14d"); }

inline bool isAndroidAutoUuid(const QString &u)
{
    return u.compare(androidAutoUuid(), Qt::CaseInsensitive) == 0
        || u.compare(androidAutoUuidReversed(), Qt::CaseInsensitive) == 0;
}

// True if a BlueZ device's UUIDs property lists the Android Auto service.
inline bool advertisesAndroidAuto(const QStringList &uuids)
{
    for (const QString &u : uuids)
        if (isAndroidAutoUuid(u))
            return true;
    return false;
}

// Why a paired device clearly isn't a car, from its Bluetooth Class of Device,
// or "" when it may be one (car audio, hands-free, or unknown class).
inline QString notACarReason(quint32 cls)
{
    if (cls == 0)
        return QString();
    const quint32 major = (cls >> 8) & 0x1f;
    const quint32 minor = (cls >> 2) & 0x3f;
    switch (major) {
    case 1: return QStringLiteral("computer");
    case 2: return QStringLiteral("phone");
    case 5: return QStringLiteral("keyboard/mouse");
    case 6: return QStringLiteral("printer/camera");
    case 7: return QStringLiteral("wearable");
    case 8: return QStringLiteral("toy");
    case 9: return QStringLiteral("health device");
    case 4: // audio/video: keep hands-free (2) and car audio (8)
        switch (minor) {
        case 1: return QStringLiteral("headset");
        case 5: return QStringLiteral("loudspeaker");
        case 6: return QStringLiteral("headphones");
        case 7: return QStringLiteral("portable audio");
        case 12: case 13: case 14: case 15: case 16: return QStringLiteral("video device");
        default: return QString();
        }
    default:
        return QString();
    }
}

// ---- Pairing the car's Bluetooth (Session's Bluetooth channel, BluetoothPairer)

// Values of the car's BluetoothPairingMethod (proto/aap.proto).
enum class BluetoothPairingMethod {
    Unavailable = -1,
    OutOfBand = 1,
    NumericComparison = 2,
    PasskeyEntry = 3,
    Pin = 4,
};

// A Bluetooth address as head units compare it: text, upper case, colons
// ("aa:bb:..." -> "AA:BB:..."), as Android writes it.
inline QString bluetoothAddressText(const QString &address)
{
    return address.trimmed().toUpper();
}

// The method the phone asks for in its pairing request: numeric comparison
// when the car offers it (or lists nothing), else PIN, else the first listed.
inline int choosePairingMethod(const QVector<int> &offered)
{
    const int numeric = int(BluetoothPairingMethod::NumericComparison);
    const int pin = int(BluetoothPairingMethod::Pin);
    if (offered.isEmpty() || offered.contains(numeric))
        return numeric;
    if (offered.contains(pin))
        return pin;
    return offered.first();
}

// A six-digit passkey as the car sends it in its authentication data
// (BlueZ's 1234 -> "001234").
inline QString pairingPasskeyText(quint32 passkey)
{
    return QStringLiteral("%1").arg(passkey, 6, 10, QLatin1Char('0'));
}

// True when the passkey the car shows is the one BlueZ asks to confirm.
inline bool pairingPasskeyMatches(const QString &carAuthData, quint32 bluezPasskey)
{
    return carAuthData.trimmed() == pairingPasskeyText(bluezPasskey);
}

// BlueZ's object path for a device on an adapter
// ("/org/bluez/hci0", "AA:BB:CC:DD:EE:FF" -> "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF").
inline QString bluezDevicePath(const QString &adapterPath, const QString &address)
{
    return adapterPath + QStringLiteral("/dev_") + bluetoothAddressText(address).replace(QLatin1Char(':'), QLatin1Char('_'));
}

// What the phone does after the car's pairing response.
enum class PairingStep {
    Connect, // the phone has a pairing with the car: connect HFP/A2DP
    Pair,    // the phone doesn't know the car: discover it and pair
};

// The response's "already paired" flag does not decide this. A Honda (protocol
// 1.0) answers twice, first without the flag and a second later with it, while
// the phone is paired and connected: forgetting the pairing on the car's word
// would throw away one that works. A key the car really lost shows when
// connecting fails, and BluetoothPairer pairs afresh then.
inline PairingStep pairingStep(bool phoneHasPairing)
{
    return phoneHasPairing ? PairingStep::Connect : PairingStep::Pair;
}

} // namespace carfish
