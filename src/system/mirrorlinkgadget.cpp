#include "carfish/system/mirrorlinkgadget.h"

#include "gadgetutil_p.h"

#include <QDBusMessage>
#include <QDBusServiceWatcher>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTimer>

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace carfish {

using namespace gadgetutil;

static const char *kFfsDir = "/dev/usb-ffs/ml";
static const char *kFfsName = "ml";                 // functions/ffs.ml, mount source "ml"
static const char *kInstance = "ml";                // functions/<function>.ml

// The MirrorLink USB command: host to device, vendor, device recipient.
static constexpr unsigned char kCommandRequestType = 0x40;
static constexpr unsigned char kCommandRequest = 0xF0;

// <linux/usb/functionfs.h>
static constexpr quint32 kFfsDescriptorsMagicV2 = 3;
static constexpr quint32 kFfsStringsMagic = 2;
static constexpr quint32 kFfsHasFsDesc = 1;
static constexpr quint32 kFfsHasHsDesc = 2;
static constexpr quint32 kFfsAllCtrlRecip = 64;     // also requests addressed to the device
static constexpr quint32 kFfsConfig0Setup = 128;    // also before the host configures the device
enum FfsEvent { FfsBind = 0, FfsUnbind = 1, FfsEnable = 2, FfsDisable = 3, FfsSetup = 4, FfsSuspend = 5, FfsResume = 6 };

// A host that enumerates the phone but does not configure it within this time
// is taken to dislike the extra command interface.
static constexpr qint64 kConfigureTimeoutMs = 15000;
// A port on which no USB host has reset the phone for this long is reported
// as silent.
static constexpr qint64 kNoHostMs = 20000;
// Kernel lines in the log: a burst of this many, refilled at one every two
// seconds, and no more than the total in one session. A cable being plugged in
// takes about twenty on a MediaTek phone, and nothing is written in between;
// the limits are for a kernel that turns out to be chattier.
static constexpr int kKernelBurst = 40;
static constexpr int kKernelTotal = 400;

// Milliseconds since boot, counting the time the phone was asleep: with the
// cable out nothing keeps it awake, and a clock that stops with it would let
// "20 s without a host" take minutes.
static qint64 bootMs()
{
    struct timespec ts;
    if (::clock_gettime(CLOCK_BOOTTIME, &ts) != 0)
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return qint64(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// The host has reset the phone (or more): there is one, and it is talking.
// "suspended" is neither here nor there: a host that sleeps, or a controller
// that takes a port with nothing on the data wires for an idle bus.
static bool hostTalking(const QString &busState)
{
    return busState == QLatin1String("default") || busState == QLatin1String("addressed")
        || busState == QLatin1String("configured");
}

static QString errnoText()
{
    return QString::fromLocal8Bit(strerror(errno));
}

static QByteArray le32(quint32 v)
{
    QByteArray b(4, '\0');
    b[0] = char(v & 0xff);
    b[1] = char((v >> 8) & 0xff);
    b[2] = char((v >> 16) & 0xff);
    b[3] = char((v >> 24) & 0xff);
    return b;
}

QString mirrorLinkUsbCommandVersion(quint16 wValue)
{
    const int major = wValue & 0xff, minor = wValue >> 8;
    if (major == 0 && minor == 1)
        return QStringLiteral("1.0");
    return QStringLiteral("%1.%2").arg(major).arg(minor);
}

QByteArray mirrorLinkCommandDescriptors()
{
    // One vendor-specific interface with a bulk pair (FunctionFS binds
    // reliably only with endpoints; they are never opened).
    auto endpoint = [](unsigned char address, quint16 maxPacket) {
        QByteArray b(7, '\0');
        b[0] = 7;
        b[1] = 0x05;                 // ENDPOINT
        b[2] = char(address);
        b[3] = 0x02;                 // bulk
        b[4] = char(maxPacket & 0xff);
        b[5] = char(maxPacket >> 8);
        return b;
    };
    const QByteArray interface = QByteArray::fromHex("0904" "0000" "02" "ff0000" "01"); // iInterface = string 1
    const QByteArray fullSpeed = interface + endpoint(0x81, 64) + endpoint(0x02, 64);
    const QByteArray highSpeed = interface + endpoint(0x81, 512) + endpoint(0x02, 512);
    const QByteArray body = le32(3) + le32(3) + fullSpeed + highSpeed;
    return le32(kFfsDescriptorsMagicV2) + le32(quint32(12 + body.size()))
        + le32(kFfsHasFsDesc | kFfsHasHsDesc | kFfsAllCtrlRecip | kFfsConfig0Setup) + body;
}

static QByteArray commandStrings()
{
    QByteArray body = QByteArray::fromHex("0904"); // language 0x0409
    body += "MirrorLink";
    body += '\0';
    return le32(kFfsStringsMagic) + le32(quint32(16 + body.size())) + le32(1) + le32(1) + body;
}

// ------------------------------------------------------------- network

static QString interfaceName(const QString &functionDir)
{
    // "usb0" once the function is bound; "(unnamed net_device)" or a pattern
    // such as "usb%d" before.
    const QString name = readTrim(functionDir + QStringLiteral("/ifname"));
    return (name.isEmpty() || name.contains(QLatin1Char('%')) || name.contains(QLatin1Char(' '))
            || name.contains(QLatin1Char('('))) ? QString() : name;
}

// True when an interface other than ours already has an address in
// 192.168.<subnet>.0/24.
static bool subnetInUse(int subnet, const QString &ourInterface)
{
    struct ifaddrs *list = nullptr;
    if (getifaddrs(&list) != 0)
        return false;
    bool used = false;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || ourInterface == QLatin1String(i->ifa_name))
            continue;
        const quint32 a = ntohl(reinterpret_cast<sockaddr_in *>(i->ifa_addr)->sin_addr.s_addr);
        if ((a >> 8) == ((192u << 16) | (168u << 8) | quint32(subnet)))
            used = true;
    }
    freeifaddrs(list);
    return used;
}

static bool configureInterface(const QString &name, quint32 address, quint32 netmask, QString *error)
{
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        *error = QStringLiteral("socket: %1").arg(errnoText());
        return false;
    }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name.toLocal8Bit().constData(), IFNAMSIZ - 1);
    auto *sin = reinterpret_cast<sockaddr_in *>(&ifr.ifr_addr);
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(address);
    bool ok = ::ioctl(fd, SIOCSIFADDR, &ifr) == 0;
    if (ok && address == 0) { // 0.0.0.0 takes the address off; nothing else to set
        ::close(fd);
        return true;
    }
    if (ok) {
        sin->sin_addr.s_addr = htonl(netmask);
        ok = ::ioctl(fd, SIOCSIFNETMASK, &ifr) == 0;
    }
    if (ok)
        ok = ::ioctl(fd, SIOCGIFFLAGS, &ifr) == 0;
    if (ok) {
        ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
        ok = ::ioctl(fd, SIOCSIFFLAGS, &ifr) == 0;
    }
    if (!ok)
        *error = QStringLiteral("configuring %1: %2").arg(name, errnoText());
    ::close(fd);
    return ok;
}

// A permanent neighbour entry, so a DHCP reply can go to an address the
// client does not answer ARP for yet.
static bool addNeighbour(int socketFd, const QString &interface, quint32 address, const QByteArray &mac)
{
    if (mac.size() != 6)
        return false;
    struct arpreq req;
    memset(&req, 0, sizeof(req));
    auto *pa = reinterpret_cast<sockaddr_in *>(&req.arp_pa);
    pa->sin_family = AF_INET;
    pa->sin_addr.s_addr = htonl(address);
    req.arp_ha.sa_family = ARPHRD_ETHER;
    memcpy(req.arp_ha.sa_data, mac.constData(), 6);
    req.arp_flags = ATF_COM;
    strncpy(req.arp_dev, interface.toLocal8Bit().constData(), sizeof(req.arp_dev) - 1);
    return ::ioctl(socketFd, SIOCSARP, &req) == 0;
}

// --------------------------------------------------------------- worker

MirrorLinkGadgetWorker::MirrorLinkGadgetWorker(const Options &options, QObject *parent)
    : QThread(parent)
    , m_options(options)
{
}

MirrorLinkGadgetWorker::~MirrorLinkGadgetWorker() = default;

QString MirrorLinkGadgetWorker::portSummary() const
{
    const QString role = usbRole();
    return QStringLiteral("USB role %1, power: %2").arg(role.isEmpty() ? QStringLiteral("unknown") : role, usbPower());
}

// The one thing a log taken afterwards cannot tell otherwise: whether a USB
// host was talking to the phone while it still was its everyday self. If one
// was, the cable and the car's socket carry data, and a silent port after the
// switch is about the switch; if none was, they may carry power only.
void MirrorLinkGadgetWorker::logBefore()
{
    const QString cfgDir = m_gadget + QStringLiteral("/configs/") + m_config;
    QStringList functions;
    for (const QString &name : QDir(cfgDir).entryList(QDir::NoDotAndDotDot | QDir::System | QDir::Files | QDir::Dirs)) {
        if (QFileInfo(cfgDir + QLatin1Char('/') + name).isSymLink())
            functions << name;
    }
    const bool bound = !readTrim(m_gadget + QStringLiteral("/UDC")).isEmpty();
    const QString state = udcState(m_udc);
    m_hostBefore = bound && hostTalking(state);
    QString meaning;
    if (!bound)
        meaning = QStringLiteral(" (the phone is off the bus, so this says nothing about the car)");
    else if (m_hostBefore)
        meaning = QStringLiteral(" (a USB host is talking to the phone)");
    else if (state == QLatin1String("not attached"))
        meaning = QStringLiteral(" (no USB host is talking to the phone)");
    emit log(QStringLiteral("usb: before the switch: bus state %1%2, %3; gadget %4:%5 %6 with %7")
                 .arg(state.isEmpty() ? QStringLiteral("unknown") : state, meaning, portSummary(),
                      readTrim(m_gadget + QStringLiteral("/idVendor")), readTrim(m_gadget + QStringLiteral("/idProduct")),
                      bound ? QStringLiteral("on the bus") : QStringLiteral("off the bus"),
                      functions.isEmpty() ? QStringLiteral("no functions") : functions.join(QStringLiteral(", "))));
}

void MirrorLinkGadgetWorker::logKernel()
{
    if (!m_kernel)
        return;
    for (const QString &line : m_kernel->take()) {
        if (++m_kernelLines == kKernelTotal)
            emit log(QStringLiteral("usb: kernel: (%1 lines shown; no more in this session)").arg(kKernelTotal));
        else if (m_kernelLines < kKernelTotal)
            emit log(QStringLiteral("usb: kernel: ") + line);
    }
}

void MirrorLinkGadgetWorker::reportNoHost(qint64 forMs)
{
    const QString role = usbRole();
    const QString power = usbPower();
    const QString seen = QStringLiteral("bus state %1, %2").arg(udcState(m_udc), portSummary());
    QString what;
    if (power == QLatin1String("no USB power")) {
        what = QStringLiteral("There is no power on the USB port: is the cable plugged in at both ends, and the car on?");
    } else if (m_hostAfter) {
        what = QStringLiteral("The car talked to the phone earlier in this session and has stopped, with the cable "
                              "still in. Unplug the cable and plug it back in.");
    } else if (m_hostBefore) {
        // Not the cable: it carried data a moment ago.
        what = QStringLiteral("A USB host was talking to the phone before the switch to MirrorLink, so the cable and "
                              "the socket carry data: the car has not come back to the phone since. Unplug the cable "
                              "and plug it back in; if the car stays away, send this log.");
    } else if (role == QLatin1String("none")) {
        what = QStringLiteral("The phone takes what it is plugged into for a charger, not for a USB host. Use the USB "
                              "socket the car has for phones (not one that only charges).");
    } else {
        what = QStringLiteral("The phone offers itself on the USB port and nothing answers. A cable or a socket with "
                              "only the power wires connected looks like this: use a data cable, in the USB socket "
                              "the car has for phones (not one that only charges).");
    }
    logSome(QStringLiteral("no-host"), QStringLiteral("usb: no USB host has talked to the phone for %1 s (%2). %3")
                                           .arg(forMs / 1000).arg(seen, what));
    emit noUsbHost();
}

void MirrorLinkGadgetWorker::logSome(const QString &key, const QString &line)
{
    // The car repeats itself for as long as it is not satisfied.
    const int n = ++m_logCounts[key];
    if (n <= 3)
        emit log(line);
    else if (n % 25 == 0)
        emit log(line + QStringLiteral(" (%1 times now)").arg(n));
}

bool MirrorLinkGadgetWorker::setUdc(const QString &udc, const char *why)
{
    const QString what = udc.isEmpty() ? QStringLiteral("unbind") : QStringLiteral("bind");
    qint64 took = 0;
    noteWork();
    const UdcResult r = writeUdc(m_gadget, udc, 5000, &took);
    noteWork();
    if (r == UdcResult::TimedOut) {
        m_udcStuck = true;
        emit log(QStringLiteral("usb: UDC %1 (%2) is stuck in the kernel (no return after %3 ms); "
                                "unplug the USB cable, or reboot the phone if that does not help")
                     .arg(what, QLatin1String(why)).arg(took));
        return false;
    }
    if (took > 1000)
        emit log(QStringLiteral("usb: UDC %1 (%2) took %3 ms").arg(what, QLatin1String(why)).arg(took));
    if (r == UdcResult::Failed) {
        emit log(QStringLiteral("usb: UDC %1 (%2) failed").arg(what, QLatin1String(why)));
        return false;
    }
    return true;
}

// Takes the functions this class adds out of the gadget again (also what an
// interrupted session left behind). The gadget must be unbound.
void MirrorLinkGadgetWorker::removeOwnFunctions()
{
    if (m_ep0 >= 0) {
        ::close(m_ep0); // releases FunctionFS so the mount can go
        m_ep0 = -1;
    }
    const QString functions = m_gadget + QStringLiteral("/functions/");
    const QStringList configs = QDir(m_gadget + QStringLiteral("/configs")).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    const QStringList types { QStringLiteral("ncm"), QStringLiteral("ecm"), QStringLiteral("rndis"), QStringLiteral("ffs") };
    for (const QString &type : types) {
        const QString name = type + QLatin1Char('.') + QLatin1String(kInstance);
        for (const QString &c : configs)
            ::unlink((m_gadget + QStringLiteral("/configs/") + c + QLatin1Char('/') + name).toLocal8Bit().constData());
        if (type == QLatin1String("ffs"))
            ::umount2(kFfsDir, MNT_DETACH);
        ::rmdir((functions + name).toLocal8Bit().constData());
    }
    m_commandFunction = false;
}

bool MirrorLinkGadgetWorker::addCommandFunction(QString *error)
{
    const QString dir = m_gadget + QStringLiteral("/functions/ffs.") + QLatin1String(kFfsName);
    if (!QDir().mkpath(dir)) {
        *error = QStringLiteral("this kernel has no FunctionFS (CONFIG_USB_CONFIGFS_F_FS)");
        return false;
    }
    QDir().mkpath(QString::fromLatin1(kFfsDir));
    ::umount2(kFfsDir, MNT_DETACH); // a stale mount
    if (::mount(kFfsName, kFfsDir, "functionfs", 0, nullptr) != 0) {
        *error = QStringLiteral("mount functionfs: %1").arg(errnoText());
        return false;
    }
    m_ep0 = ::open((QByteArray(kFfsDir) + "/ep0").constData(), O_RDWR | O_CLOEXEC);
    if (m_ep0 < 0) {
        *error = QStringLiteral("open ep0: %1").arg(errnoText());
        return false;
    }
    const QByteArray descriptors = mirrorLinkCommandDescriptors();
    if (::write(m_ep0, descriptors.constData(), size_t(descriptors.size())) != descriptors.size()) {
        // Old kernels (before about 4.7) do not know the flags that route
        // device requests here.
        *error = QStringLiteral("FunctionFS refused the descriptors: %1 (an old kernel without control request routing?)")
                     .arg(errnoText());
        return false;
    }
    const QByteArray strings = commandStrings();
    if (::write(m_ep0, strings.constData(), size_t(strings.size())) != strings.size()) {
        *error = QStringLiteral("FunctionFS refused the strings: %1").arg(errnoText());
        return false;
    }
    // configfs resolves a link's target against the process's working
    // directory: the target must be absolute.
    const QByteArray link = (m_gadget + QStringLiteral("/configs/") + m_config + QStringLiteral("/ffs.")
                             + QLatin1String(kFfsName)).toLocal8Bit();
    if (::symlink(dir.toLocal8Bit().constData(), link.constData()) != 0 && errno != EEXIST) {
        *error = QStringLiteral("link ffs.%1 into the config: %2").arg(QLatin1String(kFfsName), errnoText());
        return false;
    }
    m_commandFunction = true;
    return true;
}

bool MirrorLinkGadgetWorker::buildGadget(bool withCommand, QString *error)
{
    const QString cfgDir = m_gadget + QStringLiteral("/configs/") + m_config;
    if (!readTrim(m_gadget + QStringLiteral("/UDC")).isEmpty() && !setUdc(QString(), "leave the bus for MirrorLink")) {
        *error = QStringLiteral("unbinding the USB controller failed or is stuck");
        return false;
    }
    QThread::msleep(150);
    removeOwnFunctions();

    // Show the car nothing but the network (and command) interface: a head
    // unit that sees a storage or MTP interface first takes the phone for
    // something else. The links are put back on restore.
    for (const QString &name : QDir(cfgDir).entryList(QDir::NoDotAndDotDot | QDir::System | QDir::Files | QDir::Dirs)) {
        const QString path = cfgDir + QLatin1Char('/') + name;
        if (!QFileInfo(path).isSymLink())
            continue;
        const QByteArray target = QFile::symLinkTarget(path).toLocal8Bit();
        if (::unlink(path.toLocal8Bit().constData()) == 0)
            m_hidden << qMakePair(name, target);
    }
    if (!m_hidden.isEmpty()) {
        QStringList names;
        for (const auto &h : m_hidden)
            names << h.first;
        emit log(QStringLiteral("usb: showing the car only the MirrorLink network (hid %1)").arg(names.join(QStringLiteral(", "))));
    }

    const QString function = m_options.function + QLatin1Char('.') + QLatin1String(kInstance);
    const QString functionDir = m_gadget + QStringLiteral("/functions/") + function;
    if (!QDir(functionDir).exists() && ::mkdir(functionDir.toLocal8Bit().constData(), 0755) != 0) {
        *error = m_options.function == QLatin1String("ncm")
            ? QStringLiteral("this kernel has no CDC-NCM gadget function (CONFIG_USB_CONFIGFS_NCM): %1").arg(errnoText())
            : QStringLiteral("this kernel has no \"%1\" gadget function: %2").arg(m_options.function, errnoText());
        return false;
    }
    const QByteArray link = (cfgDir + QLatin1Char('/') + function).toLocal8Bit();
    if (::symlink(functionDir.toLocal8Bit().constData(), link.constData()) != 0 && errno != EEXIST) {
        *error = QStringLiteral("link %1 into the config: %2").arg(function, errnoText());
        return false;
    }

    if (withCommand) {
        QString why;
        if (addCommandFunction(&why)) {
            emit log(QStringLiteral("usb: the car's MirrorLink USB command will be answered"));
        } else {
            emit log(QStringLiteral("usb: cannot answer the MirrorLink USB command (%1); going on with the network only").arg(why));
            // Only the command function: the network function stays.
            if (m_ep0 >= 0) {
                ::close(m_ep0);
                m_ep0 = -1;
            }
            ::unlink((cfgDir + QStringLiteral("/ffs.") + QLatin1String(kFfsName)).toLocal8Bit().constData());
            ::umount2(kFfsDir, MNT_DETACH);
            ::rmdir((m_gadget + QStringLiteral("/functions/ffs.") + QLatin1String(kFfsName)).toLocal8Bit().constData());
            m_commandFunction = false;
        }
    }

    m_built = true;
    if (!setUdc(m_udc, "MirrorLink network")) {
        *error = QStringLiteral("binding the USB controller %1 failed or is stuck").arg(m_udc);
        return false;
    }
    emit log(QStringLiteral("usb: gadget rebuilt as a %1 network adapter%2, id %3:%4")
                 .arg(m_options.function.toUpper(),
                      m_commandFunction ? QStringLiteral(" with the MirrorLink command interface") : QString(),
                      readTrim(m_gadget + QStringLiteral("/idVendor")), readTrim(m_gadget + QStringLiteral("/idProduct"))));
    return true;
}

bool MirrorLinkGadgetWorker::bringUpNetwork(QString *error)
{
    const QString functionDir = m_gadget + QStringLiteral("/functions/") + m_options.function + QLatin1Char('.')
        + QLatin1String(kInstance);
    QElapsedTimer wait;
    wait.start();
    m_interface.clear();
    while (!m_stop.load() && wait.elapsed() < 10000) {
        m_interface = m_options.interface.isEmpty() ? interfaceName(functionDir) : m_options.interface;
        if (!m_interface.isEmpty() && ::if_nametoindex(m_interface.toLocal8Bit().constData()) != 0)
            break;
        m_interface.clear();
        QThread::msleep(200);
    }
    if (m_interface.isEmpty()) {
        *error = m_options.interface.isEmpty()
            ? QStringLiteral("the USB network interface did not appear")
            : QStringLiteral("there is no network interface \"%1\"").arg(m_options.interface);
        return false;
    }

    // 192.168.x.y with x from 2 to 127, and not a network the phone is on already.
    int subnet = qBound(2, m_options.subnet, 127);
    for (int tries = 0; tries < 126 && subnetInUse(subnet, m_interface); ++tries)
        subnet = subnet >= 127 ? 2 : subnet + 1;
    if (subnet != m_options.subnet)
        emit log(QStringLiteral("usb: 192.168.%1.0/24 is in use on this phone; using 192.168.%2.0/24")
                     .arg(m_options.subnet).arg(subnet));
    m_address = (192u << 24) | (168u << 16) | (quint32(subnet) << 8) | 2u;
    if (!configureInterface(m_interface, m_address, 0xffffff00u, error))
        return false;

    m_dhcp = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_UDP);
    if (m_dhcp < 0) {
        *error = QStringLiteral("DHCP socket: %1").arg(errnoText());
        return false;
    }
    const int one = 1;
    ::setsockopt(m_dhcp, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    ::setsockopt(m_dhcp, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    const QByteArray device = m_interface.toLocal8Bit();
    if (::setsockopt(m_dhcp, SOL_SOCKET, SO_BINDTODEVICE, device.constData(), socklen_t(device.size() + 1)) != 0) {
        *error = QStringLiteral("binding the DHCP socket to %1: %2").arg(m_interface, errnoText());
        return false;
    }
    sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons(67);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(m_dhcp, reinterpret_cast<sockaddr *>(&local), sizeof(local)) != 0) {
        *error = QStringLiteral("cannot listen for DHCP on %1: %2").arg(m_interface, errnoText());
        return false;
    }
    // The car gets .44: far from the .1 / .2 / .100 that other things like to take.
    m_dhcpServer.reset(new dhcp::Server(m_address, (m_address & 0xffffff00u) | 44u));
    emit log(QStringLiteral("usb: %1 is up as %2/24; DHCP server ready").arg(m_interface, dhcp::addressText(m_address)));
    return true;
}

void MirrorLinkGadgetWorker::closeNetwork()
{
    if (m_dhcp >= 0)
        ::close(m_dhcp);
    m_dhcp = -1;
    m_dhcpServer.reset();
}

void MirrorLinkGadgetWorker::handleDhcp()
{
    for (;;) {
        char buf[2048];
        sockaddr_in from;
        socklen_t fromLen = sizeof(from);
        const ssize_t n = ::recvfrom(m_dhcp, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&from), &fromLen);
        if (n <= 0)
            return;
        dhcp::Packet request;
        if (!dhcp::parse(QByteArray(buf, int(n)), &request))
            continue;
        if (request.messageType() == dhcp::Discover) {
            logSome(QStringLiteral("discover"),
                    QStringLiteral("dhcp: the car (%1%2%3) asks for an address")
                        .arg(request.mac(),
                             request.hostName().isEmpty() ? QString() : QStringLiteral(", \"%1\"").arg(request.hostName()),
                             request.vendorClass().isEmpty() ? QString() : QStringLiteral(", %1").arg(request.vendorClass())));
        } else if (request.messageType() == dhcp::Decline) {
            logSome(QStringLiteral("decline"), QStringLiteral("dhcp: the car found its address in use and declined it"));
        }
        dhcp::Reply reply;
        if (!m_dhcpServer->handle(request, &reply))
            continue;
        quint32 destination = reply.destination;
        if (reply.needsNeighbour && !addNeighbour(m_dhcp, m_interface, destination, request.chaddr))
            destination = 0xffffffffu;
        sockaddr_in to;
        memset(&to, 0, sizeof(to));
        to.sin_family = AF_INET;
        to.sin_port = htons(68);
        to.sin_addr.s_addr = htonl(destination);
        if (::sendto(m_dhcp, reply.datagram.constData(), size_t(reply.datagram.size()), 0,
                     reinterpret_cast<sockaddr *>(&to), sizeof(to)) < 0) {
            logSome(QStringLiteral("send"), QStringLiteral("dhcp: sending the answer failed: %1").arg(errnoText()));
            continue;
        }
        if (reply.type == dhcp::Ack && reply.yiaddr) {
            logSome(QStringLiteral("ack"), QStringLiteral("dhcp: the car has address %1").arg(dhcp::addressText(reply.yiaddr)));
            emit carAddress(dhcp::addressText(reply.yiaddr));
        } else if (reply.type == dhcp::Nak) {
            logSome(QStringLiteral("nak"), QStringLiteral("dhcp: refused an address from another network the car asked for"));
        }
    }
}

void MirrorLinkGadgetWorker::handleSetup(const unsigned char *setup)
{
    // usb_ctrlrequest, little endian: bRequestType, bRequest, wValue, wIndex, wLength.
    const unsigned char type = setup[0], request = setup[1];
    const quint16 value = quint16(setup[2] | (setup[3] << 8));
    const quint16 index = quint16(setup[4] | (setup[5] << 8));
    char nothing[1];
    if (type == kCommandRequestType && request == kCommandRequest) {
        // No data stage: reading zero bytes completes the status stage (ACK).
        if (::read(m_ep0, nothing, 0) < 0) {
            logSome(QStringLiteral("ack-failed"),
                    QStringLiteral("usb: answering the MirrorLink USB command failed: %1").arg(errnoText()));
            return;
        }
        ++m_commands;
        const QString version = mirrorLinkUsbCommandVersion(value);
        logSome(QStringLiteral("command"),
                QStringLiteral("usb: the car sent the MirrorLink USB command (MirrorLink %1, host vendor 0x%2)")
                    .arg(version).arg(index, 4, 16, QLatin1Char('0')));
        emit usbCommand(version);
        return;
    }
    // Anything else is not ours: the opposite-direction operation stalls it.
    if (type & 0x80)
        (void)::read(m_ep0, nothing, 0);
    else
        (void)::write(m_ep0, nothing, 0);
    logSome(QStringLiteral("stall%1-%2").arg(type).arg(request),
            QStringLiteral("usb: refused a control request the phone does not know (type 0x%1, request 0x%2)")
                .arg(type, 2, 16, QLatin1Char('0')).arg(request, 2, 16, QLatin1Char('0')));
}

void MirrorLinkGadgetWorker::handleEp0()
{
    // 12-byte records: an 8-byte setup packet, the event type, 3 pad bytes.
    unsigned char buf[12 * 8];
    const ssize_t n = ::read(m_ep0, buf, sizeof(buf));
    if (n < 0) {
        if (errno != EINTR && errno != EAGAIN)
            logSome(QStringLiteral("ep0"), QStringLiteral("usb: reading FunctionFS events failed: %1").arg(errnoText()));
        return;
    }
    for (ssize_t off = 0; off + 12 <= n; off += 12) {
        if (buf[off + 8] == FfsSetup)
            handleSetup(buf + off);
    }
}

void MirrorLinkGadgetWorker::serve()
{
    QString lastState;
    QElapsedTimer hostSeen;      // the host started enumerating
    bool configured = false;
    // Since when no USB host talks to the phone (bootMs()); -1 while one does,
    // once the silence is reported, and in the test mode without a gadget.
    qint64 noHostSince = m_udc.isEmpty() ? -1 : bootMs();
    QElapsedTimer kernelRefill;
    kernelRefill.start();
    int kernelBudget = kKernelBurst;
    QElapsedTimer tick;
    tick.start();
    while (!m_stop.load()) {
        struct pollfd fds[2];
        int count = 0;
        fds[count].fd = m_dhcp;
        fds[count++].events = POLLIN;
        const int ep0Index = m_ep0 >= 0 ? count : -1;
        if (m_ep0 >= 0) {
            fds[count].fd = m_ep0;
            fds[count++].events = POLLIN;
        }
        if (::poll(fds, nfds_t(count), 200) > 0) {
            if (fds[0].revents & POLLIN)
                handleDhcp();
            if (ep0Index >= 0 && (fds[ep0Index].revents & POLLIN))
                handleEp0();
        }
        if (tick.elapsed() < 250)
            continue;
        tick.restart();

        // What the kernel says about the port, before what came of it.
        if (m_kernel) {
            const int refill = int(kernelRefill.elapsed() / 2000);
            if (refill > 0) {
                kernelBudget = qMin(kKernelBurst, kernelBudget + refill);
                kernelRefill.restart();
            }
            m_kernel->allow(kernelBudget);
            const int before = m_kernelLines;
            logKernel();
            kernelBudget = qMax(0, kernelBudget - (m_kernelLines - before));
        }

        // What the car does on the bus, for field logs.
        const QString state = udcState(m_udc);
        if (!state.isEmpty() && state != lastState) {
            logSome(QStringLiteral("state") + state, QStringLiteral("usb: bus state %1").arg(state));
            emit busState(state);
            if (hostTalking(state)) {
                noHostSince = -1;
                m_hostAfter = true;
            } else if (state != QLatin1String("suspended") && noHostSince < 0) {
                noHostSince = bootMs(); // the host left: the cable was pulled, or the car switched off
            }
            lastState = state;
            if (state == QLatin1String("configured")) {
                configured = true;
            } else if (state == QLatin1String("not attached")) {
                hostSeen.invalidate();
                configured = false;
            } else if (state == QLatin1String("default") || state == QLatin1String("addressed")) {
                if (!hostSeen.isValid())
                    hostSeen.start();
            }
        }
        // Reported once each time the port goes silent.
        if (noHostSince >= 0 && bootMs() - noHostSince > kNoHostMs) {
            const qint64 forMs = bootMs() - noHostSince;
            noHostSince = -1;
            reportNoHost(forMs);
        }
        // A host that enumerates but never configures the phone may dislike
        // the extra vendor interface: go on with the network alone.
        if (m_commandFunction && !configured && hostSeen.isValid() && hostSeen.elapsed() > kConfigureTimeoutMs) {
            emit log(QStringLiteral("usb: the car did not configure the phone within %1 s; dropping the MirrorLink "
                                    "command interface and offering the network alone")
                         .arg(kConfigureTimeoutMs / 1000));
            closeNetwork();
            QString error;
            if (!buildGadget(false, &error) || !bringUpNetwork(&error)) {
                emit failed(QStringLiteral("usb: rebuilding the gadget without the command interface: %1").arg(error));
                return;
            }
            emit ready(m_interface, dhcp::addressText(m_address));
            hostSeen.invalidate();
            lastState.clear();
        }
    }
    if (m_kernel && m_kernel->dropped() > 0)
        emit log(QStringLiteral("usb: kernel: %1 more USB lines not shown").arg(m_kernel->dropped()));
}

void MirrorLinkGadgetWorker::restore()
{
    if (m_gadget.isEmpty())
        return;
    emit log(QStringLiteral("usb: restoring gadget"));
    closeNetwork();
    // A UDC stuck in the kernel would only queue the unbind behind it; still
    // put the rest back so that normal USB returns once it recovers.
    if (m_built && !m_udcStuck)
        setUdc(QString(), "restore");
    QThread::msleep(150);
    removeOwnFunctions();
    const QString cfgDir = m_gadget + QStringLiteral("/configs/") + m_config;
    for (const auto &h : m_hidden) {
        if (::symlink(h.second.constData(), (cfgDir + QLatin1Char('/') + h.first).toLocal8Bit().constData()) != 0
                && errno != EEXIST)
            emit log(QStringLiteral("usb: could not put back %1: %2").arg(h.first, errnoText()));
    }
    m_hidden.clear();
    m_built = false;
    if (m_usbModedStopped) {
        // usb-moded rebuilds its own charging / MTP mode.
        runCmd(QStringLiteral("systemctl"), { QStringLiteral("restart"), QStringLiteral("usb-moded") });
        m_usbModedStopped = false;
        emit log(QStringLiteral("usb: restarted usb-moded"));
    } else if (m_wasBound && !m_udcStuck) {
        setUdc(m_udc, "restore");
    }
    noteWork();
}

void MirrorLinkGadgetWorker::run()
{
    if (!m_options.interface.isEmpty()) {
        // Test mode: an existing interface, no gadget.
        QString error;
        if (!bringUpNetwork(&error)) {
            closeNetwork();
            emit failed(QStringLiteral("MirrorLink network on %1: %2").arg(m_options.interface, error));
            return;
        }
        emit ready(m_interface, dhcp::addressText(m_address));
        serve();
        closeNetwork();
        QString ignored;
        configureInterface(m_interface, 0, 0, &ignored); // take the address off again
        return;
    }
    // Android Auto's accessory gadget rebuilds the same configfs gadget: one at a time.
    if (!claim("MirrorLink")) {
        emit failed(QStringLiteral("the phone's USB is in use for %1; stop that first").arg(claimedBy()));
        return;
    }
    struct Release { ~Release() { release(); } } releaseClaim;

    m_gadget = findGadget();
    if (m_gadget.isEmpty()) {
        emit failed(QStringLiteral("no configfs USB gadget (/sys/kernel/config/usb_gadget)"));
        return;
    }
    m_config = firstConfig(m_gadget);
    m_udc = firstUdc();
    if (m_config.isEmpty() || m_udc.isEmpty()) {
        m_gadget.clear();
        emit failed(QStringLiteral("gadget has no config or no UDC"));
        return;
    }
    emit log(QStringLiteral("usb: gadget=%1 config=%2 udc=%3").arg(QFileInfo(m_gadget).fileName(), m_config, m_udc));
    logBefore();
    m_kernel.reset(new KernelUsbLog);
    m_kernel->open();
    noteWork();
    runCmd(QStringLiteral("modprobe"), { QStringLiteral("libcomposite") });
    if (serviceActive(QStringLiteral("usb-moded"))) {
        runCmd(QStringLiteral("systemctl"), { QStringLiteral("stop"), QStringLiteral("usb-moded") });
        m_usbModedStopped = true;
        emit log(QStringLiteral("usb: stopped usb-moded"));
        QThread::msleep(300);
    }
    m_wasBound = !readTrim(m_gadget + QStringLiteral("/UDC")).isEmpty();

    QString error;
    if (!buildGadget(m_options.answerUsbCommand, &error) || !bringUpNetwork(&error)) {
        m_kernel->allow(kKernelBurst); // what the kernel made of the attempt
        logKernel();
        if (!m_stop.load())
            emit failed(m_udcStuck ? QStringLiteral("the phone's USB controller is stuck: unplug the cable and plug it back in")
                                   : QStringLiteral("usb: MirrorLink network: %1").arg(error));
        restore();
        return;
    }
    emit ready(m_interface, dhcp::addressText(m_address));
    serve();
    restore();
}

// --------------------------------------------------------------- gadget

MirrorLinkGadget::MirrorLinkGadget(QObject *parent)
    : QObject(parent)
{
    // Everything also goes to the journal: the D-Bus Log signal only reaches
    // the app while it is listening.
    connect(this, &MirrorLinkGadget::log, this, [](const QString &l) { qInfo().noquote() << l; });
    connect(this, &MirrorLinkGadget::failed, this, [](const QString &r) { qWarning().noquote() << "usb: failed:" << r; });
    // After the event loop starts, so that it never blocks D-Bus registration.
    QTimer::singleShot(0, this, [this] { recoverLeftover(); });
}

MirrorLinkGadget::~MirrorLinkGadget()
{
    stop();
}

// A helper that was restarted in the middle of a MirrorLink session left the
// phone as a network adapter: take the functions out and give the gadget back.
void MirrorLinkGadget::recoverLeftover()
{
    if (m_worker)
        return;
    const QString gadget = findGadget();
    if (gadget.isEmpty())
        return;
    const QString functions = gadget + QStringLiteral("/functions/");
    QStringList left;
    for (const QString &type : { QStringLiteral("ncm"), QStringLiteral("ecm"), QStringLiteral("rndis"), QStringLiteral("ffs") }) {
        if (QFileInfo::exists(functions + type + QLatin1Char('.') + QLatin1String(kInstance)))
            left << type + QLatin1Char('.') + QLatin1String(kInstance);
    }
    if (left.isEmpty())
        return;
    emit log(QStringLiteral("usb: recovering normal USB from a leftover MirrorLink gadget (%1)").arg(left.join(QStringLiteral(", "))));
    const bool bound = !readTrim(gadget + QStringLiteral("/UDC")).isEmpty();
    qint64 took = 0;
    noteWork();
    if (bound && writeUdc(gadget, QString(), 5000, &took) != UdcResult::Ok)
        return;
    QThread::msleep(150);
    for (const QString &name : left) {
        for (const QString &c : QDir(gadget + QStringLiteral("/configs")).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            ::unlink((gadget + QStringLiteral("/configs/") + c + QLatin1Char('/') + name).toLocal8Bit().constData());
        if (name.startsWith(QLatin1String("ffs.")))
            ::umount2(kFfsDir, MNT_DETACH);
        ::rmdir((functions + name).toLocal8Bit().constData());
    }
    // usb-moded rebuilds its own mode; without it, bind what is there again.
    const QString unit = QStringLiteral("usb-moded");
    if (serviceEnabled(unit) || serviceActive(unit))
        runCmd(QStringLiteral("systemctl"), { QStringLiteral("restart"), unit });
    else if (bound)
        writeUdc(gadget, firstUdc(), 5000, &took);
    noteWork();
}

void MirrorLinkGadget::start()
{
    if (m_worker && m_worker->isRunning())
        return;
    bool oldStuck = udcStuck();
    for (const QPointer<MirrorLinkGadgetWorker> &w : m_abandoned) {
        if (w && w->isRunning())
            oldStuck = true;
    }
    if (oldStuck) {
        emit log(QStringLiteral("usb: a previous USB switch is still stuck in the kernel; not starting"));
        emit failed(QStringLiteral("the phone's USB is stuck from the previous attempt: unplug the cable "
                                   "and plug it back in (reboot the phone if that does not help)"));
        return;
    }
    if (m_worker) {
        m_worker->deleteLater();
        m_worker = nullptr;
    }
    m_worker = new MirrorLinkGadgetWorker(m_options, this);
    connect(m_worker, &MirrorLinkGadgetWorker::log, this, &MirrorLinkGadget::log);
    connect(m_worker, &MirrorLinkGadgetWorker::ready, this, &MirrorLinkGadget::ready);
    connect(m_worker, &MirrorLinkGadgetWorker::carAddress, this, &MirrorLinkGadget::carAddress);
    connect(m_worker, &MirrorLinkGadgetWorker::usbCommand, this, &MirrorLinkGadget::usbCommand);
    connect(m_worker, &MirrorLinkGadgetWorker::busState, this, &MirrorLinkGadget::busState);
    connect(m_worker, &MirrorLinkGadgetWorker::noUsbHost, this, &MirrorLinkGadget::noUsbHost);
    connect(m_worker, &MirrorLinkGadgetWorker::failed, this, &MirrorLinkGadget::failed);
    m_worker->start();
}

void MirrorLinkGadget::stop()
{
    if (!m_worker)
        return;
    m_worker->requestStop();
    if (!m_worker->wait(8000)) {
        // Deleting a running QThread aborts the whole helper. Let it finish on
        // its own: it restores the gadget once its blocked call returns. Its
        // late signals must not be taken for a new attempt's, so only its log
        // stays connected.
        MirrorLinkGadgetWorker *w = m_worker;
        m_worker = nullptr;
        emit log(QStringLiteral("usb: the MirrorLink USB worker did not stop within 8 s (blocked in the kernel); "
                                "leaving it to finish and clean up on its own"));
        disconnect(w, nullptr, this, nullptr);
        connect(w, &MirrorLinkGadgetWorker::log, this, [this](const QString &l) {
            emit log(QStringLiteral("(previous attempt) ") + l);
        });
        connect(w, &QThread::finished, w, &QObject::deleteLater);
        w->setParent(nullptr);
        m_abandoned << w;
        return;
    }
    m_worker->deleteLater();
    m_worker = nullptr;
}

// --------------------------------------------------------------- D-Bus

MirrorLinkGadgetAdaptor::MirrorLinkGadgetAdaptor(MirrorLinkGadget *gadget, const QDBusConnection &bus)
    : QDBusAbstractAdaptor(gadget)
    , m_gadget(gadget)
    , m_bus(bus)
    , m_client(newClientWatch(bus, this))
{
    connect(m_client, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &name) {
        unwatchClient(m_client);
        if (!m_gadget->running())
            return;
        emit m_gadget->log(QStringLiteral("usb: the application that started MirrorLink (%1) is gone without "
                                          "stopping it; giving the phone its normal USB back").arg(name));
        m_gadget->stop();
    });
    connect(m_gadget, &MirrorLinkGadget::busState, this, &MirrorLinkGadgetAdaptor::BusState);
    connect(m_gadget, &MirrorLinkGadget::noUsbHost, this, &MirrorLinkGadgetAdaptor::NoUsbHost);
    connect(m_gadget, &MirrorLinkGadget::ready, this, &MirrorLinkGadgetAdaptor::Ready);
    connect(m_gadget, &MirrorLinkGadget::carAddress, this, &MirrorLinkGadgetAdaptor::CarAddress);
    connect(m_gadget, &MirrorLinkGadget::usbCommand, this, &MirrorLinkGadgetAdaptor::UsbCommand);
    connect(m_gadget, &MirrorLinkGadget::failed, this, &MirrorLinkGadgetAdaptor::Failed);
    connect(m_gadget, &MirrorLinkGadget::log, this, &MirrorLinkGadgetAdaptor::Log);
}

void MirrorLinkGadgetAdaptor::Start(const QDBusMessage &message)
{
    if (!callerAllowed(m_bus, message))
        return;
    // The running session stays with the client that started it: following a
    // second one instead ended the session when that one left.
    if (m_gadget->running() && watchesOther(m_client, message)) {
        emit m_gadget->log(QStringLiteral("usb: %1 asked for a MirrorLink session, but one is already running for another "
                                 "application").arg(message.service()));
        refuse(m_bus, message, QStringLiteral("the phone's USB is in use by another application"));
        return;
    }
    if (!watchClient(m_client, message)) {
        emit m_gadget->log(QStringLiteral("usb: not starting MirrorLink: the application that asked for it (%1) "
                                          "has left already").arg(message.service()));
        return;
    }
    m_gadget->start();
}

void MirrorLinkGadgetAdaptor::Stop(const QDBusMessage &message)
{
    if (!callerAllowed(m_bus, message))
        return;
    unwatchClient(m_client);
    m_gadget->stop();
}

} // namespace carfish
