#pragma once

#include <QGraphicsRectItem>
#include <QPixmap>
#include <QColor>

// A machine: a coloured box with an icon (what it makes, or the machine).
class MachineGraphicsItem : public QGraphicsRectItem {
public:
    MachineGraphicsItem(const QRectF& rect, const QColor& color, const QPixmap& icon, QGraphicsItem* parent = nullptr);
    // Load overlay: share of the time it works (0..1); dims the idle share. < 0: off.
    void setUtilisation(double use);

protected:
    void paint(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget) override;

private:
    QColor m_color;
    QPixmap m_icon;
    double m_use = -1;
};
