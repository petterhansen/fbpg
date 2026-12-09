#include "BlueprintView.h"
#include <QWheelEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPen>
#include <QScrollBar>
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include "MachineGraphicsItem.h"

namespace {
constexpr int kTile = 32;

// Belt tiers by name: yellow, red, blue (vanilla), green, purple (Krastorio 2).
QColor tierColor(const std::string& name) {
    if (name.rfind("kr-superior", 0) == 0) return QColor("#B57BE8");
    if (name.rfind("kr-advanced", 0) == 0) return QColor("#5FC46A");
    if (name.rfind("express", 0) == 0) return QColor("#4FA3E8");
    if (name.rfind("fast", 0) == 0) return QColor("#E2574C");
    return QColor("#E0B43A");
}

QColor machineColor(const std::string& category) {
    if (category == "smelting") return QColor("#7A4537");
    if (category == "chemistry" || category == "fluids") return QColor("#2F6450");
    if (category == "production" || category == "crafting") return QColor("#34507E");
    return QColor("#4A5058");
}

const QColor kBorder("#15171A");
} // namespace

BlueprintView::BlueprintView(QWidget *parent)
    : QGraphicsView(parent), m_scene(new QGraphicsScene(this)), m_isPanning(false) {
    setScene(m_scene);
    setRenderHint(QPainter::Antialiasing);
    setTransformationAnchor(QGraphicsView::AnchorUnderMouse);
    setResizeAnchor(QGraphicsView::AnchorViewCenter);
    setDragMode(QGraphicsView::ScrollHandDrag);
    setViewportUpdateMode(QGraphicsView::SmartViewportUpdate);
    setCacheMode(QGraphicsView::CacheBackground);
    setFocusPolicy(Qt::StrongFocus);
}

void BlueprintView::loadSpritesheet(const QString& path) {
    m_spriteSheet.load(path);
    m_iconCache.clear();
}

QPixmap BlueprintView::icon(int px, int py, int size) {
    if (m_spriteSheet.isNull() || px < 0 || py < 0 || px + 64 > m_spriteSheet.width() || py + 64 > m_spriteSheet.height())
        return {};
    const quint64 key = (quint64(quint32(px)) << 40) | (quint64(quint32(py)) << 16) | quint64(size);
    auto it = m_iconCache.find(key);
    if (it != m_iconCache.end()) return *it;
    QPixmap p = m_spriteSheet.copy(px, py, 64, 64).scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    m_iconCache.insert(key, p);
    return p;
}

void BlueprintView::drawBackground(QPainter* painter, const QRectF& rect) {
    painter->fillRect(rect, QColor("#1C1E22"));
    // Tile grid; when zoomed far out only every 10th (or 100th) line.
    const double px = transform().m11() * kTile;
    int step = px >= 6 ? 1 : px * 10 >= 6 ? 10 : 100;
    const double s = step * kTile;
    QPen minor(QColor("#26292E"), 0), major(QColor("#30343A"), 0);
    const double x0 = std::floor(rect.left() / s) * s, y0 = std::floor(rect.top() / s) * s;
    for (double x = x0; x <= rect.right(); x += s) {
        painter->setPen(std::lround(x / kTile) % (10 * step) == 0 ? major : minor);
        painter->drawLine(QPointF(x, rect.top()), QPointF(x, rect.bottom()));
    }
    for (double y = y0; y <= rect.bottom(); y += s) {
        painter->setPen(std::lround(y / kTile) % (10 * step) == 0 ? major : minor);
        painter->drawLine(QPointF(rect.left(), y), QPointF(rect.right(), y));
    }
}

void BlueprintView::setGridAndEntities(const LayoutInfo& layoutInfo, bool fit) {
    m_scene->clear();
    const int tileSize = kTile;

    // What each machine makes, for its icon and tooltip.
    std::unordered_map<std::string, const MachineInfo*> machines;
    for (const auto& stage : layoutInfo.stages) machines.emplace(stage.machine.blueprintName, &stage.machine);
    auto addRect = [&](double x, double y, double w, double h, const QPen& pen, const QBrush& brush, double z) {
        auto* item = m_scene->addRect(x * tileSize, y * tileSize, w * tileSize, h * tileSize, pen, brush);
        item->setZValue(z);
        return item;
    };
    auto addIcon = [&](const IconCoords& c, double x, double y, double size, double z, const QString& tip = {}) {
        QPixmap p = icon(c.x * 64, c.y * 64, static_cast<int>(size * tileSize));
        if (p.isNull()) return;
        auto* item = m_scene->addPixmap(p);
        item->setPos(x * tileSize, y * tileSize);
        item->setZValue(z);
        item->setTransformationMode(Qt::SmoothTransformation);
        if (!tip.isEmpty()) item->setToolTip(tip);
    };

    QRectF bounds;
    auto grow = [&](double x, double y, double w, double h) { bounds |= QRectF(x * tileSize, y * tileSize, w * tileSize, h * tileSize); };

    for (const auto& ent : layoutInfo.entities) {
        // Match by substring so belts/inserters chosen in Settings
        // (fast-transport-belt, bulk-inserter, ...) are drawn too.
        const std::string& n = ent.name;
        grow(ent.x - 0.5, ent.y - 0.5, 1, 1);
        if (n.find("inserter") != std::string::npos) {
            QColor c = n.find("long-handed") != std::string::npos ? QColor("#C8463F")
                     : n.find("fast") != std::string::npos ? QColor("#3F8FD0")
                     : n.find("bulk") != std::string::npos || n.find("stack") != std::string::npos ? QColor("#5FAF5A")
                                                                                                  : QColor("#D9B23A");
            addRect(ent.x - 0.32, ent.y - 0.32, 0.64, 0.64, QPen(kBorder), QBrush(c), 2);
        } else if (n.find("splitter") != std::string::npos) {
            // 1 tile along the flow, 2 tiles across it.
            bool horizontal = (ent.direction == Direction::East || ent.direction == Direction::West);
            double w = horizontal ? 1.0 : 2.0, h = horizontal ? 2.0 : 1.0;
            addRect(ent.x - w / 2, ent.y - h / 2, w, h, QPen(tierColor(n), 1.5), QBrush(QColor("#3A3E45")), 1);
            addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, tierColor(n));
        } else if (n.find("underground-belt") != std::string::npos) {
            bool entrance = (ent.undergroundType == "input");
            addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(kBorder), QBrush(QColor(entrance ? "#4A3A28" : "#5A4630")), 1);
            addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, tierColor(n));
        } else if (n.find("transport-belt") != std::string::npos) {
            addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(kBorder), QBrush(QColor("#34373D")), 1);
            addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, tierColor(n));
            // Item icons on belts that start a line.
            if (ent.beltIcons.size() == 1) {
                addIcon(ent.beltIcons[0], ent.x - 0.25, ent.y - 0.25, 0.5, 3);
            } else if (ent.beltIcons.size() >= 2) {
                addIcon(ent.beltIcons[0], ent.x - 0.5, ent.y - 0.25, 0.5, 3);
                addIcon(ent.beltIcons[1], ent.x, ent.y - 0.25, 0.5, 3);
            }
        } else if (n.find("pipe") != std::string::npos) {
            bool toGround = n.find("to-ground") != std::string::npos;
            auto* pipe = addRect(ent.x - 0.3, ent.y - 0.3, 0.6, 0.6, QPen(QColor("#163B57")),
                                 QBrush(QColor(toGround ? "#24668F" : "#3D8FD1")), 1);
            (void)pipe;
            if (toGround) addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, QColor("#BFE3FF"));
        } else if (n.find("electric-pole") != std::string::npos || n.find("substation") != std::string::npos ||
                   n.find("pylon") != std::string::npos) {
            double half = (n.find("medium") != std::string::npos || n.find("small") != std::string::npos) ? 0.35 : 0.85;
            grow(ent.x - half, ent.y - half, 2 * half, 2 * half);
            addRect(ent.x - half, ent.y - half, 2 * half, 2 * half, QPen(QColor("#F2C14E"), 2), QBrush(QColor("#6E6248")), 2);
        } else if (n == "display-panel") {
            auto* panel = addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(QColor("#6FA8DC")), QBrush(QColor("#1F3A5A")), 2);
            panel->setToolTip(QString::fromStdString(ent.text));
            IconCoords c;
            if (m_iconLookup && !ent.iconName.empty() && m_iconLookup(ent.iconType + "-" + ent.iconName, c)) {
                QPixmap p = icon(c.x, c.y, tileSize * 3 / 4);
                if (!p.isNull()) {
                    auto* item = m_scene->addPixmap(p);
                    item->setPos((ent.x - 0.375) * tileSize, (ent.y - 0.375) * tileSize);
                    item->setZValue(3);
                    item->setTransformationMode(Qt::SmoothTransformation);
                    item->setToolTip(QString::fromStdString(ent.text));
                }
            }
        } else if (n == "straight-rail" || n == "train-stop") { // 2x2
            grow(ent.x - 1, ent.y - 1, 2, 2);
            bool stop = n == "train-stop";
            addRect(ent.x - 1, ent.y - (stop ? 1 : 0.4), 2, stop ? 2 : 0.8, QPen(kBorder), QBrush(QColor(stop ? "#8A3B3B" : "#77736B")), 1);
        } else if (n == "constant-combinator") {
            addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(kBorder), QBrush(QColor("#5555AA")), 2);
        } else if (n.find("chest") != std::string::npos || n.find("warehouse") != std::string::npos ||
                   n.find("strongbox") != std::string::npos) {
            addRect(ent.x - 0.4, ent.y - 0.4, 0.8, 0.8, QPen(QColor("#B08850")), QBrush(QColor("#6B5233")), 2);
        } else {
            auto mit = machines.find(n);
            if (mit == machines.end()) continue;
            const MachineInfo& m = *mit->second;
            QRectF r((ent.x - m.width / 2.0) * tileSize, (ent.y - m.height / 2.0) * tileSize, m.width * tileSize, m.height * tileSize);
            bounds |= r;
            // Show what it makes; fall back to the machine's own icon.
            QPixmap pix;
            auto name = [&](const std::string& id) { return m_nameLookup ? m_nameLookup(id) : QString::fromStdString(id); };
            QString tip = name(m.id);
            IconCoords c;
            if (!ent.recipe.empty() && m_iconLookup && m_iconLookup(ent.recipe, c)) pix = icon(c.x, c.y, 64);
            if (!ent.recipe.empty()) tip = name(ent.recipe) + " (" + tip + ")";
            if (pix.isNull()) pix = icon(m.iconCoords.x, m.iconCoords.y, 64);
            auto* item = new MachineGraphicsItem(r, machineColor(m.category), pix);
            item->setToolTip(tip);
            m_scene->addItem(item);
        }
    }

    m_layoutRect = bounds;
    const double pad = 8 * tileSize;
    QRectF scene = bounds.isNull() ? QRectF(-pad, -pad, 2 * pad, 2 * pad) : bounds.adjusted(-pad, -pad, pad, pad);
    // Keep room to pan past the edges when zoomed in.
    setSceneRect(scene.adjusted(-scene.width(), -scene.height(), scene.width(), scene.height()));
    resetCachedContent();
    if (fit) fitToLayout();
}

void BlueprintView::fitToLayout() {
    if (m_layoutRect.isNull()) return;
    fitInView(m_layoutRect.adjusted(-kTile, -kTile, kTile, kTile), Qt::KeepAspectRatio);
    resetCachedContent();
    m_autoFit = true;
}

void BlueprintView::resizeEvent(QResizeEvent *event) {
    QGraphicsView::resizeEvent(event);
    if (m_autoFit) fitToLayout();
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
    const double factor = event->angleDelta().y() > 0 ? 1.15 : 1.0 / 1.15;
    const double s = transform().m11() * factor;
    if (s < 0.005 || s > 8.0) return;
    m_autoFit = false;
    scale(factor, factor);
    resetCachedContent();
}

void BlueprintView::keyPressEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_F || event->key() == Qt::Key_Home) {
        fitToLayout();
        return;
    }
    QGraphicsView::keyPressEvent(event);
}

void BlueprintView::mouseDoubleClickEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton) {
        fitToLayout();
        return;
    }
    QGraphicsView::mouseDoubleClickEvent(event);
}

void BlueprintView::mousePressEvent(QMouseEvent *event) {
    m_autoFit = false;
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
