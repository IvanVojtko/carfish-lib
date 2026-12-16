#include "carfish/mirrorlinkvnc.h"

#include <QSysInfo>
#include <QtEndian>

#include <cstring>

namespace carfish {
namespace mirrorlink {

// ---------------------------------------------------------------- helpers

static void put8(QByteArray &b, quint8 v) { b.append(char(v)); }
static void put16(QByteArray &b, quint16 v)
{
    b.append(char(v >> 8));
    b.append(char(v & 0xff));
}
static void put32(QByteArray &b, quint32 v)
{
    put16(b, quint16(v >> 16));
    put16(b, quint16(v & 0xffff));
}
static quint16 get16(const QByteArray &b, int off)
{
    return qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(b.constData()) + off);
}
static quint32 get32(const QByteArray &b, int off)
{
    return qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(b.constData()) + off);
}
// Messages of a later MirrorLink version may be longer and older clients send
// shorter ones: missing bytes read as zero, extra ones are ignored.
static QByteArray padded(const QByteArray &payload, int size)
{
    QByteArray p = payload.left(size);
    if (p.size() < size)
        p.append(QByteArray(size - p.size(), '\0'));
    return p;
}

// ----------------------------------------------------------------- pixels

PixelFormat PixelFormat::argb888()
{
    return PixelFormat();
}

PixelFormat PixelFormat::rgb565()
{
    PixelFormat f;
    f.bitsPerPixel = 16;
    f.depth = 16;
    f.redMax = 31;
    f.greenMax = 63;
    f.blueMax = 31;
    f.redShift = 11;
    f.greenShift = 5;
    f.blueShift = 0;
    return f;
}

bool PixelFormat::parse(const QByteArray &wire, PixelFormat *out)
{
    if (wire.size() < 16)
        return false;
    out->bitsPerPixel = quint8(wire[0]);
    out->depth = quint8(wire[1]);
    out->bigEndian = wire[2] != 0;
    out->trueColour = wire[3] != 0;
    out->redMax = get16(wire, 4);
    out->greenMax = get16(wire, 6);
    out->blueMax = get16(wire, 8);
    out->redShift = quint8(wire[10]);
    out->greenShift = quint8(wire[11]);
    out->blueShift = quint8(wire[12]);
    return true;
}

QByteArray PixelFormat::serialize() const
{
    QByteArray b;
    b.reserve(16);
    put8(b, bitsPerPixel);
    put8(b, depth);
    put8(b, bigEndian ? 1 : 0);
    put8(b, trueColour ? 1 : 0);
    put16(b, redMax);
    put16(b, greenMax);
    put16(b, blueMax);
    put8(b, redShift);
    put8(b, greenShift);
    put8(b, blueShift);
    b.append(QByteArray(3, '\0'));
    return b;
}

bool PixelFormat::isArgb888() const
{
    return trueColour && bitsPerPixel == 32 && redMax == 255 && greenMax == 255 && blueMax == 255
        && redShift == 16 && greenShift == 8 && blueShift == 0;
}

bool PixelFormat::isRgb565() const
{
    return trueColour && bitsPerPixel == 16 && redMax == 31 && greenMax == 63 && blueMax == 31
        && redShift == 11 && greenShift == 5 && blueShift == 0;
}

bool PixelFormat::supported() const
{
    if (!trueColour || (bitsPerPixel != 8 && bitsPerPixel != 16 && bitsPerPixel != 32))
        return false;
    if (redMax == 0 || greenMax == 0 || blueMax == 0)
        return false;
    return redShift < bitsPerPixel && greenShift < bitsPerPixel && blueShift < bitsPerPixel;
}

QString PixelFormat::describe() const
{
    if (isArgb888())
        return QStringLiteral("ARGB 888 (%1 endian)").arg(bigEndian ? QStringLiteral("big") : QStringLiteral("little"));
    if (isRgb565())
        return QStringLiteral("RGB 565 (%1 endian)").arg(bigEndian ? QStringLiteral("big") : QStringLiteral("little"));
    return QStringLiteral("%1 bpp depth %2 %3 max %4/%5/%6 shift %7/%8/%9%10")
        .arg(bitsPerPixel).arg(depth)
        .arg(bigEndian ? QStringLiteral("big-endian") : QStringLiteral("little-endian"))
        .arg(redMax).arg(greenMax).arg(blueMax).arg(redShift).arg(greenShift).arg(blueShift)
        .arg(trueColour ? QString() : QStringLiteral(" colour map"));
}

QImage::Format PixelFormat::imageFormat() const
{
    return isRgb565() ? QImage::Format_RGB16 : QImage::Format_RGB32;
}

bool operator==(const PixelFormat &a, const PixelFormat &b)
{
    return a.bitsPerPixel == b.bitsPerPixel && a.depth == b.depth && a.bigEndian == b.bigEndian
        && a.trueColour == b.trueColour && a.redMax == b.redMax && a.greenMax == b.greenMax
        && a.blueMax == b.blueMax && a.redShift == b.redShift && a.greenShift == b.greenShift
        && a.blueShift == b.blueShift;
}

static inline quint32 pixelValue(const PixelFormat &f, QRgb c)
{
    return (quint32(qRed(c)) * f.redMax / 255) << f.redShift
         | (quint32(qGreen(c)) * f.greenMax / 255) << f.greenShift
         | (quint32(qBlue(c)) * f.blueMax / 255) << f.blueShift;
}

static inline QRgb fromRgb16(quint16 v)
{
    const int r = (v >> 11) & 0x1f, g = (v >> 5) & 0x3f, b = v & 0x1f;
    return qRgb((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2));
}

static inline char *store(char *d, quint32 v, int bytes, bool bigEndian)
{
    if (bytes == 1) {
        *d++ = char(v);
    } else if (bytes == 2) {
        if (bigEndian)
            qToBigEndian(quint16(v), reinterpret_cast<uchar *>(d));
        else
            qToLittleEndian(quint16(v), reinterpret_cast<uchar *>(d));
        d += 2;
    } else {
        if (bigEndian)
            qToBigEndian(v, reinterpret_cast<uchar *>(d));
        else
            qToLittleEndian(v, reinterpret_cast<uchar *>(d));
        d += 4;
    }
    return d;
}

QByteArray encodeRaw(const QImage &image, const QRect &rect, const PixelFormat &format)
{
    if (!format.supported() || image.isNull() || rect.isEmpty() || !image.rect().contains(rect))
        return QByteArray();

    // Read 16-bit and 32-bit images in place; anything else goes through RGB32.
    QImage src = image;
    QRect r = rect;
    const QImage::Format sf = src.format();
    const bool src16 = sf == QImage::Format_RGB16;
    const bool src32 = sf == QImage::Format_RGB32 || sf == QImage::Format_ARGB32
        || sf == QImage::Format_ARGB32_Premultiplied;
    if (!src16 && !src32) {
        src = image.copy(rect).convertToFormat(QImage::Format_RGB32);
        r = src.rect();
    }
    const bool from16 = src.format() == QImage::Format_RGB16;

    const int w = r.width(), h = r.height(), bytes = format.bytesPerPixel();
    QByteArray out(w * h * bytes, Qt::Uninitialized);
    char *d = out.data();
    const bool hostOrder = format.bigEndian == (QSysInfo::ByteOrder == QSysInfo::BigEndian);

    for (int y = 0; y < h; ++y) {
        const uchar *line = src.constScanLine(r.y() + y);
        if (from16) {
            const quint16 *s = reinterpret_cast<const quint16 *>(line) + r.x();
            if (format.isRgb565() && hostOrder) {
                memcpy(d, s, size_t(w) * 2);
                d += w * 2;
            } else if (format.isRgb565()) {
                for (int x = 0; x < w; ++x)
                    d = store(d, s[x], 2, format.bigEndian);
            } else if (format.isArgb888()) {
                for (int x = 0; x < w; ++x)
                    d = store(d, fromRgb16(s[x]) & 0x00ffffff, 4, format.bigEndian);
            } else {
                for (int x = 0; x < w; ++x)
                    d = store(d, pixelValue(format, fromRgb16(s[x])), bytes, format.bigEndian);
            }
        } else {
            const QRgb *s = reinterpret_cast<const QRgb *>(line) + r.x();
            if (format.isArgb888()) {
                // The unused top byte "should be zero".
                for (int x = 0; x < w; ++x)
                    d = store(d, s[x] & 0x00ffffff, 4, format.bigEndian);
            } else if (format.isRgb565()) {
                for (int x = 0; x < w; ++x) {
                    const QRgb c = s[x];
                    const quint32 v = ((c >> 8) & 0xf800) | ((c >> 5) & 0x07e0) | ((c >> 3) & 0x001f);
                    d = store(d, v, 2, format.bigEndian);
                }
            } else {
                for (int x = 0; x < w; ++x)
                    d = store(d, pixelValue(format, s[x]), bytes, format.bigEndian);
            }
        }
    }
    return out;
}

// --------------------------------------------------------------- messages

QString encodingName(qint32 encoding)
{
    switch (encoding) {
    case 0: return QStringLiteral("Raw");
    case 1: return QStringLiteral("CopyRect");
    case 2: return QStringLiteral("RRE");
    case 5: return QStringLiteral("Hextile");
    case 16: return QStringLiteral("ZRLE");
    case -223: return QStringLiteral("DesktopSize");
    case -239: return QStringLiteral("Cursor");
    case -523: return QStringLiteral("MirrorLink");
    case -524: return QStringLiteral("ContextInformation");
    case -525: return QStringLiteral("RunLength");
    case -526: return QStringLiteral("Transform");
    case -527: return QStringLiteral("HSML");
    case 0x48323634: return QStringLiteral("H.264");
    default: return QString::number(encoding);
    }
}

QString extensionName(int type)
{
    switch (type) {
    case 0: return QStringLiteral("ByeBye");
    case 1: return QStringLiteral("ServerDisplayConfiguration");
    case 2: return QStringLiteral("ClientDisplayConfiguration");
    case 3: return QStringLiteral("ServerEventConfiguration");
    case 4: return QStringLiteral("ClientEventConfiguration");
    case 5: return QStringLiteral("EventMapping");
    case 6: return QStringLiteral("EventMappingRequest");
    case 7: return QStringLiteral("KeyEventListing");
    case 8: return QStringLiteral("KeyEventListingRequest");
    case 9: return QStringLiteral("VirtualKeyboardTrigger");
    case 10: return QStringLiteral("VirtualKeyboardTriggerRequest");
    case 11: return QStringLiteral("DeviceStatus");
    case 12: return QStringLiteral("DeviceStatusRequest");
    case 13: return QStringLiteral("ContentAttestationResponse");
    case 14: return QStringLiteral("ContentAttestationRequest");
    case 16: return QStringLiteral("FramebufferBlockingNotification");
    case 18: return QStringLiteral("AudioBlockingNotification");
    case 20: return QStringLiteral("TouchEvent");
    case 21: return QStringLiteral("FramebufferAlternativeText");
    case 22: return QStringLiteral("FramebufferAlternativeTextRequest");
    default: return QStringLiteral("extension %1").arg(type);
    }
}

QByteArray extensionMessage(quint8 type, const QByteArray &payload)
{
    QByteArray b;
    b.reserve(4 + payload.size());
    put8(b, MirrorLinkMessage);
    put8(b, type);
    put16(b, quint16(payload.size()));
    b.append(payload);
    return b;
}

QByteArray serverDisplayConfiguration(int majorVersion, int minorVersion)
{
    QByteArray p;
    put8(p, quint8(majorVersion));
    put8(p, quint8(minorVersion));
    put16(p, 0);  // no server-side orientation switch, rotation or scaling
    put16(p, 1);  // relative pixel width (deprecated: 1)
    put16(p, 1);  // relative pixel height
    put32(p, kPixelArgb888 | kPixelRgb565);
    return extensionMessage(ServerDisplayConfiguration, p);
}

ClientDisplay parseClientDisplayConfiguration(const QByteArray &payload)
{
    const QByteArray p = padded(payload, 22);
    ClientDisplay c;
    c.majorVersion = quint8(p[0]);
    c.minorVersion = quint8(p[1]);
    c.framebufferConfiguration = get16(p, 2);
    c.pixels = QSize(get16(p, 4), get16(p, 6));
    c.millimetres = QSize(get16(p, 8), get16(p, 10));
    c.distanceMm = get16(p, 12);
    c.pixelFormats = get32(p, 14);
    c.resizeFactors = get32(p, 18);
    return c;
}

static quint16 code(const QString &s)
{
    const QByteArray a = s.toLatin1().left(2).leftJustified(2, '\0');
    return quint16((quint8(a[0]) << 8) | quint8(a[1]));
}

static QString codeText(quint16 v)
{
    QString s;
    if (v >> 8)
        s += QLatin1Char(char(v >> 8));
    if (v & 0xff)
        s += QLatin1Char(char(v & 0xff));
    return s;
}

QByteArray EventConfiguration::serialize() const
{
    QByteArray p;
    put16(p, code(keyboardLanguage));
    put16(p, code(keyboardCountry));
    put16(p, code(uiLanguage));
    put16(p, code(uiCountry));
    put32(p, knobKeys);
    put32(p, deviceKeys);
    put32(p, multimediaKeys);
    put32(p, (eventMapping ? 1u << 3 : 0u) | (quint32(functionKeys & 0xff) << 8));
    quint32 pointer = 0;
    if (pointerEvents)
        pointer |= 1u | (quint32(buttonMask) << 8);
    if (touchEvents)
        pointer |= 2u | (quint32(qBound(1, touchPoints, 256) - 1) << 16) | (quint32(pressureMask) << 24);
    put32(p, pointer);
    return p;
}

EventConfiguration EventConfiguration::parse(const QByteArray &payload)
{
    const QByteArray p = padded(payload, 28);
    EventConfiguration c;
    c.keyboardLanguage = codeText(get16(p, 0));
    c.keyboardCountry = codeText(get16(p, 2));
    c.uiLanguage = codeText(get16(p, 4));
    c.uiCountry = codeText(get16(p, 6));
    c.knobKeys = get32(p, 8);
    c.deviceKeys = get32(p, 12);
    c.multimediaKeys = get32(p, 16);
    const quint32 key = get32(p, 20);
    c.eventMapping = (key & (1u << 3)) != 0;
    c.functionKeys = int((key >> 8) & 0xff);
    const quint32 pointer = get32(p, 24);
    c.pointerEvents = (pointer & 1u) != 0;
    c.touchEvents = (pointer & 2u) != 0;
    c.buttonMask = quint8((pointer >> 8) & 0xff);
    c.touchPoints = int((pointer >> 16) & 0xff) + 1;
    c.pressureMask = quint8(pointer >> 24);
    return c;
}

QString EventConfiguration::describe() const
{
    return QStringLiteral("keyboard %1-%2, UI %3-%4, knob keys 0x%5, device keys 0x%6, multimedia keys 0x%7, "
                          "%8 function keys, pointer events %9, touch events %10")
        .arg(keyboardLanguage, keyboardCountry, uiLanguage, uiCountry)
        .arg(knobKeys, 8, 16, QLatin1Char('0')).arg(deviceKeys, 8, 16, QLatin1Char('0'))
        .arg(multimediaKeys, 8, 16, QLatin1Char('0')).arg(functionKeys)
        .arg(pointerEvents ? QStringLiteral("yes") : QStringLiteral("no"))
        .arg(touchEvents ? QStringLiteral("yes (%1 points)").arg(touchPoints) : QStringLiteral("no"));
}

EventConfiguration serverEventConfiguration(int touchPoints)
{
    EventConfiguration c;
    c.knobKeys = kKnob0Required;
    // Device keys keyAction() maps: phone call / end, application list, ok,
    // delete, zoom in / out, forward, backward, home, search, menu.
    for (int bit : { 0x00, 0x01, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f })
        c.deviceKeys |= 1u << bit;
    // Play, pause, stop, forward, rewind, next, previous, mute, unmute.
    c.multimediaKeys = 0x1ff;
    c.eventMapping = true;
    c.pointerEvents = true;
    c.buttonMask = 0x01;
    if (touchPoints > 1) {
        c.touchEvents = true;
        c.touchPoints = touchPoints;
        c.pressureMask = 0xff;
    }
    return c;
}

DeviceStatusBits DeviceStatusBits::fromWire(quint32 v)
{
    DeviceStatusBits s;
    s.keyLock = int(v & 3);
    s.deviceLock = int((v >> 2) & 3);
    s.screenSaver = int((v >> 4) & 3);
    s.nightMode = int((v >> 6) & 3);
    s.voiceInput = int((v >> 8) & 3);
    s.micInput = int((v >> 10) & 3);
    s.driverDistraction = int((v >> 16) & 3);
    s.rotation = int((v >> 24) & 7);
    s.orientation = int((v >> 27) & 3);
    return s;
}

quint32 DeviceStatusBits::toWire() const
{
    return quint32(keyLock & 3) | quint32(deviceLock & 3) << 2 | quint32(screenSaver & 3) << 4
         | quint32(nightMode & 3) << 6 | quint32(voiceInput & 3) << 8 | quint32(micInput & 3) << 10
         | quint32(driverDistraction & 3) << 16 | quint32(rotation & 7) << 24
         | quint32(orientation & 3) << 27;
}

FramebufferBlocking parseFramebufferBlocking(const QByteArray &payload)
{
    const QByteArray p = padded(payload, 14);
    FramebufferBlocking b;
    b.rect = QRect(get16(p, 0), get16(p, 2), get16(p, 4), get16(p, 6));
    b.appId = get32(p, 8);
    b.reasons = get16(p, 12);
    return b;
}

QByteArray eventMapping(quint32 clientKey, quint32 serverKey)
{
    QByteArray p;
    put32(p, clientKey);
    put32(p, serverKey);
    return extensionMessage(EventMapping, p);
}

QStringList FramebufferBlocking::reasonTexts() const
{
    static const struct { int bit; const char *text; } kReasons[] = {
        { 0, "content category not allowed" },
        { 1, "application category not allowed" },
        { 2, "content trust level not sufficient" },
        { 3, "application not certified for the current driving mode" },
        { 4, "content rules not followed" },
        { 5, "application ID not allowed" },
        { 8, "not in focus on the car's display" },
        { 9, "not visible on the car's display" },
        { 10, "portrait layout not supported" },
    };
    QStringList out;
    for (const auto &r : kReasons) {
        if (reasons & (1u << r.bit))
            out << QString::fromLatin1(r.text);
    }
    return out;
}

QVector<TouchPoint> parseTouchEvent(const QByteArray &payload)
{
    QVector<TouchPoint> out;
    if (payload.isEmpty())
        return out;
    const int count = quint8(payload[0]);
    for (int i = 0; i < count; ++i) {
        const int off = 1 + 6 * i;
        if (off + 6 > payload.size())
            break;
        TouchPoint t;
        t.pos = QPoint(get16(payload, off), get16(payload, off + 2));
        t.id = quint8(payload[off + 4]);
        t.pressure = quint8(payload[off + 5]);
        out << t;
    }
    return out;
}

bool operator==(const ContextInformation &a, const ContextInformation &b)
{
    return a.appId == b.appId && a.trustLevel == b.trustLevel && a.appCategory == b.appCategory
        && a.contentCategory == b.contentCategory;
}

QByteArray rectangleHeader(const QRect &rect, qint32 encoding)
{
    QByteArray b;
    b.reserve(12);
    put16(b, quint16(rect.x()));
    put16(b, quint16(rect.y()));
    put16(b, quint16(rect.width()));
    put16(b, quint16(rect.height()));
    put32(b, quint32(encoding));
    return b;
}

QByteArray framebufferUpdateHeader(int rectangles)
{
    QByteArray b;
    put8(b, 0);
    put8(b, 0);
    put16(b, quint16(rectangles));
    return b;
}

QByteArray contextInformationRectangle(const QRect &rect, const ContextInformation &context)
{
    QByteArray b = rectangleHeader(rect, EncodingContextInformation);
    put32(b, context.appId);
    put16(b, context.trustLevel); // application category trust level
    put16(b, context.trustLevel); // content category trust level: "shall be identical"
    put32(b, context.appCategory);
    put32(b, context.contentCategory);
    put32(b, 0);                  // content rules (deprecated)
    return b;
}

// ------------------------------------------------------------------- keys

static KeyAction action(KeyAction::Kind kind, const char *name)
{
    KeyAction a;
    a.kind = kind;
    a.action = QString::fromLatin1(name);
    return a;
}

static KeyAction text(const QString &s)
{
    KeyAction a;
    a.kind = KeyAction::Text;
    a.action = s;
    return a;
}

KeyAction keyAction(quint32 keysym)
{
    // Knob n, event m: 0x300000nm (four knobs; all are treated alike).
    if (keysym >= kKeyKnobBase && keysym < kKeyKnobBase + 0x40) {
        switch (keysym & 0x0f) {
        case 0x0: return action(KeyAction::Navigation, "right");
        case 0x1: return action(KeyAction::Navigation, "left");
        case 0x2: return action(KeyAction::Navigation, "up");
        case 0x5: return action(KeyAction::Navigation, "down");
        case 0x8: return action(KeyAction::Navigation, "select");
        case 0xe: return action(KeyAction::Navigation, "rotary-cw");
        case 0xf: return action(KeyAction::Navigation, "rotary-ccw");
        default: return KeyAction(); // diagonals, pull, x / y rotation
        }
    }
    if (keysym >= kKeyDeviceBase && keysym < kKeyDeviceBase + 0x100) {
        switch (keysym - kKeyDeviceBase) {
        case 0x00: return action(KeyAction::Phone, "answer");
        case 0x01: return action(KeyAction::Phone, "reject");
        case 0x05: return action(KeyAction::Navigation, "apps");
        case 0x06: return action(KeyAction::Navigation, "select");
        case 0x07: return text(QStringLiteral("\b"));
        case 0x08: return action(KeyAction::Navigation, "zoom-in");
        case 0x09: return action(KeyAction::Navigation, "zoom-out");
        case 0x0b: return action(KeyAction::Navigation, "forward");
        case 0x0c: return action(KeyAction::Navigation, "back");
        case 0x0d: return action(KeyAction::Navigation, "home");
        case 0x0e: return action(KeyAction::Navigation, "search");
        case 0x0f: return action(KeyAction::Navigation, "menu");
        default: return KeyAction();
        }
    }
    if (keysym >= kKeyMultimediaBase && keysym < kKeyMultimediaBase + 0x100) {
        switch (keysym - kKeyMultimediaBase) {
        case 0x00: return action(KeyAction::Media, "play");
        case 0x01: return action(KeyAction::Media, "pause");
        case 0x02: return action(KeyAction::Media, "stop");
        case 0x03: return action(KeyAction::Media, "ff");
        case 0x04: return action(KeyAction::Media, "rew");
        case 0x05: return action(KeyAction::Media, "next");
        case 0x06: return action(KeyAction::Media, "prev");
        case 0x07: return action(KeyAction::Media, "mute");
        case 0x08: return action(KeyAction::Media, "unmute");
        default: return KeyAction();
        }
    }
    // X11 key symbols: Latin-1 is its own code, Unicode is offset by 0x01000000.
    if ((keysym >= 0x20 && keysym <= 0x7e) || (keysym >= 0xa0 && keysym <= 0xff))
        return text(QString(QChar(ushort(keysym))));
    if (keysym >= 0x01000100 && keysym <= 0x0110ffff) {
        const uint ucs4 = keysym - 0x01000000;
        return text(QString::fromUcs4(&ucs4, 1));
    }
    switch (keysym) {
    case 0xff08: return text(QStringLiteral("\b"));           // BackSpace
    case 0xff0d: return text(QStringLiteral("\n"));           // Return
    case 0xff51: return action(KeyAction::Navigation, "left");
    case 0xff52: return action(KeyAction::Navigation, "up");
    case 0xff53: return action(KeyAction::Navigation, "right");
    case 0xff54: return action(KeyAction::Navigation, "down");
    default: return KeyAction();
    }
}

} // namespace mirrorlink
} // namespace carfish
