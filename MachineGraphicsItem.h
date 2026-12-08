#pragma once

#include <QGraphicsRectItem>
#include <QPixmap>
#include <QColor>
#include "DataProcessor.h"

class MachineGraphicsItem : public QGraphicsRectItem {
public:
    MachineGraphicsItem(const MachineInfo& info, const QPixmap* spriteSheet, qreal x, qreal y, qreal width, qreal height, QGraphicsItem* parent = nullptr);

protected:
    void paint(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget) override;

private:
    MachineInfo m_info;
    const QPixmap* m_spriteSheet;
    QColor getCategoryColor(const std::string& category) const;
};
