#include "MachineGraphicsItem.h"
#include <QPainter>
#include <QPen>
#include <QBrush>
#include <algorithm>

MachineGraphicsItem::MachineGraphicsItem(const QRectF& rect, const QColor& color, const QPixmap& icon, QGraphicsItem* parent)
    : QGraphicsRectItem(rect, parent), m_color(color), m_icon(icon) {
    setZValue(3);
}

void MachineGraphicsItem::paint(QPainter* painter, const QStyleOptionGraphicsItem*, QWidget*) {
    const QRectF r = rect().adjusted(1.5, 1.5, -1.5, -1.5);
    painter->setPen(QPen(m_color.lighter(150), 2));
    painter->setBrush(m_color);
    painter->drawRoundedRect(r, 6, 6);
    if (m_icon.isNull()) return;
    const qreal side = std::min(r.width(), r.height()) * 0.7;
    const QRectF target(r.center().x() - side / 2, r.center().y() - side / 2, side, side);
    painter->setRenderHint(QPainter::SmoothPixmapTransform);
    painter->drawPixmap(target, m_icon, QRectF(m_icon.rect()));
}
