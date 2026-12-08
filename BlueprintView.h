#pragma once

#include <QGraphicsView>
#include <QGraphicsScene>

class BlueprintView : public QGraphicsView {
    Q_OBJECT
public:
    explicit BlueprintView(QWidget *parent = nullptr);
    void setGridAndEntities(int machinesNeeded, double machineWidth, double machineHeight);

protected:
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;

private:
    QGraphicsScene* m_scene;
    bool m_isPanning;
    QPoint m_lastMousePos;
    
    void drawGrid();
};
