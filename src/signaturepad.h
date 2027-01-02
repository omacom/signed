#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QList>
#include <QPointF>
#include <QQuickPaintedItem>

// A point of a stroke, in the pad's own coordinates.
struct InkPoint {
    QPointF at;
    qreal pressure = 0;  // 0..1
};
using InkStroke = QList<InkPoint>;

// A surface to sign on with a pen, a finger, or the mouse. A pen's pressure
// sets the width of the line, and its eraser end removes the strokes it
// touches. A hand resting on the screen doesn't draw while the pen is in use.
class SignaturePad : public QQuickPaintedItem {
    Q_OBJECT
    Q_PROPERTY(bool empty READ empty NOTIFY changed)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY changed)

public:
    explicit SignaturePad(QQuickItem *parent = nullptr);

    bool empty() const { return m_strokes.isEmpty(); }
    bool canUndo() const { return !m_undo.isEmpty(); }
    const QList<InkStroke> &strokes() const { return m_strokes; }

    Q_INVOKABLE void undo();
    Q_INVOKABLE void clear();
    // Starts over, with nothing to undo.
    Q_INVOKABLE void reset();
    // The ink on transparency, several times larger than on screen so it
    // prints sharply. Null when nothing is drawn.
    Q_INVOKABLE QImage image() const;

    void paint(QPainter *painter) override;

signals:
    // A stroke was finished or taken away.
    void changed();
    void pressed();

protected:
    bool eventFilter(QObject *object, QEvent *event) override;
    void itemChange(ItemChange change, const ItemChangeData &data) override;
    void geometryChange(const QRectF &now, const QRectF &before) override;
    void touchEvent(QTouchEvent *event) override;
    void touchUngrabEvent() override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseUngrabEvent() override;

private:
    enum class Source { None, Pen, Eraser, Finger, Mouse };

    bool tabletEvent(QTabletEvent *event);
    void begin(Source source, const QPointF &at, qreal pressure);
    void extend(const QPointF &at, qreal pressure);
    void finish();
    void cancel();
    void eraseAt(const QPointF &at);
    void redraw();

    QList<InkStroke> m_strokes;
    QList<QList<InkStroke>> m_undo;
    Source m_source = Source::None;
    int m_finger = -1;
    bool m_erased = false;
    bool m_penDrew = false;
    QElapsedTimer m_penSeen;
    QRectF m_area;   // the largest the pad has been, so a smaller window cuts nothing off
    QImage m_layer;  // the strokes so far, so a new point only draws its own piece
};
