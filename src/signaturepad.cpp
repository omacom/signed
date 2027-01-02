#include "signaturepad.h"

#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QQuickWindow>
#include <QTabletEvent>
#include <QTouchEvent>

#include <algorithm>
#include <cmath>

namespace {

constexpr qreal ThinnestLine = 1.2;
constexpr qreal ThickestLine = 5.5;
constexpr qreal PlainPressure = 0.4;   // a finger and the mouse have no useful pressure
constexpr qreal SmallestStep = 0.7;    // closer points are jitter
constexpr qreal EraserRadius = 10;
constexpr qreal ExportScale = 3;
constexpr int PenTimeout = 1000;       // how long after the pen a touch still counts as a palm
const QColor Ink(0x11, 0x11, 0x14);

qreal lineWidth(qreal pressure) {
    return ThinnestLine + (ThickestLine - ThinnestLine) * std::clamp(pressure, 0.0, 1.0);
}

void drawLine(QPainter *painter, const QPointF &from, const QPointF &to, qreal width) {
    painter->setPen(QPen(Ink, width, Qt::SolidLine, Qt::RoundCap));
    painter->drawLine(from, to);
}

void drawDot(QPainter *painter, const InkPoint &point) {
    const qreal radius = lineWidth(point.pressure) / 2;
    painter->setPen(Qt::NoPen);
    painter->setBrush(Ink);
    painter->drawEllipse(point.at, radius, radius);
}

// The piece of a stroke that its point at index completes: a curve between the
// midpoints on either side of the point before it, so the corners where the
// samples meet are round. The screen and the saved image both use it.
void drawPiece(QPainter *painter, const InkStroke &stroke, qsizetype index) {
    if (index == 0) {
        drawDot(painter, stroke.first());
        return;
    }
    const InkPoint &before = stroke.at(index - 1);
    const InkPoint &point = stroke.at(index);
    const QPointF end = (before.at + point.at) / 2;
    const qreal endPressure = (before.pressure + point.pressure) / 2;
    if (index == 1) {
        drawLine(painter, before.at, end, lineWidth(before.pressure));
        return;
    }
    const InkPoint &earlier = stroke.at(index - 2);
    const QPointF start = (earlier.at + before.at) / 2;
    const qreal startPressure = (earlier.pressure + before.pressure) / 2;
    const qreal length = QLineF(start, before.at).length() + QLineF(before.at, end).length();
    const int steps = std::clamp(int(std::ceil(length / 1.5)), 1, 64);
    QPointF last = start;
    for (int step = 1; step <= steps; ++step) {
        const qreal t = qreal(step) / steps;
        const QPointF next = (1 - t) * (1 - t) * start + 2 * t * (1 - t) * before.at + t * t * end;
        drawLine(painter, last, next, lineWidth(startPressure + (endPressure - startPressure) * t));
        last = next;
    }
}

// The half step from the last midpoint to the stroke's end.
void drawTail(QPainter *painter, const InkStroke &stroke) {
    if (stroke.size() < 2)
        return;
    const InkPoint &before = stroke.at(stroke.size() - 2);
    drawLine(painter, (before.at + stroke.last().at) / 2, stroke.last().at, lineWidth(stroke.last().pressure));
}

void drawStroke(QPainter *painter, const InkStroke &stroke) {
    for (qsizetype i = 0; i < stroke.size(); ++i)
        drawPiece(painter, stroke, i);
    drawTail(painter, stroke);
}

qreal distanceToSegment(const QPointF &point, const QPointF &a, const QPointF &b) {
    const QPointF along = b - a;
    const qreal squared = QPointF::dotProduct(along, along);
    const qreal t = squared > 0 ? std::clamp(QPointF::dotProduct(point - a, along) / squared, 0.0, 1.0) : 0;
    return QLineF(point, a + along * t).length();
}

bool touches(const InkStroke &stroke, const QPointF &point) {
    for (qsizetype i = 0; i < stroke.size(); ++i)
        if (distanceToSegment(point, stroke.at(std::max<qsizetype>(0, i - 1)).at, stroke.at(i).at) <= EraserRadius)
            return true;
    return false;
}

}

SignaturePad::SignaturePad(QQuickItem *parent) : QQuickPaintedItem(parent) {
    setAcceptedMouseButtons(Qt::LeftButton);
    setAcceptTouchEvents(true);
}

void SignaturePad::undo() {
    cancel();
    if (m_undo.isEmpty())
        return;
    m_strokes = m_undo.takeLast();
    m_penDrew = m_penDrew && !m_strokes.isEmpty();
    redraw();
    emit changed();
}

void SignaturePad::clear() {
    cancel();
    if (m_strokes.isEmpty())
        return;
    m_undo.append(m_strokes);
    m_strokes.clear();
    m_penDrew = false;
    redraw();
    emit changed();
}

void SignaturePad::reset() {
    m_source = Source::None;
    m_finger = -1;
    m_penDrew = false;
    m_penSeen.invalidate();
    m_strokes.clear();
    m_undo.clear();
    m_area = boundingRect();
    redraw();
    emit changed();
}

QImage SignaturePad::image() const {
    QRectF ink;
    for (const InkStroke &stroke : m_strokes)
        for (const InkPoint &point : stroke)
            ink |= QRectF(point.at - QPointF(ThickestLine, ThickestLine), QSizeF(2 * ThickestLine, 2 * ThickestLine));
    // What ran off the pad was never seen, so it isn't saved either.
    ink &= m_area;
    if (ink.isEmpty())
        return {};
    QImage image((ink.size() * ExportScale).toSize().expandedTo(QSize(1, 1)), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(ExportScale, ExportScale);
    painter.translate(-ink.topLeft());
    for (const InkStroke &stroke : m_strokes)
        drawStroke(&painter, stroke);
    painter.end();
    return image.convertToFormat(QImage::Format_ARGB32);
}

void SignaturePad::paint(QPainter *painter) {
    painter->drawImage(QPointF(0, 0), m_layer);
    if (m_source != Source::None && m_source != Source::Eraser) {
        painter->setRenderHint(QPainter::Antialiasing);
        drawTail(painter, m_strokes.last());
    }
}

void SignaturePad::redraw() {
    const qreal ratio = window() ? window()->effectiveDevicePixelRatio() : 1;
    m_layer = QImage((size() * ratio).toSize().expandedTo(QSize(1, 1)), QImage::Format_ARGB32_Premultiplied);
    m_layer.setDevicePixelRatio(ratio);
    m_layer.fill(Qt::transparent);
    QPainter painter(&m_layer);
    painter.setRenderHint(QPainter::Antialiasing);
    for (const InkStroke &stroke : m_strokes)
        drawStroke(&painter, stroke);
    update();
}

void SignaturePad::begin(Source source, const QPointF &at, qreal pressure) {
    finish();
    m_source = source;
    emit pressed();
    if (source == Source::Eraser) {
        m_erased = false;
        eraseAt(at);
        return;
    }
    m_undo.append(m_strokes);
    m_strokes.append(InkStroke{{at, pressure}});
    QPainter painter(&m_layer);
    painter.setRenderHint(QPainter::Antialiasing);
    drawPiece(&painter, m_strokes.last(), 0);
    update();
}

void SignaturePad::extend(const QPointF &at, qreal pressure) {
    if (m_source == Source::None)
        return;
    if (m_source == Source::Eraser) {
        eraseAt(at);
        return;
    }
    InkStroke &stroke = m_strokes.last();
    if (QLineF(stroke.last().at, at).length() < SmallestStep) {
        // A dot pressed harder without moving still gets thicker.
        if (stroke.size() > 1 || pressure <= stroke.last().pressure)
            return;
        stroke.last().pressure = pressure;
    } else {
        // Pressure is noisier than position, so the width changes gradually.
        stroke.append({at, (stroke.last().pressure + pressure) / 2});
    }
    QPainter painter(&m_layer);
    painter.setRenderHint(QPainter::Antialiasing);
    drawPiece(&painter, stroke, stroke.size() - 1);
    update();
}

void SignaturePad::finish() {
    const Source source = m_source;
    m_source = Source::None;
    m_finger = -1;
    if (source == Source::None || (source == Source::Eraser && !m_erased))
        return;
    if (source != Source::Eraser) {
        QPainter painter(&m_layer);
        painter.setRenderHint(QPainter::Antialiasing);
        drawTail(&painter, m_strokes.last());
        m_penDrew = m_penDrew || source == Source::Pen;
        update();
    }
    emit changed();
}

// Takes back the stroke being drawn, as if it never started.
void SignaturePad::cancel() {
    if (m_source == Source::Eraser) {
        finish();
        return;
    }
    if (m_source == Source::None)
        return;
    m_source = Source::None;
    m_finger = -1;
    m_strokes = m_undo.takeLast();
    redraw();
}

void SignaturePad::eraseAt(const QPointF &at) {
    QList<InkStroke> left = m_strokes;
    left.removeIf([&at](const InkStroke &stroke) { return touches(stroke, at); });
    if (left.size() == m_strokes.size())
        return;
    // One pass of the eraser is one undo step.
    if (!m_erased)
        m_undo.append(m_strokes);
    m_erased = true;
    m_strokes = left;
    redraw();
}

// Qt Quick hands pen events only to its own pointer handlers and gives items a
// mouse instead, which has no pressure, so the pad reads them from the window.
bool SignaturePad::eventFilter(QObject *object, QEvent *event) {
    switch (event->type()) {
    case QEvent::TabletPress:
    case QEvent::TabletMove:
    case QEvent::TabletRelease:
        if (object == window() && tabletEvent(static_cast<QTabletEvent *>(event)))
            return true;
        break;
    default:
        break;
    }
    return QQuickPaintedItem::eventFilter(object, event);
}

bool SignaturePad::tabletEvent(QTabletEvent *event) {
    const bool drawing = m_source == Source::Pen || m_source == Source::Eraser;
    if (!drawing && (!isVisible() || !isEnabled()))
        return false;
    const QPointF at = mapFromScene(event->position());
    if (!drawing && !contains(at))
        return false;
    m_penSeen.start();
    if (event->type() == QEvent::TabletPress && event->button() == Qt::LeftButton) {
        // A palm that landed just before the pen hasn't signed anything.
        if (m_source == Source::Finger)
            cancel();
        begin(event->pointerType() == QPointingDevice::PointerType::Eraser ? Source::Eraser : Source::Pen, at, event->pressure());
    } else if (!drawing) {
        // A hovering pen moves the cursor as usual; its side button does nothing here.
        return event->type() != QEvent::TabletMove;
    } else if (event->type() == QEvent::TabletMove) {
        extend(at, event->pressure());
    } else if (event->type() == QEvent::TabletRelease && event->button() == Qt::LeftButton) {
        finish();
    }
    event->accept();
    return true;
}

void SignaturePad::itemChange(ItemChange change, const ItemChangeData &data) {
    if (change == ItemSceneChange) {
        if (window())
            window()->removeEventFilter(this);
        if (data.window)
            data.window->installEventFilter(this);
    }
    QQuickPaintedItem::itemChange(change, data);
    if (change == ItemDevicePixelRatioHasChanged || (change == ItemSceneChange && data.window))
        redraw();
}

void SignaturePad::geometryChange(const QRectF &now, const QRectF &before) {
    QQuickPaintedItem::geometryChange(now, before);
    if (now.size() != before.size()) {
        m_area |= QRectF(QPointF(0, 0), now.size());
        redraw();
    }
}

void SignaturePad::touchEvent(QTouchEvent *event) {
    event->accept();
    if (event->type() == QEvent::TouchCancel) {
        if (m_source == Source::Finger)
            cancel();
        return;
    }
    for (const QEventPoint &point : event->points()) {
        if (point.state() == QEventPoint::Pressed) {
            // Once the pen has drawn, every touch is the hand that holds it.
            const bool palm = m_penDrew || (m_penSeen.isValid() && m_penSeen.elapsed() < PenTimeout);
            if (m_source != Source::None || palm)
                continue;
            begin(Source::Finger, point.position(), PlainPressure);
            m_finger = point.id();
        } else if (m_source == Source::Finger && point.id() == m_finger) {
            if (point.state() == QEventPoint::Updated)
                extend(point.position(), PlainPressure);
            else if (point.state() == QEventPoint::Released)
                finish();
        }
    }
}

void SignaturePad::touchUngrabEvent() {
    if (m_source == Source::Finger)
        cancel();
}

void SignaturePad::mousePressEvent(QMouseEvent *event) {
    begin(Source::Mouse, event->position(), PlainPressure);
}

void SignaturePad::mouseMoveEvent(QMouseEvent *event) {
    if (m_source == Source::Mouse)
        extend(event->position(), PlainPressure);
}

void SignaturePad::mouseReleaseEvent(QMouseEvent *) {
    if (m_source == Source::Mouse)
        finish();
}

void SignaturePad::mouseUngrabEvent() {
    if (m_source == Source::Mouse)
        finish();
}
