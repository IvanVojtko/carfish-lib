#pragma once

#include <QString>
#include <QStringList>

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

} // namespace carfish
