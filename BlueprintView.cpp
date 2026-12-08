#include "BlueprintView.h"
#include <QWheelEvent>
#include <QMouseEvent>
#include <QPen>
#include <QScrollBar>
#include "MachineGraphicsItem.h"

BlueprintView::BlueprintView(QWidget *parent) 
    : QGraphicsView(parent), m_scene(new QGraphicsScene(this)), m_isPanning(false) {
    setScene(m_scene);
    setRenderHint(QPainter::Antialiasing);
    setTransformationAnchor(QGraphicsView::AnchorUnderMouse);
    setResizeAnchor(QGraphicsView::AnchorUnderMouse);
    
    drawGrid();
}

void BlueprintView::loadSpritesheet(const QString& path) {
    m_spriteSheet.load(path);
}

void BlueprintView::drawGrid() {
    m_scene->clear();
    QPen gridPen(QColor(200, 200, 200));
    int tileSize = 32;
    int gridSize = 100 * tileSize;
    
    for (int x = -gridSize; x <= gridSize; x += tileSize) {
        QGraphicsLineItem* line = m_scene->addLine(x, -gridSize, x, gridSize, gridPen);
        line->setZValue(0);
    }
    for (int y = -gridSize; y <= gridSize; y += tileSize) {
        QGraphicsLineItem* line = m_scene->addLine(-gridSize, y, gridSize, y, gridPen);
        line->setZValue(0);
    }
}

void BlueprintView::setGridAndEntities(const LayoutInfo& layoutInfo) {
    drawGrid();
    
    int tileSize = 32;

    for (const auto& ent : layoutInfo.entities) {
        // Match by substring so belts/inserters chosen in Settings
        // (fast-transport-belt, bulk-inserter, ...) are drawn too.
        if (ent.name.find("inserter") != std::string::npos) {
            // Draw a simple 1x1 inserter
            QGraphicsRectItem* insItem = new QGraphicsRectItem(
                (ent.x - 0.5) * tileSize,
                (ent.y - 0.5) * tileSize,
                tileSize,
                tileSize
            );
            if (ent.name == "long-handed-inserter") {
                insItem->setBrush(QBrush(QColor("#D63F3A"))); // Red for long handed
            } else {
                insItem->setBrush(QBrush(QColor("#FFCC00"))); // Yellow for inserter
            }
            QPen borderPen(QColor("#222222"));
            borderPen.setWidth(1);
            insItem->setPen(borderPen);
            insItem->setZValue(2); // Layer 2 (Logistics/Inserters)
            m_scene->addItem(insItem);
        } else if (ent.name.find("splitter") != std::string::npos) {
            // 1 tile along the flow, 2 tiles across it.
            bool horizontal = (ent.direction == Direction::East || ent.direction == Direction::West);
            double w = horizontal ? 1.0 : 2.0, h = horizontal ? 2.0 : 1.0;
            auto* item = m_scene->addRect((ent.x - w / 2) * tileSize, (ent.y - h / 2) * tileSize, w * tileSize, h * tileSize,
                                          QPen(QColor("#222222")), QBrush(QColor("#2F7D9A")));
            item->setZValue(1);
            addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, QColor("#E0F4FF"));
        } else if (ent.name.find("underground-belt") != std::string::npos) {
            bool entrance = (ent.undergroundType == "input");
            auto* item = m_scene->addRect((ent.x - 0.5) * tileSize, (ent.y - 0.5) * tileSize, tileSize, tileSize,
                                          QPen(QColor("#222222")), QBrush(QColor(entrance ? "#6B4F2A" : "#8A6A3A")));
            item->setZValue(1);
            addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, QColor("#FFD27F"));
        } else if (ent.name.find("transport-belt") != std::string::npos) {
            QGraphicsRectItem* beltItem = new QGraphicsRectItem(
                (ent.x - 0.5) * tileSize,
                (ent.y - 0.5) * tileSize,
                tileSize,
                tileSize
            );
            beltItem->setBrush(QBrush(QColor("#333333"))); // Dark grey for belt
            beltItem->setZValue(1); // Layer 1 (belts)
            m_scene->addItem(beltItem);
            addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, QColor("#C9A227"));
            
            // Draw ingredient icons if present
            if (!ent.beltIcons.empty()) {
                if (ent.beltIcons.size() == 1) {
                    // Draw centered
                    QPixmap iconPix = m_spriteSheet.copy(ent.beltIcons[0].x * 64, ent.beltIcons[0].y * 64, 64, 64).scaled(tileSize/2, tileSize/2, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                    QGraphicsPixmapItem* pixItem = new QGraphicsPixmapItem(iconPix);
                    pixItem->setPos((ent.x - 0.25) * tileSize, (ent.y - 0.25) * tileSize);
                    pixItem->setZValue(3); // Above belts
                    m_scene->addItem(pixItem);
                } else if (ent.beltIcons.size() >= 2) {
                    // Draw side by side
                    QPixmap icon1 = m_spriteSheet.copy(ent.beltIcons[0].x * 64, ent.beltIcons[0].y * 64, 64, 64).scaled(tileSize/2, tileSize/2, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                    QGraphicsPixmapItem* pix1 = new QGraphicsPixmapItem(icon1);
                    pix1->setPos((ent.x - 0.5) * tileSize, (ent.y - 0.25) * tileSize);
                    pix1->setZValue(3);
                    m_scene->addItem(pix1);
                    
                    QPixmap icon2 = m_spriteSheet.copy(ent.beltIcons[1].x * 64, ent.beltIcons[1].y * 64, 64, 64).scaled(tileSize/2, tileSize/2, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                    QGraphicsPixmapItem* pix2 = new QGraphicsPixmapItem(icon2);
                    pix2->setPos(ent.x * tileSize, (ent.y - 0.25) * tileSize);
                    pix2->setZValue(3);
                    m_scene->addItem(pix2);
                }
            }
        } else if (ent.name.find("pipe") != std::string::npos) {
            bool toGround = ent.name.find("to-ground") != std::string::npos;
            QGraphicsRectItem* pipe = new QGraphicsRectItem((ent.x - 0.3) * tileSize, (ent.y - 0.3) * tileSize, tileSize * 0.6, tileSize * 0.6);
            pipe->setBrush(QBrush(QColor(toGround ? "#1E5E8C" : "#3D8FD1")));
            pipe->setPen(QPen(QColor("#163B57")));
            pipe->setZValue(1);
            m_scene->addItem(pipe);
            if (toGround) addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, QColor("#BFE3FF"));
        } else if (ent.name.find("electric-pole") != std::string::npos || ent.name.find("substation") != std::string::npos ||
                   ent.name.find("pylon") != std::string::npos) {
            double half = (ent.name.find("medium") != std::string::npos || ent.name.find("small") != std::string::npos) ? 0.35 : 0.85;
            QGraphicsRectItem* pole = new QGraphicsRectItem((ent.x - half) * tileSize, (ent.y - half) * tileSize, tileSize * 2 * half, tileSize * 2 * half);
            pole->setBrush(QBrush(QColor("#8A7A5A")));
            pole->setPen(QPen(QColor("#F2C14E"), 2));
            pole->setZValue(2);
            m_scene->addItem(pole);
        } else if (ent.name == "display-panel") {
            QGraphicsRectItem* panel = new QGraphicsRectItem((ent.x - 0.5) * tileSize, (ent.y - 0.5) * tileSize, tileSize, tileSize);
            panel->setBrush(QBrush(QColor("#1F3A5A")));
            panel->setPen(QPen(QColor("#6FA8DC")));
            panel->setZValue(2);
            panel->setToolTip(QString::fromStdString(ent.text));
            m_scene->addItem(panel);
            if (!ent.beltIcons.empty()) {
                QPixmap iconPix = m_spriteSheet.copy(ent.beltIcons[0].x * 64, ent.beltIcons[0].y * 64, 64, 64)
                                      .scaled(tileSize * 3 / 4, tileSize * 3 / 4, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                QGraphicsPixmapItem* pixItem = new QGraphicsPixmapItem(iconPix);
                pixItem->setPos((ent.x - 0.375) * tileSize, (ent.y - 0.375) * tileSize);
                pixItem->setZValue(3);
                pixItem->setToolTip(QString::fromStdString(ent.text));
                m_scene->addItem(pixItem);
            }
        } else if (ent.name == "constant-combinator") {
            QGraphicsRectItem* combItem = new QGraphicsRectItem(
                (ent.x - 0.5) * tileSize,
                (ent.y - 0.5) * tileSize,
                tileSize,
                tileSize
            );
            combItem->setBrush(QBrush(QColor("#5555AA"))); // Blueish for combinator
            combItem->setZValue(2);
            m_scene->addItem(combItem);
        } else {
            // Find machine info from stages
            MachineInfo minfo;
            bool found = false;
            for (const auto& stage : layoutInfo.stages) {
                if (stage.machine.blueprintName == ent.name) {
                    minfo = stage.machine;
                    found = true;
                    break;
                }
            }
            if (!found) continue;

            MachineGraphicsItem* item = new MachineGraphicsItem(
                minfo, 
                &m_spriteSheet, 
                (ent.x - minfo.width / 2.0) * tileSize, 
                (ent.y - minfo.height / 2.0) * tileSize, 
                minfo.width * tileSize, 
                minfo.height * tileSize
            );
            m_scene->addItem(item);
        }
    }
}

void BlueprintView::addDirectionArrow(double cx, double cy, int direction, int tileSize, const QColor& color) {
    // Small chevron pointing the way items move (16-way direction scheme).
    QPolygonF arrow;
    arrow << QPointF(-0.22, 0.12) << QPointF(0.0, -0.16) << QPointF(0.22, 0.12);
    QTransform t;
    t.translate(cx * tileSize, cy * tileSize);
    t.rotate(direction * 22.5);
    t.scale(tileSize, tileSize);
    auto* item = m_scene->addPolygon(t.map(arrow), QPen(color, 2), QBrush(Qt::NoBrush));
    item->setZValue(2);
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
