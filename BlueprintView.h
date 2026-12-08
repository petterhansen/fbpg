#pragma once

#include <QGraphicsView>
#include <QGraphicsScene>
#include <QPixmap>
#include "DataProcessor.h"

class BlueprintView : public QGraphicsView {
    Q_OBJECT
public:
    explicit BlueprintView(QWidget *parent = nullptr);
    void loadSpritesheet(const QString& path);
    void setGridAndEntities(const LayoutInfo& layoutInfo);

protected:
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;

private:
    QGraphicsScene* m_scene;
    QPixmap m_spriteSheet;
    bool m_isPanning;
    QPoint m_lastMousePos;
    
    void drawGrid();
    void addDirectionArrow(double cx, double cy, int direction, int tileSize, const QColor& color);
};
