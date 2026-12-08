#include "MachineGraphicsItem.h"
#include <QPainter>
#include <QPen>
#include <QBrush>

MachineGraphicsItem::MachineGraphicsItem(const MachineInfo& info, const QPixmap* spriteSheet, qreal x, qreal y, qreal width, qreal height, QGraphicsItem* parent)
    : QGraphicsRectItem(x, y, width, height, parent), m_info(info), m_spriteSheet(spriteSheet) {
    setZValue(3); // Layer 3 (Machines)
}

QColor MachineGraphicsItem::getCategoryColor(const std::string& category) const {
    if (category == "production" || category == "crafting") return QColor("#3A5FCD"); // Assemblers
    if (category == "smelting") return QColor("#CD5C5C"); // Furnaces
    if (category == "chemistry" || category == "fluids") return QColor("#2E8B57"); // Fluid machines
    return QColor("#808080"); // Default
}

void MachineGraphicsItem::paint(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget) {
    // Draw the Base Box
    QColor bgColor = getCategoryColor(m_info.category);
    painter->setBrush(QBrush(bgColor));
    
    QPen borderPen(QColor("#222222"));
    borderPen.setWidth(2);
    painter->setPen(borderPen);
    
    painter->drawRect(rect());

    // Draw the Icon
    if (m_spriteSheet && !m_spriteSheet->isNull()) {
        int iconX = m_info.iconCoords.x;
        int iconY = m_info.iconCoords.y;
        
        // Ensure coords are somewhat valid before copying
        if (iconX >= 0 && iconY >= 0 && iconX + 64 <= m_spriteSheet->width() && iconY + 64 <= m_spriteSheet->height()) {
            QPixmap icon = m_spriteSheet->copy(iconX, iconY, 64, 64);
            
            // Draw centered
            qreal centerX = rect().x() + rect().width() / 2.0;
            qreal centerY = rect().y() + rect().height() / 2.0;
            
            painter->drawPixmap(centerX - 32, centerY - 32, icon);
        }
    }
}
