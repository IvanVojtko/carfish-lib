#pragma once

#include <QByteArray>
#include <QImage>
#include <QPoint>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVector>

// The VNC (RFB 3.8) wire format as MirrorLink uses it, and the MirrorLink
// extension messages on top of it (ETSI TS 103 544-2). Pure functions of
// bytes, usable on their own; MirrorLinkSession drives them. Everything on the
// wire is big-endian except pixel data, whose byte order the client chooses.
// See docs/mirrorlink.md.
namespace carfish {
namespace mirrorlink {

// ----------------------------------------------------------------- pixels

// RFB PIXEL_FORMAT. A MirrorLink client picks ARGB 888 or RGB 565 (the two a
// server must offer); other true-colour formats are converted too.
struct PixelFormat {
    quint8 bitsPerPixel = 32;
    quint8 depth = 24;
    bool bigEndian = false;
    bool trueColour = true;
    quint16 redMax = 255;
    quint16 greenMax = 255;
    quint16 blueMax = 255;
    quint8 redShift = 16;
    quint8 greenShift = 8;
    quint8 blueShift = 0;

    static PixelFormat argb888();
    static PixelFormat rgb565();
    // The 16 bytes of a PIXEL_FORMAT (ServerInit, SetPixelFormat).
    static bool parse(const QByteArray &wire, PixelFormat *out);
    QByteArray serialize() const;

    bool isArgb888() const;
    bool isRgb565() const;
    // True colour with 8, 16 or 32 bits per pixel: what encodeRaw() can write.
    bool supported() const;
    int bytesPerPixel() const { return bitsPerPixel / 8; }
    QString describe() const;
    // The QImage format that reaches the wire with the least work.
    QImage::Format imageFormat() const;
};
bool operator==(const PixelFormat &a, const PixelFormat &b);
inline bool operator!=(const PixelFormat &a, const PixelFormat &b) { return !(a == b); }

// The pixels of image inside rect, row by row, in format (RFB Raw encoding).
// rect must lie inside the image. Empty when the format is not supported.
QByteArray encodeRaw(const QImage &image, const QRect &rect, const PixelFormat &format);

// --------------------------------------------------------------- messages

enum ClientMessage : quint8 {
    SetPixelFormat = 0,
    SetEncodings = 2,
    FramebufferUpdateRequest = 3,
    KeyEvent = 4,
    PointerEvent = 5,
    ClientCutText = 6,
    MirrorLinkMessage = 128, // both directions
};

enum Encoding : qint32 {
    EncodingRaw = 0,
    EncodingDesktopSize = -223,
    EncodingMirrorLink = -523,          // "I speak the extension messages"
    EncodingContextInformation = -524,
    EncodingRunLength = -525,           // optional, not implemented
};
QString encodingName(qint32 encoding);

enum Extension : quint8 {
    ByeBye = 0,
    ServerDisplayConfiguration = 1,
    ClientDisplayConfiguration = 2,
    ServerEventConfiguration = 3,
    ClientEventConfiguration = 4,
    EventMapping = 5,
    EventMappingRequest = 6,
    DeviceStatus = 11,
    DeviceStatusRequest = 12,
    ContentAttestationResponse = 13,
    ContentAttestationRequest = 14,
    FramebufferBlockingNotification = 16,
    AudioBlockingNotification = 18,
    TouchEvent = 20,
};
QString extensionName(int type);

// U8 128, U8 type, U16 length, payload.
QByteArray extensionMessage(quint8 type, const QByteArray &payload = QByteArray());

// Pixel format support bits of the display configuration messages.
constexpr quint32 kPixelArgb888 = 1u << 0;
constexpr quint32 kPixelRgb565 = 1u << 16;

// Sent at once when the client's SetEncodings lists EncodingMirrorLink. No
// server-side scaling or rotation is offered; ARGB 888 and RGB 565 are.
QByteArray serverDisplayConfiguration(int majorVersion, int minorVersion);

struct ClientDisplay {
    int majorVersion = 1;
    int minorVersion = 0;
    quint16 framebufferConfiguration = 0;
    QSize pixels;          // the area the head unit gives the phone's picture
    QSize millimetres;     // its physical size; null = the reference 133 x 80 mm
    int distanceMm = 0;    // viewer distance; 0 = unknown (900 mm assumed)
    quint32 pixelFormats = 0;
    quint32 resizeFactors = 0;
};
ClientDisplay parseClientDisplayConfiguration(const QByteArray &payload);

// Knob keys: four knobs of eight bits each (shift x, shift y, diagonals, push,
// pull, rotate x, rotate y, rotate z). A server must pass on knob 0's shift x /
// y, push and rotate z.
constexpr quint32 kKnob0Required = (1u << 0) | (1u << 1) | (1u << 3) | (1u << 7);

// Server- and ClientEventConfiguration share one layout.
struct EventConfiguration {
    QString keyboardLanguage = QStringLiteral("en"); // ISO 639-1
    QString keyboardCountry = QStringLiteral("US");  // ISO 3166-1 alpha-2
    QString uiLanguage = QStringLiteral("en");
    QString uiCountry = QStringLiteral("US");
    quint32 knobKeys = 0;        // see kKnob0Required
    quint32 deviceKeys = 0;      // bit n = key symbol 0x300002nn
    quint32 multimediaKeys = 0;  // bit n = key symbol 0x300004nn
    int functionKeys = 0;
    bool eventMapping = false;   // a server sets it, a client must not
    bool pointerEvents = false;
    bool touchEvents = false;
    quint8 buttonMask = 0;
    int touchPoints = 1;         // simultaneous touches (wire value + 1)
    quint8 pressureMask = 0;

    QByteArray serialize() const;                     // the 28 payload bytes
    static EventConfiguration parse(const QByteArray &payload);
    QString describe() const;
};
// What a phone side built on this library handles: knob 0, the device and
// multimedia keys keyAction() maps, pointer events with button 1 and,
// with touchPoints > 1, touch events.
EventConfiguration serverEventConfiguration(int touchPoints = 1);

// The two-bit feature values of DeviceStatus / DeviceStatusRequest.
enum FeatureState { FeatureUnknown = 0, FeatureReserved = 1, FeatureDisabled = 2, FeatureEnabled = 3 };

struct DeviceStatusBits {
    int keyLock = FeatureUnknown;
    int deviceLock = FeatureUnknown;
    int screenSaver = FeatureUnknown;
    int nightMode = FeatureUnknown;
    int voiceInput = FeatureUnknown;
    int micInput = FeatureUnknown;
    int driverDistraction = FeatureUnknown; // enabled = the car is in its restricted driving mode
    int rotation = 4;      // "100": 0 degrees
    int orientation = 2;   // "10": landscape

    static DeviceStatusBits fromWire(quint32 value);
    quint32 toWire() const;
};

// Why the head unit hides the phone's picture.
struct FramebufferBlocking {
    QRect rect;
    quint32 appId = 0;
    quint16 reasons = 0;

    // Bits 0..5 all mean "the application may not be shown now" (certification,
    // e.g. an uncertified application while driving); older head units set any
    // of them.
    bool notAllowed() const { return (reasons & 0x003f) != 0; }
    // The head unit moved the phone's picture to the background.
    bool notVisible() const { return (reasons & 0x0300) != 0; }
    QStringList reasonTexts() const;
};
FramebufferBlocking parseFramebufferBlocking(const QByteArray &payload);

// Answer to an EventMappingRequest (MirrorLink 1.0 - 1.2 head units): the key
// symbol the client asked about and what the server takes it for (the same
// symbol when it is handled, 0 when it is not).
QByteArray eventMapping(quint32 clientKey, quint32 serverKey);

struct TouchPoint {
    QPoint pos;
    int id = 0;
    int pressure = 0; // 0 = released
};
QVector<TouchPoint> parseTouchEvent(const QByteArray &payload);

// Application categories and trust levels (TS 103 544-9 Annex A) used in the
// application list and in the context information.
constexpr quint32 kCategoryUnknown = 0x00000000;
constexpr quint32 kCategoryHomeScreen = 0x00010001;
constexpr quint32 kCategoryNavigation = 0x00050000;
constexpr quint32 kCategoryMedia = 0x00030000;
constexpr quint32 kCategoryPhone = 0x00020000;
constexpr quint32 kCategoryServer = 0xF0000001;
constexpr quint32 kCategoryClient = 0xF0000002;
constexpr quint32 kCategorySwitchToNativeUi = 0xF000FFFF;
constexpr quint16 kTrustUnknown = 0x0000;
constexpr quint16 kTrustUser = 0x0040;
constexpr quint16 kTrustSelfRegistered = 0x0060;
constexpr quint16 kTrustRegistered = 0x0080;
constexpr quint16 kTrustCertified = 0x00A0; // needs a CCC application certificate

// What the picture shows, sent as the first rectangle of a FramebufferUpdate.
struct ContextInformation {
    quint32 appId = 0;
    quint16 trustLevel = kTrustRegistered;
    quint32 appCategory = kCategoryHomeScreen;
    quint32 contentCategory = 0;
};
bool operator==(const ContextInformation &a, const ContextInformation &b);
inline bool operator!=(const ContextInformation &a, const ContextInformation &b) { return !(a == b); }
// The whole rectangle: 12-byte rectangle header (encoding -524) + 20 bytes.
QByteArray contextInformationRectangle(const QRect &rect, const ContextInformation &context);

// Rectangle header of a FramebufferUpdate: x, y, width, height, encoding.
QByteArray rectangleHeader(const QRect &rect, qint32 encoding);
// FramebufferUpdate header: type 0, padding, number of rectangles.
QByteArray framebufferUpdateHeader(int rectangles);

// ------------------------------------------------------------------- keys

// MirrorLink key symbols (TS 103 544-2 Annex B); everything else is X11.
constexpr quint32 kKeyKnobBase = 0x30000000;    // + knob * 16 + event
constexpr quint32 kKeyDeviceBase = 0x30000200;
constexpr quint32 kKeyFunctionBase = 0x30000300;
constexpr quint32 kKeyMultimediaBase = 0x30000400;

struct KeyAction {
    enum Kind { None, Navigation, Media, Phone, Text };
    Kind kind = None;
    // Navigation: back, forward, home, menu, search, apps, up, down, left, right,
    //   select, rotary-cw, rotary-ccw, zoom-in, zoom-out
    // Media: play, pause, stop, next, prev, ff, rew, mute, unmute
    // Phone: answer, reject
    // Text: the character typed, "\b" for backspace, "\n" for return
    QString action;
};
// Maps a key symbol of a VNC KeyEvent to what the head unit's user meant.
KeyAction keyAction(quint32 keysym);

} // namespace mirrorlink
} // namespace carfish
