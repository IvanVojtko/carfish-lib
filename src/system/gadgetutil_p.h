#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

// What the root-side USB gadget code shares: sysfs / configfs file helpers,
// timed UDC writes, and the rule that only one of the library's gadget
// sessions (Android Auto accessory, MirrorLink network) owns the phone's USB
// at a time. Private to carfish::system.
namespace carfish {
namespace gadgetutil {

bool writeFile(const QString &path, const QByteArray &data);
bool writeStr(const QString &path, const QString &value); // value + newline
QByteArray readFileRaw(const QString &path);
QString readTrim(const QString &path);

void runCmd(const QString &program, const QStringList &args, int timeoutMs = 10000);
QString cmdOutput(const QString &program, const QStringList &args, int timeoutMs = 3000);
bool serviceActive(const QString &unit);
bool serviceEnabled(const QString &unit);

// Writing a gadget's UDC file (bind / unbind) can block inside the kernel; seen
// in the field right after a car's AOA START on reconnect, which froze the
// worker for good (no log, no restore, usb-moded left stopped). The write is
// done on a throwaway thread and given up on after timeoutMs, so the caller can
// report and clean up instead. A write that never returns leaks its thread;
// while one is outstanding udcStuck() stays true and further writes are
// refused (they would only queue behind the same kernel lock).
enum class UdcResult { Ok, Failed, TimedOut };
UdcResult writeUdc(const QString &gadget, const QString &value, int timeoutMs, qint64 *tookMs);
bool udcStuck();

// The configfs gadget ("g1" when there is one), its first config and the
// first USB device controller; empty when there is none.
QString findGadget();
QString firstConfig(const QString &gadget);
QString firstUdc();
QString udcState(const QString &udc);

// One gadget session at a time. claim() is false while another one holds the
// gadget; claimedBy() names it for the user ("Android Auto", "MirrorLink").
bool claim(const char *who);
void release();
QString claimedBy();
// The sessions' own unbinds and rebinds look like a cable being replugged:
// noteWork() marks one, msSinceWork() tells the cable watch how long ago
// (a large number when never).
void noteWork();
qint64 msSinceWork();

} // namespace gadgetutil
} // namespace carfish
