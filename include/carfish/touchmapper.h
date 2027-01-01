#pragma once

#include <QList>
#include <QPointF>
#include <QRect>
#include <QSize>
#include <QtGlobal>

namespace carfish {

// Turns a head unit's touch reports into video-frame pixels.
//
// The head unit shows only the visible part of the frame (the frame minus its
// margins) and reports touches in some source resolution covering that part.
// Which resolution it is, per axis (after F-Auto's TouchMapper, plus the
// frame-sized panel case):
//   * no declared panel (0 or negative) -> the visible area (Hyundai GEN5);
//   * a declared panel larger than the visible area on BOTH axes and of the
//     same shape (+-1%) -> the head unit really reports visible-area pixels,
//     map 1:1 (Ford SYNC 4: 1200x1244 panel, visible 1042x1080);
//   * a declared panel exactly the frame size, on an axis where the frame has
//     a margin -> the head unit copied its video config into the panel and
//     reports visible-area pixels (SmartScreen Tcar: 1280x720 panel and frame,
//     245 px height margin, touches stop at y 475). A touch past the visible
//     area proves otherwise, and the axis grows to the panel;
//   * a declared panel exactly the frame size of ANOTHER video config the head
//     unit offers, and not of the visible area's shape (more than 10% off) ->
//     the same copy, from a config that is not the one in use (Jeep Uconnect 5,
//     Marelli IVI2020: an 800x480 panel, its smallest config, on a 1920x1080
//     frame of which 1920x640 shows; touches come up to x 1525 and y 595).
//     Visible-area pixels again, and a larger panel is grown to as above;
//   * otherwise the declared panel, scaled onto the visible area (smaller or
//     larger than the visible area alike).
// A declared panel that is the frame turned on its side is read as the frame:
// the head unit swapped width and height (Suzuki with a Bosch unit: a 480x800
// panel on an 800x480 frame, touches up to x 790 and y 466).
// A coordinate past the declared panel proves the panel too small, and that
// axis falls back to the visible area. The result is clamped to the visible
// area, so a stray report never lands in a margin.
//
// For a head unit these rules get wrong, the user can force the source
// instead (Source): then nothing is guessed and no touch changes it.
class TouchMapper
{
public:
    enum Source {
        Auto,        // the rules above
        VisibleArea, // visible-area pixels, 1:1 from the visible area's corner
        Panel,       // the declared panel, scaled onto the visible area
        Frame,       // video-frame pixels: no scaling, no offset
    };

    TouchMapper() = default;
    // otherFrames: the frame sizes of the head unit's video configs (the one
    // in use may be among them, it is skipped).
    TouchMapper(const QSize &panel, const QSize &frame, const QRect &visible, Source forced = Auto,
                const QList<QSize> &otherFrames = QList<QSize>())
        : m_visible(visible.isValid() ? visible : QRect(QPoint(), frame))
        , m_declX(upright(panel, frame).width())
        , m_declY(upright(panel, frame).height())
        , m_forced(forced != Auto)
        , m_frame(forced == Frame)
    {
        const int visW = visibleWidth();
        const int visH = visibleHeight();
        if (forced == VisibleArea || forced == Frame || (forced == Panel && (m_declX <= 0 || m_declY <= 0))) {
            m_srcX = visW;
            m_srcY = visH;
            return;
        }
        if (forced == Panel) {
            m_srcX = m_declX;
            m_srcY = m_declY;
            return;
        }
        const bool visiblePixels = m_declX > visW && m_declY > visH
                && aspectClose(m_declX, m_declY, visW, visH);
        m_srcX = source(m_declX, visW, frame.width(), visiblePixels, &m_growX);
        m_srcY = source(m_declY, visH, frame.height(), visiblePixels, &m_growY);
        if (!visiblePixels && upright(panel, frame) != frame && otherFrames.contains(panel)
                && !aspectClose(m_declX, m_declY, visW, visH, 0.10)) {
            m_srcX = visW;
            m_srcY = visH;
            m_growX = m_declX > visW;
            m_growY = m_declY > visH;
        }
    }

    bool isNull() const { return m_srcX <= 0 || m_srcY <= 0; }
    int sourceWidth() const { return m_srcX; }
    int sourceHeight() const { return m_srcY; }

    // Learns from one reported coordinate (every pointer of a report, before
    // mapping any). True when the source resolution changed.
    bool observe(qint64 x, qint64 y)
    {
        if (m_forced)
            return false;
        const int srcX = m_srcX, srcY = m_srcY;
        if (m_growX && x > visibleWidth()) {
            m_growX = false;
            m_srcX = m_declX;
        }
        if (m_growY && y > visibleHeight()) {
            m_growY = false;
            m_srcY = m_declY;
        }
        if (m_declX > 0 && m_srcX == m_declX && x > m_declX)
            m_srcX = visibleWidth();
        if (m_declY > 0 && m_srcY == m_declY && y > m_declY)
            m_srcY = visibleHeight();
        return m_srcX != srcX || m_srcY != srcY;
    }

    // A reported coordinate in video-frame pixels.
    QPointF map(qint64 x, qint64 y) const
    {
        const qreal l = m_visible.x(), t = m_visible.y();
        const qreal w = visibleWidth(), h = visibleHeight();
        if (m_frame)
            return QPointF(qBound(l, qreal(x), l + w), qBound(t, qreal(y), t + h));
        return QPointF(qBound(l, x * w / qMax(1, m_srcX) + l, l + w),
                       qBound(t, y * h / qMax(1, m_srcY) + t, t + h));
    }

private:
    int visibleWidth() const { return qMax(1, m_visible.width()); }
    int visibleHeight() const { return qMax(1, m_visible.height()); }

    static QSize upright(const QSize &panel, const QSize &frame)
    {
        return panel.transposed() == frame ? frame : panel;
    }

    static int source(int decl, int vis, int frame, bool visiblePixels, bool *grow)
    {
        *grow = false;
        if (decl <= 0 || visiblePixels)
            return vis;
        if (decl == frame && frame > vis) {
            *grow = true;
            return vis;
        }
        return decl;
    }

    // Two rectangles share an aspect ratio, within ~1% unless told otherwise.
    static bool aspectClose(int aw, int ah, int bw, int bh, qreal within = 0.01)
    {
        if (ah <= 0 || bh <= 0)
            return false;
        const qreal a = qreal(aw) / ah;
        const qreal b = qreal(bw) / bh;
        return qAbs(a - b) <= within * b;
    }

    QRect m_visible;
    int m_declX = 0;
    int m_declY = 0;
    int m_srcX = 0;
    int m_srcY = 0;
    bool m_growX = false;
    bool m_growY = false;
    bool m_forced = false;
    bool m_frame = false;
};

} // namespace carfish
