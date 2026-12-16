// The MirrorLink VNC wire format (mirrorlinkvnc.h): pixel formats and Raw
// encoding, the extension messages byte for byte, and the key mapping. The
// expected bytes follow the tables of ETSI TS 103 544-2.
#include <carfish/mirrorlinkvnc.h>

#include <QtTest>

using namespace carfish::mirrorlink;

class TestMirrorLinkVnc : public QObject
{
    Q_OBJECT
private slots:
    void pixelFormatRoundTrip()
    {
        const PixelFormat f = PixelFormat::rgb565();
        const QByteArray wire = f.serialize();
        QCOMPARE(wire.toHex(), QByteArray("1010000100" "1f" "003f" "001f" "0b0500" "000000"));
        PixelFormat back;
        QVERIFY(PixelFormat::parse(wire, &back));
        QVERIFY(back == f);
        QVERIFY(back.isRgb565());
        QVERIFY(!back.isArgb888());
        QCOMPARE(back.imageFormat(), QImage::Format_RGB16);

        // ARGB 888 as the specification's colour table has it.
        const PixelFormat a = PixelFormat::argb888();
        QCOMPARE(a.serialize().toHex(), QByteArray("20180001" "00ff00ff00ff" "100800" "000000"));
        QVERIFY(a.isArgb888());
        QCOMPARE(a.imageFormat(), QImage::Format_RGB32);
        QVERIFY(!PixelFormat::parse(QByteArray(15, '\0'), &back));
    }

    void unsupportedFormats()
    {
        PixelFormat f = PixelFormat::argb888();
        f.trueColour = false; // colour maps "shall not be used during a MirrorLink session"
        QVERIFY(!f.supported());
        f = PixelFormat::argb888();
        f.bitsPerPixel = 24;
        QVERIFY(!f.supported());
        f = PixelFormat::rgb565();
        f.redMax = 0;
        QVERIFY(!f.supported());
        QVERIFY(encodeRaw(QImage(2, 2, QImage::Format_RGB32), QRect(0, 0, 2, 2), f).isEmpty());
    }

    void rawRgb565()
    {
        QImage image(4, 2, QImage::Format_RGB32);
        image.fill(Qt::black);
        image.setPixel(1, 0, qRgb(255, 0, 0));
        image.setPixel(2, 0, qRgb(0, 255, 0));
        image.setPixel(3, 1, qRgb(0, 0, 255));

        // Little endian, as head units ask for it: low byte first.
        const QByteArray le = encodeRaw(image, image.rect(), PixelFormat::rgb565());
        QCOMPARE(le.toHex(), QByteArray("0000" "00f8" "e007" "0000" "0000" "0000" "0000" "1f00"));
        PixelFormat big = PixelFormat::rgb565();
        big.bigEndian = true;
        QCOMPARE(encodeRaw(image, image.rect(), big).toHex(),
                 QByteArray("0000" "f800" "07e0" "0000" "0000" "0000" "0000" "001f"));

        // The same picture kept as RGB16 goes out unchanged.
        const QImage rgb16 = image.convertToFormat(QImage::Format_RGB16);
        QCOMPARE(encodeRaw(rgb16, rgb16.rect(), PixelFormat::rgb565()), le);
        QCOMPARE(encodeRaw(rgb16, rgb16.rect(), big).toHex(),
                 QByteArray("0000" "f800" "07e0" "0000" "0000" "0000" "0000" "001f"));
    }

    void rawArgb888()
    {
        QImage image(2, 1, QImage::Format_ARGB32);
        image.setPixel(0, 0, qRgba(0x12, 0x34, 0x56, 0xff));
        image.setPixel(1, 0, qRgba(0xff, 0xff, 0xff, 0xff));
        // 32 bits per pixel, the unused top byte zero; little endian: B G R 0.
        QCOMPARE(encodeRaw(image, image.rect(), PixelFormat::argb888()).toHex(), QByteArray("56341200" "ffffff00"));
        PixelFormat big = PixelFormat::argb888();
        big.bigEndian = true;
        QCOMPARE(encodeRaw(image, image.rect(), big).toHex(), QByteArray("00123456" "00ffffff"));

        // From a 16-bit picture the colours are widened, white stays white.
        QImage rgb16(1, 1, QImage::Format_RGB16);
        rgb16.fill(Qt::white);
        QCOMPARE(encodeRaw(rgb16, rgb16.rect(), PixelFormat::argb888()).toHex(), QByteArray("ffffff00"));
    }

    void rawSubRectAndOtherFormats()
    {
        QImage image(4, 4, QImage::Format_RGB32);
        image.fill(Qt::black);
        image.setPixel(2, 1, qRgb(255, 255, 255));
        image.setPixel(3, 2, qRgb(255, 0, 0));
        const QByteArray part = encodeRaw(image, QRect(2, 1, 2, 2), PixelFormat::rgb565());
        QCOMPARE(part.toHex(), QByteArray("ffff" "0000" "0000" "00f8"));
        // Outside the picture: nothing.
        QVERIFY(encodeRaw(image, QRect(3, 3, 2, 2), PixelFormat::rgb565()).isEmpty());

        // An 8-bit true colour format (BGR 233) and a source format that needs converting.
        PixelFormat bgr233;
        bgr233.bitsPerPixel = 8;
        bgr233.depth = 8;
        bgr233.redMax = 7;
        bgr233.greenMax = 7;
        bgr233.blueMax = 3;
        bgr233.redShift = 0;
        bgr233.greenShift = 3;
        bgr233.blueShift = 6;
        QVERIFY(bgr233.supported());
        const QImage rgb888 = image.convertToFormat(QImage::Format_RGB888);
        QCOMPARE(encodeRaw(rgb888, QRect(2, 1, 2, 2), bgr233).toHex(), QByteArray("ff" "00" "00" "07"));
    }

    void extensionHeader()
    {
        QCOMPARE(extensionMessage(ByeBye).toHex(), QByteArray("80000000"));
        QCOMPARE(extensionMessage(DeviceStatus, QByteArray::fromHex("01020304")).toHex(), QByteArray("800b000401020304"));
        QCOMPARE(extensionName(16), QStringLiteral("FramebufferBlockingNotification"));
        QCOMPARE(encodingName(-523), QStringLiteral("MirrorLink"));
    }

    void serverDisplay()
    {
        // 12 bytes: version, no server-side scaling, pixel size 1:1, ARGB 888 + RGB 565.
        QCOMPARE(serverDisplayConfiguration(1, 1).toHex(),
                 QByteArray("8001000c" "0101" "0000" "0001" "0001" "00010001"));
    }

    void clientDisplay()
    {
        // 800 x 480, 155 x 93 mm, distance unknown, RGB 565 only.
        const QByteArray payload = QByteArray::fromHex("0101" "0000" "0320" "01e0" "009b" "005d" "0000" "00010000" "00000000");
        const ClientDisplay d = parseClientDisplayConfiguration(payload);
        QCOMPARE(d.majorVersion, 1);
        QCOMPARE(d.minorVersion, 1);
        QCOMPARE(d.pixels, QSize(800, 480));
        QCOMPARE(d.millimetres, QSize(155, 93));
        QCOMPARE(d.distanceMm, 0);
        QCOMPARE(d.pixelFormats, kPixelRgb565);
        // A shorter message from an older client reads as zeros, not garbage.
        QCOMPARE(parseClientDisplayConfiguration(payload.left(8)).pixels, QSize(800, 480));
        QCOMPARE(parseClientDisplayConfiguration(payload.left(8)).millimetres, QSize(0, 0));
    }

    void eventConfiguration()
    {
        const EventConfiguration server = serverEventConfiguration();
        const QByteArray wire = server.serialize();
        QCOMPARE(wire.size(), 28);
        // en-US twice, knob 0 shift x / y, push, rotate z; event mapping bit;
        // pointer events with button 1, no touch events.
        QCOMPARE(wire.left(12).toHex(), QByteArray("656e" "5553" "656e" "5553" "0000008b"));
        QCOMPARE(wire.mid(20).toHex(), QByteArray("00000008" "00000101"));
        QVERIFY(server.deviceKeys & (1u << 0x0c)); // Device_Backward: required
        QVERIFY(server.deviceKeys & (1u << 0x0d)); // Device_Home

        const EventConfiguration back = EventConfiguration::parse(wire);
        QCOMPARE(back.keyboardLanguage, QStringLiteral("en"));
        QCOMPARE(back.uiCountry, QStringLiteral("US"));
        QCOMPARE(back.knobKeys, kKnob0Required);
        QCOMPARE(back.deviceKeys, server.deviceKeys);
        QCOMPARE(back.multimediaKeys, server.multimediaKeys);
        QVERIFY(back.eventMapping);
        QVERIFY(back.pointerEvents);
        QVERIFY(!back.touchEvents);
        QCOMPARE(int(back.buttonMask), 1);

        // Three touch points: the wire carries "points minus one".
        const EventConfiguration touch = serverEventConfiguration(3);
        QCOMPARE(touch.serialize().right(4).toHex(), QByteArray("ff020103"));
        const EventConfiguration touchBack = EventConfiguration::parse(touch.serialize());
        QVERIFY(touchBack.touchEvents);
        QCOMPARE(touchBack.touchPoints, 3);
        QCOMPARE(int(touchBack.pressureMask), 0xff);

        // What a VW MIB2 says about itself: German, knob shifts, back key, pointer.
        const EventConfiguration car = EventConfiguration::parse(
            QByteArray::fromHex("6465" "4445" "6465" "4445" "0000008b" "00001000" "00000000" "00000000" "00000101"));
        QCOMPARE(car.keyboardLanguage, QStringLiteral("de"));
        QCOMPARE(car.keyboardCountry, QStringLiteral("DE"));
        QCOMPARE(car.deviceKeys, 1u << 0x0c);
        QVERIFY(car.pointerEvents && !car.touchEvents);
    }

    void deviceStatus()
    {
        DeviceStatusBits s;
        s.deviceLock = FeatureDisabled;
        s.driverDistraction = FeatureEnabled;
        // device lock [3:2] = 10, driver distraction [17:16] = 11,
        // rotation [26:24] = 100, orientation [28:27] = 10.
        QCOMPARE(s.toWire(), 0x14030008u);
        const DeviceStatusBits back = DeviceStatusBits::fromWire(0x14030008u);
        QCOMPARE(back.deviceLock, int(FeatureDisabled));
        QCOMPARE(back.driverDistraction, int(FeatureEnabled));
        QCOMPARE(back.nightMode, int(FeatureUnknown));
        QCOMPARE(back.rotation, 4);
        QCOMPARE(back.orientation, 2);
        // Night mode [7:6] enabled, driver distraction disabled (parked).
        const DeviceStatusBits wish = DeviceStatusBits::fromWire(0x000200c0u);
        QCOMPARE(wish.nightMode, int(FeatureEnabled));
        QCOMPARE(wish.driverDistraction, int(FeatureDisabled));
    }

    void blocking()
    {
        // The whole 800 x 480 picture of application 2, reason bit 5.
        const FramebufferBlocking b = parseFramebufferBlocking(QByteArray::fromHex("0000" "0000" "0320" "01e0" "00000002" "0020"));
        QCOMPARE(b.rect, QRect(0, 0, 800, 480));
        QCOMPARE(b.appId, 2u);
        QVERIFY(b.notAllowed());
        QVERIFY(!b.notVisible());
        QCOMPARE(b.reasonTexts().size(), 1);
        const FramebufferBlocking hidden = parseFramebufferBlocking(QByteArray::fromHex("000000000320" "01e0" "00000002" "0200"));
        QVERIFY(hidden.notVisible());
        QVERIFY(!hidden.notAllowed());
    }

    void touchEvent()
    {
        const QVector<TouchPoint> points = parseTouchEvent(QByteArray::fromHex("02" "0064" "00c8" "00" "ff" "012c" "0190" "01" "00"));
        QCOMPARE(points.size(), 2);
        QCOMPARE(points[0].pos, QPoint(100, 200));
        QCOMPARE(points[0].id, 0);
        QCOMPARE(points[0].pressure, 255);
        QCOMPARE(points[1].pos, QPoint(300, 400));
        QCOMPARE(points[1].id, 1);
        QCOMPARE(points[1].pressure, 0); // released
        // A count that promises more than the message holds.
        QCOMPARE(parseTouchEvent(QByteArray::fromHex("03" "0064" "00c8" "00" "ff")).size(), 1);
        QVERIFY(parseTouchEvent(QByteArray()).isEmpty());
    }

    void contextInformation()
    {
        ContextInformation c;
        c.appId = 2;
        c.trustLevel = kTrustRegistered;
        c.appCategory = kCategoryHomeScreen;
        // Rectangle header with encoding -524 (0xfffffdf4), then app id, the
        // trust level twice, application category, content category, rules 0.
        QCOMPARE(contextInformationRectangle(QRect(0, 0, 800, 480), c).toHex(),
                 QByteArray("0000" "0000" "0320" "01e0" "fffffdf4"
                            "00000002" "0080" "0080" "00010001" "00000000" "00000000"));
        ContextInformation other = c;
        QVERIFY(other == c);
        other.appCategory = kCategoryNavigation;
        QVERIFY(other != c);
    }

    void updateHeaders()
    {
        QCOMPARE(framebufferUpdateHeader(2).toHex(), QByteArray("00000002"));
        QCOMPARE(rectangleHeader(QRect(1, 2, 3, 4), EncodingRaw).toHex(), QByteArray("0001000200030004" "00000000"));
        QCOMPARE(rectangleHeader(QRect(0, 0, 800, 480), EncodingDesktopSize).right(4).toHex(), QByteArray("ffffff21"));
        QCOMPARE(eventMapping(0x3000020c, 0x3000020c).toHex(), QByteArray("80050008" "3000020c" "3000020c"));
    }

    void keys_data()
    {
        QTest::addColumn<quint32>("keysym");
        QTest::addColumn<int>("kind");
        QTest::addColumn<QString>("action");
        QTest::newRow("knob right") << 0x30000000u << int(KeyAction::Navigation) << "right";
        QTest::newRow("knob left") << 0x30000001u << int(KeyAction::Navigation) << "left";
        QTest::newRow("knob up") << 0x30000002u << int(KeyAction::Navigation) << "up";
        QTest::newRow("knob down") << 0x30000005u << int(KeyAction::Navigation) << "down";
        QTest::newRow("knob push") << 0x30000008u << int(KeyAction::Navigation) << "select";
        QTest::newRow("knob clockwise") << 0x3000000eu << int(KeyAction::Navigation) << "rotary-cw";
        QTest::newRow("knob anticlockwise") << 0x3000000fu << int(KeyAction::Navigation) << "rotary-ccw";
        QTest::newRow("second knob push") << 0x30000018u << int(KeyAction::Navigation) << "select";
        QTest::newRow("knob diagonal") << 0x30000003u << int(KeyAction::None) << "";
        QTest::newRow("back") << 0x3000020cu << int(KeyAction::Navigation) << "back";
        QTest::newRow("home") << 0x3000020du << int(KeyAction::Navigation) << "home";
        QTest::newRow("ok") << 0x30000206u << int(KeyAction::Navigation) << "select";
        QTest::newRow("call") << 0x30000200u << int(KeyAction::Phone) << "answer";
        QTest::newRow("end call") << 0x30000201u << int(KeyAction::Phone) << "reject";
        QTest::newRow("play") << 0x30000400u << int(KeyAction::Media) << "play";
        QTest::newRow("next") << 0x30000405u << int(KeyAction::Media) << "next";
        QTest::newRow("previous") << 0x30000406u << int(KeyAction::Media) << "prev";
        QTest::newRow("function key") << 0x30000300u << int(KeyAction::None) << "";
        QTest::newRow("letter") << 0x61u << int(KeyAction::Text) << "a";
        QTest::newRow("latin-1") << 0xe4u << int(KeyAction::Text) << QString::fromUtf8("\xc3\xa4");
        QTest::newRow("unicode") << 0x010003a3u << int(KeyAction::Text) << QString::fromUtf8("\xce\xa3");
        QTest::newRow("backspace") << 0xff08u << int(KeyAction::Text) << "\b";
        QTest::newRow("return") << 0xff0du << int(KeyAction::Text) << "\n";
        QTest::newRow("shift") << 0xffe1u << int(KeyAction::None) << "";
    }
    void keys()
    {
        QFETCH(quint32, keysym);
        QFETCH(int, kind);
        QFETCH(QString, action);
        const KeyAction a = keyAction(keysym);
        QCOMPARE(int(a.kind), kind);
        QCOMPARE(a.action, action);
    }

    // Everything the server says it handles is handled.
    void advertisedKeysAreMapped()
    {
        const EventConfiguration server = serverEventConfiguration();
        for (int bit = 0; bit < 32; ++bit) {
            if (server.deviceKeys & (1u << bit))
                QVERIFY2(keyAction(kKeyDeviceBase + quint32(bit)).kind != KeyAction::None, qPrintable(QString::number(bit)));
            if (server.multimediaKeys & (1u << bit))
                QVERIFY2(keyAction(kKeyMultimediaBase + quint32(bit)).kind != KeyAction::None, qPrintable(QString::number(bit)));
        }
    }
};

QTEST_GUILESS_MAIN(TestMirrorLinkVnc)
#include "test_mirrorlink_vnc.moc"
