#pragma once

#include <functional>

#include <QString>

class QDBusConnection;
class QDBusMessage;

namespace carfish {

// Asked before every method call on the interfaces of carfish::system
// (Helper1, Usb1, MirrorLink1): may the sender of `call` have this done? They
// run as root, so an application's helper should say yes only to the
// application. `who` gets a description of the caller for the log. A refused
// call is answered with org.freedesktop.DBus.Error.AccessDenied and does
// nothing. See docs/dbus-helper.md for an example.
//
// Without a check (the default) everybody the bus policy lets through may
// call. Set it once, before the objects are registered on the bus.
using CallerCheck = std::function<bool(const QDBusConnection &bus, const QDBusMessage &call, QString *who)>;
void setCallerCheck(const CallerCheck &check);

} // namespace carfish
