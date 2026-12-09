#include "MachineGraphicsItem.h"
#include <QPainter>
#include <QPen>
#include <QBrush>
#include <QFont>
#include <algorithm>

MachineGraphicsItem::MachineGraphicsItem(const QRectF& rect, const QColor& color, const QPixmap& icon, QGraphicsItem* parent)
    : QGraphicsRectItem(rect, parent), m_color(color), m_icon(icon) {
    setZValue(3);
}

void MachineGraphicsItem::setUtilisation(double use) {
    if (use == m_use) return;
    m_use = use;
    update();
}

void MachineGraphicsItem::paint(QPainter* painter, const QStyleOptionGraphicsItem*, QWidget*) {
    const QRectF r = rect().adjusted(1.5, 1.5, -1.5, -1.5);
    painter->setPen(QPen(m_color.lighter(150), 2));
    painter->setBrush(m_color);
    painter->drawRoundedRect(r, 6, 6);
    if (!m_icon.isNull()) {
        const qreal side = std::min(r.width(), r.height()) * 0.7;
        const QRectF target(r.center().x() - side / 2, r.center().y() - side / 2, side, side);
        painter->setRenderHint(QPainter::SmoothPixmapTransform);
        painter->drawPixmap(target, m_icon, QRectF(m_icon.rect()));
    }
    if (m_use < 0) return;
    // Idle share dims the machine; a bar along the bottom shows how busy it is.
    const double use = std::clamp(m_use, 0.0, 1.0);
    painter->setPen(Qt::NoPen);
    painter->setBrush(QColor(10, 11, 13, static_cast<int>((1.0 - use) * 170)));
    painter->drawRoundedRect(r, 6, 6);
    const qreal h = std::max<qreal>(4, r.height() * 0.09);
    const QRectF bar(r.left() + 4, r.bottom() - h - 3, r.width() - 8, h);
    painter->setBrush(QColor("#15171A"));
    painter->drawRect(bar);
    painter->setBrush(QColor("#8FC3EA"));
    painter->drawRect(QRectF(bar.left(), bar.top(), bar.width() * use, bar.height()));
    QFont f = painter->font();
    f.setPixelSize(static_cast<int>(std::max<qreal>(9, r.height() * 0.16)));
    f.setBold(true);
    painter->setFont(f);
    painter->setPen(QColor("#E6E9ED"));
    painter->drawText(r.adjusted(4, 2, -4, -h - 4), Qt::AlignRight | Qt::AlignTop, QString::number(qRound(use * 100)) + "%");
}
