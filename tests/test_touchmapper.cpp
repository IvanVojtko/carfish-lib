// TouchMapper (include/carfish/touchmapper.h) against the head units we have
// logs from, and every case of F-Auto's TouchMapperTest. Raw values are real
// touches from the connection logs where there is one.

#include "carfish/touchmapper.h"

#include <QtTest>

using carfish::TouchMapper;

class TestTouchMapper : public QObject
{
    Q_OBJECT

    // Built the way Session does: the frame, and the visible area the
    // width/height margins leave (split like layoutFrame()).
    static TouchMapper mapper(int panelW, int panelH, int frameW, int frameH, int marginX, int marginY,
                              TouchMapper::Source forced = TouchMapper::Auto)
    {
        const QRect visible(marginX / 2, (marginY + 1) / 2, frameW - marginX, frameH - marginY);
        return TouchMapper(QSize(panelW, panelH), QSize(frameW, frameH), visible, forced);
    }

    static void at(const TouchMapper &m, int x, int y, qreal fx, qreal fy)
    {
        const QPointF p = m.map(x, y);
        QVERIFY2(qAbs(p.x() - fx) < 0.01 && qAbs(p.y() - fy) < 0.01,
                 qPrintable(QStringLiteral("(%1,%2) -> (%3,%4), expected (%5,%6)")
                                .arg(x).arg(y).arg(p.x()).arg(p.y()).arg(fx).arg(fy)));
    }

private slots:
    // Hyundai GEN5 (F-Auto #89): no panel declared, touches in visible pixels.
    void zeroPanelUsesTheVisibleArea()
    {
        const TouchMapper m = mapper(0, 0, 1920, 1080, 0, 360);
        QCOMPARE(m.sourceWidth(), 1920);
        QCOMPARE(m.sourceHeight(), 720);
        at(m, 721, 363, 721, 543);
        at(m, 0, 0, 0, 180);
        at(m, 0, 719, 0, 899);
    }

    void declaredPanelScalesOntoTheVisibleArea()
    {
        const TouchMapper m = mapper(1280, 480, 1920, 1080, 0, 360);
        at(m, 640, 240, 960, 540);
    }

    void axesFallBackIndependently()
    {
        const TouchMapper noWidth = mapper(-1, 480, 1920, 1080, 0, 360);
        at(noWidth, 721, 240, 721, 540);
        const TouchMapper noHeight = mapper(1280, 0, 1920, 1080, 0, 360);
        at(noHeight, 640, 363, 960, 543);
    }

    void zeroPanelWithBothMargins()
    {
        const TouchMapper m = mapper(0, 0, 1280, 720, 256, 120);
        at(m, 0, 0, 128, 60);
        at(m, 512, 300, 640, 360);
    }

    // Ford SYNC 4 (Mach-E): a 1200x1244 panel, visible 1042x1080, reports
    // visible pixels. Scaling by the panel put every tap ~13% short.
    void fordReportsVisiblePixels()
    {
        TouchMapper m = mapper(1200, 1244, 1920, 1080, 878, 0);
        QCOMPARE(m.sourceWidth(), 1042);
        QCOMPARE(m.sourceHeight(), 1080);
        at(m, 0, 0, 439, 0);
        at(m, 1023, 1062, 1462, 1062);
        QVERIFY(!m.observe(787, 791)); // a real tap from the log changes nothing
        at(m, 787, 791, 1226, 791);
    }

    // A larger panel of a different shape is a real panel: scaled down.
    void largerPanelOfAnotherShapeIsScaled()
    {
        const TouchMapper m = mapper(2000, 2000, 1920, 1080, 878, 0);
        QCOMPARE(m.sourceWidth(), 2000);
        at(m, 1000, 1000, 960, 540);
    }

    // A coordinate past the declared panel proves it too small.
    void tooSmallPanelFallsBackToTheVisibleArea()
    {
        TouchMapper m = mapper(100, 100, 1000, 1000, 0, 0);
        QCOMPARE(m.sourceWidth(), 100);
        QVERIFY(m.observe(500, 50));
        QCOMPARE(m.sourceWidth(), 1000);
        QCOMPARE(m.sourceHeight(), 100);
        at(m, 500, 50, 500, 500);
    }

    void outputStaysInTheVisibleArea()
    {
        TouchMapper m = mapper(1000, 1000, 1000, 1000, 0, 0);
        at(m, 1200, 0, 1000, 0);
        const TouchMapper margins = mapper(0, 0, 1280, 720, 0, 245);
        at(margins, 0, 5000, 0, 598); // never into the bottom margin
    }

    // SmartScreen Tcar: a 1280x720 panel copied from a 1280x720 frame with a
    // 245 px height margin. Its touches stop at y 471: visible pixels.
    void tcarFrameSizedPanelReportsVisiblePixels()
    {
        TouchMapper m = mapper(1280, 720, 1280, 720, 0, 245);
        QCOMPARE(m.sourceWidth(), 1280);
        QCOMPARE(m.sourceHeight(), 475);
        QVERIFY(!m.observe(236, 471));
        at(m, 236, 471, 236, 594); // was 433: 160 px above the finger
        at(m, 53, 40, 53, 163);
        at(m, 729, 397, 729, 520);
    }

    // The same head unit's 800x480 mode (margin 183).
    void tcarSmallMode()
    {
        const TouchMapper m = mapper(800, 480, 800, 480, 0, 183);
        QCOMPARE(m.sourceHeight(), 297);
        at(m, 400, 296, 400, 388);
    }

    // A frame-sized panel that does cover the whole frame: the first touch
    // past the visible area switches the axis to the panel for good.
    void frameSizedPanelGrowsWhenATouchProvesIt()
    {
        TouchMapper m = mapper(1280, 720, 1280, 720, 80, 0);
        QCOMPARE(m.sourceWidth(), 1200);
        at(m, 60, 309, 100, 309); // Peugeot NAC log
        QVERIFY(m.observe(1250, 300));
        QCOMPARE(m.sourceWidth(), 1280);
        at(m, 1280, 300, 1240, 300);
        at(m, 640, 300, 640, 300);
        QVERIFY(!m.observe(10, 10));
        QCOMPARE(m.sourceWidth(), 1280);
    }

    // No margins: a frame-sized panel is simply 1:1.
    void frameSizedPanelWithoutMargins()
    {
        const TouchMapper m = mapper(800, 480, 800, 480, 0, 0);
        QCOMPARE(m.sourceWidth(), 800);
        QCOMPARE(m.sourceHeight(), 480);
        at(m, 799, 479, 799, 479);
    }

    // A panel smaller than the frame but not frame-sized (a 1024x600 screen
    // that declares its own pixels for an 800x480 stream) is scaled up.
    void smallerRealPanelIsScaledUp()
    {
        const TouchMapper m = mapper(1024, 600, 800, 480, 0, 0);
        at(m, 1024, 600, 800, 480);
        at(m, 512, 300, 400, 240);
    }

    // Huge uint32 values (a C head unit's -1) neither crash nor escape.
    void garbageCoordinatesAreClamped()
    {
        TouchMapper m = mapper(1280, 720, 1280, 720, 0, 245);
        m.observe(4294967295LL, 4294967295LL);
        const QPointF p = m.map(4294967295LL, 4294967295LL);
        QVERIFY(p.x() <= 1280 && p.y() <= 598 && p.y() >= 123);
    }

    // The user's choice (Settings > Car screen) replaces the rules, and no
    // touch changes it.
    void forcedVisibleArea()
    {
        TouchMapper m = mapper(1280, 480, 1920, 1080, 0, 360, TouchMapper::VisibleArea);
        at(m, 640, 240, 640, 420);
        QVERIFY(!m.observe(5000, 5000));
        at(m, 640, 240, 640, 420);
    }

    // Jeep Uconnect 5 (Marelli IVI2020, user log 2026-12-27): the panel is
    // the smallest of its three video configs, 800x480, while 1920x1080 is in
    // use with a 440 px height margin. Touches are visible-area pixels; scaled
    // by the panel, the first taps of the drive landed 56 px right and 74 px
    // low, and worse further out.
    void panelCopiedFromAnotherVideoConfig()
    {
        const QList<QSize> frames{QSize(1920, 1080), QSize(1280, 720), QSize(800, 480)};
        const QRect visible(0, 220, 1920, 640);
        TouchMapper m(QSize(800, 480), QSize(1920, 1080), visible, TouchMapper::Auto, frames);
        QCOMPARE(m.sourceWidth(), 1920);
        QCOMPARE(m.sourceHeight(), 640);
        at(m, 40, 223, 40, 443);
        at(m, 1208, 439, 1208, 659);
        at(m, 1525, 554, 1525, 774);
        QVERIFY(!m.observe(1525, 554)); // nothing left to learn from the far taps
        QVERIFY(!m.observe(54, 595));
        QCOMPARE(m.sourceWidth(), 1920);
        QCOMPARE(m.sourceHeight(), 640);

        // The same car on its 800x480 config: the frame-sized panel rule.
        TouchMapper small(QSize(800, 480), QSize(800, 480), QRect(0, 80, 800, 320), TouchMapper::Auto, frames);
        QCOMPARE(small.sourceWidth(), 800);
        QCOMPARE(small.sourceHeight(), 320);
    }

    // A panel that is a real digitizer of the screen's own shape stays the
    // source, even when the head unit also offers a video config of its size.
    void panelOfTheScreensShapeStaysThePanel()
    {
        const QList<QSize> frames{QSize(1280, 720), QSize(800, 480)};
        // 800x480 screen showing 1200x720 of a 1280x720 frame: both 5:3.
        const TouchMapper m(QSize(800, 480), QSize(1280, 720), QRect(40, 0, 1200, 720), TouchMapper::Auto, frames);
        QCOMPARE(m.sourceWidth(), 800);
        QCOMPARE(m.sourceHeight(), 480);
        at(m, 400, 240, 640, 360);
        // No margins: 5:3 against 16:9 is within the 10%.
        const TouchMapper full(QSize(800, 480), QSize(1280, 720), QRect(0, 0, 1280, 720), TouchMapper::Auto, frames);
        QCOMPARE(full.sourceWidth(), 800);
        QCOMPARE(full.sourceHeight(), 480);
    }

    // A larger other config's panel: visible-area pixels until a touch lands
    // past the visible area.
    void largerPanelFromAnotherConfigGrows()
    {
        const QList<QSize> frames{QSize(1920, 1080), QSize(1280, 720)};
        TouchMapper m(QSize(1920, 1080), QSize(1280, 720), QRect(0, 147, 1280, 426), TouchMapper::Auto, frames);
        QCOMPARE(m.sourceWidth(), 1280);
        QCOMPARE(m.sourceHeight(), 426);
        QVERIFY(m.observe(1500, 300));
        QCOMPARE(m.sourceWidth(), 1920);
        QCOMPARE(m.sourceHeight(), 426);
    }

    // Without the list of configs nothing changes: the declared panel.
    void otherConfigsUnknown()
    {
        const TouchMapper m = mapper(800, 480, 1920, 1080, 0, 440);
        QCOMPARE(m.sourceWidth(), 800);
        QCOMPARE(m.sourceHeight(), 480);
    }

    // Suzuki, Bosch head unit (protocol 1.2): an 800x480 frame without margins
    // and a panel declared as 480x800. Touches are in the frame's pixels.
    void panelTurnedOnItsSide()
    {
        TouchMapper m = mapper(480, 800, 800, 480, 0, 0);
        QCOMPARE(m.sourceWidth(), 800);
        QCOMPARE(m.sourceHeight(), 480);
        at(m, 430, 166, 430, 166);
        at(m, 784, 457, 784, 457);
        QVERIFY(!m.observe(790, 466));
        at(m, 30, 466, 30, 466);
        // The user's "touch panel" setting means the same panel.
        const TouchMapper forced = mapper(480, 800, 800, 480, 0, 0, TouchMapper::Panel);
        at(forced, 784, 457, 784, 457);
        // A portrait screen that says so is left alone.
        const TouchMapper portrait = mapper(480, 800, 1080, 1920, 0, 0);
        QCOMPARE(portrait.sourceWidth(), 480);
        QCOMPARE(portrait.sourceHeight(), 800);
    }

    void forcedPanel()
    {
        TouchMapper m = mapper(1280, 720, 1280, 720, 0, 245, TouchMapper::Panel);
        QCOMPARE(m.sourceHeight(), 720);
        at(m, 236, 471, 236, 433.73);
        QVERIFY(!m.observe(100, 700));
        QCOMPARE(m.sourceHeight(), 720);
        const TouchMapper none = mapper(0, 0, 1920, 1080, 0, 360, TouchMapper::Panel);
        at(none, 721, 363, 721, 543); // no panel to scale: the visible area
    }

    void forcedFrame()
    {
        const TouchMapper m = mapper(1280, 720, 1280, 720, 0, 245, TouchMapper::Frame);
        at(m, 236, 300, 236, 300);
        at(m, 10, 10, 10, 123);   // the top margin is not the UI's
        at(m, 10, 700, 10, 598);
    }

    void nullUntilBuilt()
    {
        QVERIFY(TouchMapper().isNull());
        QVERIFY(!mapper(0, 0, 800, 480, 0, 0).isNull());
    }
};

QTEST_GUILESS_MAIN(TestTouchMapper)
#include "test_touchmapper.moc"
