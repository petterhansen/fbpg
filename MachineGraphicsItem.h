#pragma once

#include <QGraphicsRectItem>
#include <QPixmap>
#include <QColor>

// A machine: a coloured box with an icon (what it makes, or the machine).
class MachineGraphicsItem : public QGraphicsRectItem {
public:
    MachineGraphicsItem(const QRectF& rect, const QColor& color, const QPixmap& icon, QGraphicsItem* parent = nullptr);

protected:
    void paint(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget) override;

private:
    QColor m_color;
    QPixmap m_icon;
};
