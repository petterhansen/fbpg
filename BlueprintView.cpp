#include "BlueprintView.h"
#include <QWheelEvent>
#include <QMouseEvent>
#include <QGraphicsRectItem>
#include <QPen>
#include <QBrush>
#include <QScrollBar>

BlueprintView::BlueprintView(QWidget *parent) 
    : QGraphicsView(parent), m_scene(new QGraphicsScene(this)), m_isPanning(false) {
    setScene(m_scene);
    setRenderHint(QPainter::Antialiasing);
    setTransformationAnchor(QGraphicsView::AnchorUnderMouse);
    setResizeAnchor(QGraphicsView::AnchorUnderMouse);
    
    drawGrid();
}

void BlueprintView::drawGrid() {
    m_scene->clear();
    QPen gridPen(QColor(200, 200, 200));
    int tileSize = 32;
    int gridSize = 100 * tileSize;
    
    for (int x = -gridSize; x <= gridSize; x += tileSize) {
        m_scene->addLine(x, -gridSize, x, gridSize, gridPen);
    }
    for (int y = -gridSize; y <= gridSize; y += tileSize) {
        m_scene->addLine(-gridSize, y, gridSize, y, gridPen);
    }
}

void BlueprintView::setGridAndEntities(int machinesNeeded, double machineWidth, double machineHeight) {
    drawGrid();
    
    int tileSize = 32;
    double gapX = 1.0;
    double gapY = 2.0;

    QPen borderPen(Qt::black);
    QBrush machineBrush(QColor(100, 150, 250, 200));

    for (int i = 0; i < machinesNeeded; ++i) {
        int row = i / 10;
        int col = i % 10;
        
        double xTiles = (col * (machineWidth + gapX));
        double yTiles = (row * (machineHeight + gapY));
        
        m_scene->addRect(xTiles * tileSize, yTiles * tileSize, 
                         machineWidth * tileSize, machineHeight * tileSize, 
                         borderPen, machineBrush);
    }
}

void BlueprintView::wheelEvent(QWheelEvent *event) {
    if (event->angleDelta().y() > 0)
        scale(1.15, 1.15);
    else
        scale(1.0 / 1.15, 1.0 / 1.15);
}

void BlueprintView::mousePressEvent(QMouseEvent *event) {
    if (event->button() == Qt::MiddleButton) {
        m_isPanning = true;
        m_lastMousePos = event->pos();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
    } else {
        QGraphicsView::mousePressEvent(event);
    }
}

void BlueprintView::mouseReleaseEvent(QMouseEvent *event) {
    if (event->button() == Qt::MiddleButton) {
        m_isPanning = false;
        setCursor(Qt::ArrowCursor);
        event->accept();
    } else {
        QGraphicsView::mouseReleaseEvent(event);
    }
}

void BlueprintView::mouseMoveEvent(QMouseEvent *event) {
    if (m_isPanning) {
        QPoint delta = event->pos() - m_lastMousePos;
        m_lastMousePos = event->pos();
        
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() - delta.x());
        verticalScrollBar()->setValue(verticalScrollBar()->value() - delta.y());
        event->accept();
    } else {
        QGraphicsView::mouseMoveEvent(event);
    }
}
