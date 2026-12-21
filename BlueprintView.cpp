#include "BlueprintView.h"
#include <QWheelEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPen>
#include <QScrollBar>
#include <QFrame>
#include <QLabel>
#include <QListWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QDir>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include "MachineGraphicsItem.h"

namespace {
constexpr int kTile = 32;

QString findFactorioDataDir() {
    QStringList cands;
    QString env = qEnvironmentVariable("FBPG_FACTORIO_DATA");
    if (!env.isEmpty()) cands << env;
    cands << "E:/SteamLibrary/steamapps/common/Factorio/data"
          << "D:/SteamLibrary/steamapps/common/Factorio/data"
          << "C:/Program Files (x86)/Steam/steamapps/common/Factorio/data"
          << "C:/Program Files/Steam/steamapps/common/Factorio/data"
          << "C:/Program Files/Factorio/data";
    for (const QString& d : cands) {
        if (QDir(d + "/base/graphics/entity").exists()) return d;
    }
    return {};
}

int pipeBit(int dx, int dy) {
    if (dy == -1 && dx == 0) return 1; // North
    if (dx == 1 && dy == 0)  return 2; // East
    if (dy == 1 && dx == 0)  return 4; // South
    if (dx == -1 && dy == 0) return 8; // West
    return 0;
}

QString pipeFilenameForMask(int mask) {
    switch (mask) {
        case 0:  return "pipe-straight-vertical-single.png";
        case 1:  return "pipe-ending-up.png";
        case 2:  return "pipe-ending-right.png";
        case 4:  return "pipe-ending-down.png";
        case 8:  return "pipe-ending-left.png";
        case 5:  return "pipe-straight-vertical.png";
        case 10: return "pipe-straight-horizontal.png";
        case 3:  return "pipe-corner-up-right.png";
        case 9:  return "pipe-corner-up-left.png";
        case 6:  return "pipe-corner-down-right.png";
        case 12: return "pipe-corner-down-left.png";
        case 11: return "pipe-t-up.png";
        case 14: return "pipe-t-down.png";
        case 7:  return "pipe-t-right.png";
        case 13: return "pipe-t-left.png";
        case 15: return "pipe-cross.png";
        default: return "pipe-cross.png";
    }
}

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

// Load / capacity: green, yellow at 75%, red at 100%.
QColor loadColor(double r) {
    struct Stop { double at; int r, g, b; };
    static const Stop stops[] = {{0.0, 63, 163, 77}, {0.75, 224, 194, 58}, {1.0, 226, 87, 76}};
    if (r >= 1.0) return QColor(226, 87, 76);
    r = std::max(0.0, r);
    for (int i = 1; i < 3; ++i) {
        if (r > stops[i].at) continue;
        const Stop &a = stops[i - 1], &b = stops[i];
        const double t = (r - a.at) / (b.at - a.at);
        return QColor(int(a.r + (b.r - a.r) * t), int(a.g + (b.g - a.g) * t), int(a.b + (b.b - a.b) * t));
    }
    return QColor(226, 87, 76);
}
const QColor kOver("#FF3B30");
const char* kPanelStyle = "background: rgba(28, 30, 34, 225); color: #D8DCE2; border: 1px solid #3A3E45; border-radius: 4px;";

QString rateText(double v) { return QString::number(v, 'g', v < 10 ? 2 : 3); }

// Colour key of the load overlay.
class LoadLegend : public QWidget {
public:
    explicit LoadLegend(QWidget* parent) : QWidget(parent) {
        setFixedSize(250, 126);
        setAttribute(Qt::WA_TransparentForMouseEvents);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QColor("#3A3E45"));
        p.setBrush(QColor(28, 30, 34, 225));
        p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 4, 4);
        p.setPen(QColor("#D8DCE2"));
        QFont f = font();
        f.setBold(true);
        p.setFont(f);
        p.drawText(QRect(10, 6, width() - 20, 16), Qt::AlignLeft | Qt::AlignVCenter, QString::fromUtf8("Load / capacity: belts ■  pipes ●"));
        p.setFont(font());
        // Gradient bar 0..100%
        const QRect bar(10, 26, width() - 20, 10);
        for (int x = 0; x < bar.width(); ++x) {
            p.setPen(loadColor(double(x) / (bar.width() - 1)));
            p.drawLine(bar.left() + x, bar.top(), bar.left() + x, bar.bottom());
        }
        p.setPen(QColor("#9AA0A8"));
        p.drawText(QRect(bar.left(), bar.bottom() + 2, 40, 14), Qt::AlignLeft, "0%");
        p.drawText(QRect(bar.left() + bar.width() * 3 / 4 - 20, bar.bottom() + 2, 40, 14), Qt::AlignHCenter, "75%");
        p.drawText(QRect(bar.right() - 40, bar.bottom() + 2, 40, 14), Qt::AlignRight, "100%");
        // Over capacity: hatched, flashing
        const QRect over(10, 58, 22, 14);
        p.fillRect(over, kOver);
        p.fillRect(over, QBrush(QColor(20, 0, 0, 200), Qt::BDiagPattern));
        p.setPen(QColor("#D8DCE2"));
        p.drawText(QRect(40, 58, width() - 50, 14), Qt::AlignLeft | Qt::AlignVCenter, "over capacity (flashes)");
        // Machines
        const QRect m(10, 80, 22, 28);
        p.setPen(QPen(QColor("#34507E").lighter(150), 1.5));
        p.setBrush(QColor("#34507E"));
        p.drawRoundedRect(m, 3, 3);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(10, 11, 13, 85));
        p.drawRoundedRect(m, 3, 3);
        p.setBrush(QColor("#15171A"));
        p.drawRect(m.left() + 2, m.bottom() - 5, m.width() - 4, 4);
        p.setBrush(QColor("#8FC3EA"));
        p.drawRect(m.left() + 2, m.bottom() - 5, (m.width() - 4) / 2, 4);
        p.setPen(QColor("#D8DCE2"));
        p.drawText(QRect(40, 78, width() - 46, 40), Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap,
                   "machines: bar and % = time busy\n(planned / built), idle share dimmed");
    }
};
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

    // Load overlay controls float over the top corners of the view.
    m_loadButton = new QToolButton(this);
    m_loadButton->setText("Load overlay");
    m_loadButton->setCheckable(true);
    m_loadButton->setEnabled(false);
    m_loadButton->setToolTip("Colour belts and pipes by estimated load / capacity and show how busy machines are (L)");
    m_loadButton->setStyleSheet(QString("QToolButton { %1 padding: 3px 8px; } "
                                        "QToolButton:checked { background: #34507E; border-color: #4FA3E8; } "
                                        "QToolButton:disabled { color: #6A7078; }").arg(kPanelStyle));
    connect(m_loadButton, &QToolButton::toggled, this, &BlueprintView::setLoadOverlay);
    m_factorioDataDir = findFactorioDataDir();
    m_spritesButton = new QToolButton(this);
    m_spritesButton->setText("Game sprites");
    m_spritesButton->setCheckable(true);
    m_spritesButton->setEnabled(!m_factorioDataDir.isEmpty());
    m_spritesButton->setToolTip(m_factorioDataDir.isEmpty()
        ? "Local Factorio graphics folder not found (set FBPG_FACTORIO_DATA)"
        : "Render base Factorio entity sprites loaded locally from your install (G)");
    m_spritesButton->setStyleSheet(QString("QToolButton { %1 padding: 3px 8px; } "
                                           "QToolButton:checked { background: #2E6B42; border-color: #65C47E; } "
                                           "QToolButton:disabled { color: #6A7078; }").arg(kPanelStyle));
    connect(m_spritesButton, &QToolButton::toggled, this, &BlueprintView::setGameSprites);
    m_legend = new LoadLegend(this);
    m_legend->hide();
    m_bottleneckPanel = new QFrame(this);
    m_bottleneckPanel->setObjectName("bottlenecks");
    m_bottleneckPanel->setStyleSheet(QString("QFrame#bottlenecks { %1 } QLabel { color: #D8DCE2; font-weight: bold; } "
                                             "QListWidget { background: transparent; color: #D8DCE2; border: none; } "
                                             "QListWidget::item { padding: 2px; } "
                                             "QListWidget::item:hover { background: #30343A; } "
                                             "QListWidget::item:selected { background: #34507E; }").arg(kPanelStyle));
    auto* bl = new QVBoxLayout(m_bottleneckPanel);
    bl->setContentsMargins(8, 6, 8, 6);
    bl->setSpacing(4);
    bl->addWidget(new QLabel("Bottlenecks (click to show)"));
    m_bottleneckList = new QListWidget();
    m_bottleneckList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_bottleneckList->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_bottleneckList->setFocusPolicy(Qt::NoFocus);
    bl->addWidget(m_bottleneckList);
    connect(m_bottleneckList, &QListWidget::itemClicked, this, [this](QListWidgetItem* it) {
        bool ok = false;
        int e = it->data(Qt::UserRole).toInt(&ok);
        if (ok && e >= 0) showBottleneck(e);
    });
    m_bottleneckPanel->setFixedWidth(330);
    m_bottleneckPanel->hide();
    m_flashTimer = new QTimer(this);
    m_flashTimer->setInterval(500);
    connect(m_flashTimer, &QTimer::timeout, this, [this] {
        m_flashDim = !m_flashDim;
        for (auto* it : m_overItems) it->setOpacity(m_flashDim ? 0.35 : 1.0);
    });
    placeOverlayWidgets();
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

QPixmap BlueprintView::loadRawSheet(const QString& relPath) {
    if (m_factorioDataDir.isEmpty()) return {};
    auto it = m_rawSheetCache.find(relPath);
    if (it != m_rawSheetCache.end()) return *it;
    QString full = m_factorioDataDir + "/base/graphics/entity/" + relPath;
    QPixmap pix;
    if (QFileInfo::exists(full)) pix.load(full);
    m_rawSheetCache.insert(relPath, pix);
    return pix;
}

QPixmap BlueprintView::spriteFor(const std::string& name, int dir, const std::string& ugType,
                                 int pipeMask, int wPx, int hPx) {
    if (!m_showGameSprites || m_factorioDataDir.isEmpty()) return {};
    const QString key = QString("%1|%2|%3|%4|%5x%6")
        .arg(QString::fromStdString(name)).arg(dir).arg(QString::fromStdString(ugType)).arg(pipeMask).arg(wPx).arg(hPx);
    auto it = m_entitySpriteCache.find(key);
    if (it != m_entitySpriteCache.end()) return *it;

    QPixmap out;
    auto cropScaled = [&](const QString& rel, const QRect& src, double rotateDeg = 0.0) {
        QPixmap sheet = loadRawSheet(rel);
        if (sheet.isNull()) return;
        QPixmap sub = src.isValid() ? sheet.copy(src) : sheet;
        if (rotateDeg != 0.0) {
            QTransform tr;
            tr.rotate(rotateDeg);
            sub = sub.transformed(tr, Qt::SmoothTransformation);
        }
        out = sub.scaled(wPx, hPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    };

    if (name == "transport-belt" || name == "fast-transport-belt" || name == "express-transport-belt") {
        // Rows: 0=East, 1=West, 2=North, 3=South (128x128 frames).
        int row = (dir == Direction::East) ? 0 : (dir == Direction::West) ? 1 : (dir == Direction::North) ? 2 : 3;
        cropScaled(QString::fromStdString(name + "/" + name + ".png"), QRect(0, row * 128, 128, 128));
    } else if (name == "underground-belt" || name == "fast-underground-belt" || name == "express-underground-belt") {
        // 4x4 grid of 192x192 frames: row 0 = output, row 1 = input; col = N/E/S/W.
        int row = (ugType == "input") ? 1 : 0;
        int col = (dir == Direction::North) ? 0 : (dir == Direction::East) ? 1 : (dir == Direction::South) ? 2 : 3;
        cropScaled(QString::fromStdString(name + "/" + name + "-structure.png"), QRect(col * 192 + 32, row * 192 + 32, 128, 128));
    } else if (name == "splitter" || name == "fast-splitter" || name == "express-splitter") {
        QString ds = (dir == Direction::North) ? "north" : (dir == Direction::East) ? "east"
                   : (dir == Direction::South) ? "south" : "west";
        QString rel = QString::fromStdString(name + "/" + name + "-") + ds + ".png";
        QPixmap sheet = loadRawSheet(rel);
        if (!sheet.isNull()) {
            // 8 cols x 4 rows (32 frames).
            int fw = sheet.width() / 8;
            int fh = sheet.height() / 4;
            out = sheet.copy(0, 0, fw, fh).scaled(wPx, hPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
    } else if (name == "pipe") {
        cropScaled("pipe/" + pipeFilenameForMask(pipeMask), QRect());
    } else if (name == "pipe-to-ground") {
        QString ds = (dir == Direction::North) ? "up" : (dir == Direction::East) ? "right"
                   : (dir == Direction::South) ? "down" : "left";
        cropScaled("pipe-to-ground/pipe-to-ground-" + ds + ".png", QRect());
    } else if (name == "inserter" || name == "fast-inserter" || name == "long-handed-inserter" || name == "bulk-inserter") {
        cropScaled(QString::fromStdString(name + "/" + name + "-platform.png"), QRect(0, 0, 105, 79), dir * 22.5);
    } else if (name == "assembling-machine-1" || name == "assembling-machine-2" || name == "assembling-machine-3") {
        cropScaled(QString::fromStdString(name + "/" + name + "-base.png"), QRect());
    } else if (name == "chemical-plant") {
        QString ds = (dir == Direction::North) ? "north" : (dir == Direction::East) ? "east"
                   : (dir == Direction::South) ? "south" : "west";
        cropScaled("chemical-plant/chemical-plant-" + ds + "-base.png", QRect());
    } else if (name == "electric-furnace" || name == "stone-furnace" || name == "steel-furnace" ||
               name == "solar-panel" || name == "accumulator" ||
               name == "steel-chest" || name == "iron-chest" || name == "wooden-chest") {
        cropScaled(QString::fromStdString(name + "/" + name + ".png"), QRect());
    } else if (name == "beacon") {
        cropScaled("beacon/beacon-bottom.png", QRect());
    } else if (name == "nuclear-reactor") {
        cropScaled("nuclear-reactor/reactor.png", QRect());
    } else if (name == "boiler") {
        cropScaled("boiler/boiler-N-idle.png", QRect());
    } else if (name == "small-electric-pole" || name == "medium-electric-pole" ||
               name == "big-electric-pole" || name == "substation") {
        QPixmap sheet = loadRawSheet(QString::fromStdString(name + "/" + name + ".png"));
        if (!sheet.isNull()) {
            int fw = sheet.width() / 4;
            out = sheet.copy(0, 0, fw, sheet.height()).scaled(wPx, hPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
    }

    m_entitySpriteCache.insert(key, out);
    return out;
}

void BlueprintView::setGameSprites(bool on) {
    if (m_factorioDataDir.isEmpty()) on = false;
    if (on == m_showGameSprites) return;
    m_showGameSprites = on;
    {
        QSignalBlocker b(m_spritesButton);
        m_spritesButton->setChecked(on);
    }
    if (!m_layout.entities.empty()) setGridAndEntities(m_layout, false);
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
    // The scene owns the overlay items; drop the pointers before clearing it.
    m_overlayItems.clear();
    m_overItems.clear();
    m_machineItems.clear();
    m_marker = nullptr;
    m_flashTimer->stop();
    m_scene->clear();
    m_layout = layoutInfo;
    m_load.reset();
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

    // Precompute 4-bit neighbor connectivity for pipe auto-tiling when game sprites are active.
    QSet<quint64> pipeTiles;
    auto tileKey = [](int tx, int ty) -> quint64 {
        return (quint64(quint32(tx)) << 32) | quint64(quint32(ty));
    };
    if (m_showGameSprites) {
        for (const auto& ent : layoutInfo.entities) {
            if (ent.name.find("pipe") != std::string::npos) {
                pipeTiles.insert(tileKey(static_cast<int>(std::floor(ent.x)), static_cast<int>(std::floor(ent.y))));
            }
        }
    }
    auto addSprite = [&](const QPixmap& pix, double cx, double cy, double z, const QString& tip = {}) -> bool {
        if (pix.isNull()) return false;
        auto* item = m_scene->addPixmap(pix);
        item->setPos(cx * tileSize - pix.width() / 2.0, cy * tileSize - pix.height() / 2.0);
        item->setZValue(z);
        item->setTransformationMode(Qt::SmoothTransformation);
        if (!tip.isEmpty()) item->setToolTip(tip);
        return true;
    };

    for (size_t ei = 0; ei < layoutInfo.entities.size(); ++ei) {
        const BlueprintEntity& ent = layoutInfo.entities[ei];
        // Match by substring so belts/inserters chosen in Settings
        // (fast-transport-belt, bulk-inserter, ...) are drawn too.
        const std::string& n = ent.name;
        grow(ent.x - 0.5, ent.y - 0.5, 1, 1);
        if (n.find("inserter") != std::string::npos) {
            if (!addSprite(spriteFor(n, ent.direction, "", 0, tileSize, tileSize), ent.x, ent.y, 2)) {
                QColor c = n.find("long-handed") != std::string::npos ? QColor("#C8463F")
                         : n.find("fast") != std::string::npos ? QColor("#3F8FD0")
                         : n.find("bulk") != std::string::npos || n.find("stack") != std::string::npos ? QColor("#5FAF5A")
                                                                                                      : QColor("#D9B23A");
                addRect(ent.x - 0.32, ent.y - 0.32, 0.64, 0.64, QPen(kBorder), QBrush(c), 2);
            }
        } else if (n.find("splitter") != std::string::npos) {
            // 1 tile along the flow, 2 tiles across it.
            bool horizontal = (ent.direction == Direction::East || ent.direction == Direction::West);
            double w = horizontal ? 1.0 : 2.0, h = horizontal ? 2.0 : 1.0;
            if (!addSprite(spriteFor(n, ent.direction, "", 0, static_cast<int>(w * tileSize), static_cast<int>(h * tileSize)), ent.x, ent.y, 1)) {
                addRect(ent.x - w / 2, ent.y - h / 2, w, h, QPen(tierColor(n), 1.5), QBrush(QColor("#3A3E45")), 1);
                addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, tierColor(n));
            }
        } else if (n.find("underground-belt") != std::string::npos) {
            if (!addSprite(spriteFor(n, ent.direction, ent.undergroundType, 0, tileSize, tileSize), ent.x, ent.y, 1)) {
                bool entrance = (ent.undergroundType == "input");
                addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(kBorder), QBrush(QColor(entrance ? "#4A3A28" : "#5A4630")), 1);
                addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, tierColor(n));
            }
        } else if (n.find("transport-belt") != std::string::npos) {
            if (!addSprite(spriteFor(n, ent.direction, "", 0, tileSize, tileSize), ent.x, ent.y, 1)) {
                addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(kBorder), QBrush(QColor("#34373D")), 1);
                addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, tierColor(n));
            }
            // Item icons on belts that start a line.
            if (ent.beltIcons.size() == 1) {
                addIcon(ent.beltIcons[0], ent.x - 0.25, ent.y - 0.25, 0.5, 3);
            } else if (ent.beltIcons.size() >= 2) {
                addIcon(ent.beltIcons[0], ent.x - 0.5, ent.y - 0.25, 0.5, 3);
                addIcon(ent.beltIcons[1], ent.x, ent.y - 0.25, 0.5, 3);
            }
        } else if (n.find("pipe") != std::string::npos) {
            bool toGround = n.find("to-ground") != std::string::npos;
            int mask = 0;
            if (m_showGameSprites && !toGround) {
                int tx = static_cast<int>(std::floor(ent.x)), ty = static_cast<int>(std::floor(ent.y));
                for (int d : {0, 1, 2, 3}) {
                    static constexpr int kdx[4] = {0, 1, 0, -1}, kdy[4] = {-1, 0, 1, 0};
                    if (pipeTiles.contains(tileKey(tx + kdx[d], ty + kdy[d]))) mask |= pipeBit(kdx[d], kdy[d]);
                }
            }
            if (!addSprite(spriteFor(n, ent.direction, "", mask, tileSize, tileSize), ent.x, ent.y, 1)) {
                auto* pipe = addRect(ent.x - 0.3, ent.y - 0.3, 0.6, 0.6, QPen(QColor("#163B57")),
                                     QBrush(QColor(toGround ? "#24668F" : "#3D8FD1")), 1);
                (void)pipe;
                if (toGround) addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, QColor("#BFE3FF"));
            }
        } else if (n.find("electric-pole") != std::string::npos || n.find("substation") != std::string::npos ||
                   n.find("pylon") != std::string::npos) {
            double half = (n.find("medium") != std::string::npos || n.find("small") != std::string::npos) ? 0.35 : 0.85;
            grow(ent.x - half, ent.y - half, 2 * half, 2 * half);
            double sz = (half < 0.5 ? 1.2 : 2.0) * tileSize;
            if (!addSprite(spriteFor(n, ent.direction, "", 0, static_cast<int>(sz), static_cast<int>(sz)), ent.x, ent.y, 2)) {
                addRect(ent.x - half, ent.y - half, 2 * half, 2 * half, QPen(QColor("#F2C14E"), 2), QBrush(QColor("#6E6248")), 2);
            }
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
        } else if (n == "pump" || n == "kr-steel-pump") {
            // 1 x 2 along the flow
            bool horizontal = (ent.direction == Direction::East || ent.direction == Direction::West);
            double w = horizontal ? 2.0 : 1.0, h = horizontal ? 1.0 : 2.0;
            grow(ent.x - w / 2, ent.y - h / 2, w, h);
            addRect(ent.x - w / 2 + 0.1, ent.y - h / 2 + 0.1, w - 0.2, h - 0.2, QPen(QColor("#163B57")), QBrush(QColor("#2E6E9E")), 1);
            addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, QColor("#BFE3FF"));
        } else if (n == "constant-combinator") {
            addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(kBorder), QBrush(QColor("#5555AA")), 2);
        } else if (n.find("chest") != std::string::npos || n.find("warehouse") != std::string::npos ||
                   n.find("strongbox") != std::string::npos) {
            if (!addSprite(spriteFor(n, ent.direction, "", 0, tileSize, tileSize), ent.x, ent.y, 2)) {
                addRect(ent.x - 0.4, ent.y - 0.4, 0.8, 0.8, QPen(QColor("#B08850")), QBrush(QColor("#6B5233")), 2);
            }
        } else if (n.find("beacon") != std::string::npos) {
            double bw = 3.0, bh = 3.0;
            if (ei < layoutInfo.footprints.size()) {
                bw = layoutInfo.footprints[ei][2];
                bh = layoutInfo.footprints[ei][3];
            }
            QRectF r((ent.x - bw / 2.0) * tileSize, (ent.y - bh / 2.0) * tileSize, bw * tileSize, bh * tileSize);
            bounds |= r;
            QString tip = m_nameLookup ? m_nameLookup("item-" + n) : QString::fromStdString(n);
            for (const auto& [mn, mc] : ent.items)
                tip += QString("\n%1 × %2").arg(mc).arg(m_nameLookup ? m_nameLookup("item-" + mn) : QString::fromStdString(mn));
            if (!addSprite(spriteFor(n, ent.direction, "", 0, static_cast<int>(bw * tileSize), static_cast<int>(bh * tileSize)), ent.x, ent.y, 1, tip)) {
                QPixmap pix;
                IconCoords c;
                if (m_iconLookup && m_iconLookup("item-" + n, c)) pix = icon(c.x, c.y, 64);
                auto* item = new MachineGraphicsItem(r, QColor("#2D6B73"), pix);
                item->setToolTip(tip);
                m_scene->addItem(item);
            }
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
            for (const auto& [mn, mc] : ent.items)
                tip += QString("\n%1 × %2").arg(mc).arg(name("item-" + mn));
            if (pix.isNull()) pix = icon(m.iconCoords.x, m.iconCoords.y, 64);
            QPixmap sp = (!m_showLoad) ? spriteFor(n, ent.direction, "", 0, static_cast<int>(m.width * tileSize), static_cast<int>(m.height * tileSize)) : QPixmap();
            if (!sp.isNull()) {
                addSprite(sp, ent.x, ent.y, 1, tip);
                if (!pix.isNull()) {
                    double isz = std::min(m.width, m.height) * 0.42;
                    auto* ico = m_scene->addPixmap(pix.scaled(static_cast<int>(isz * tileSize), static_cast<int>(isz * tileSize),
                                                              Qt::KeepAspectRatio, Qt::SmoothTransformation));
                    ico->setPos((ent.x - isz / 2.0) * tileSize, (ent.y - isz / 2.0) * tileSize);
                    ico->setZValue(3);
                    ico->setToolTip(tip);
                }
            } else {
                auto* item = new MachineGraphicsItem(r, machineColor(m.category), pix);
                item->setToolTip(tip);
                item->setData(0, tip); // tooltip without the load line
                m_scene->addItem(item);
                m_machineItems.push_back({static_cast<int>(ei), item});
            }
        }
    }

    m_layoutRect = bounds;
    const double pad = 8 * tileSize;
    QRectF scene = bounds.isNull() ? QRectF(-pad, -pad, 2 * pad, 2 * pad) : bounds.adjusted(-pad, -pad, pad, pad);
    // Keep room to pan past the edges when zoomed in.
    setSceneRect(scene.adjusted(-scene.width(), -scene.height(), scene.width(), scene.height()));
    resetCachedContent();
    if (fit) fitToLayout();
    m_loadButton->setEnabled(m_loadAnalyzer && !layoutInfo.entities.empty());
    if (m_showLoad) applyLoadOverlay();
    else m_bottleneckPanel->hide();
}

void BlueprintView::setLoadAnalyzer(std::function<LoadReport(const LayoutInfo&)> analyzer) {
    m_loadAnalyzer = std::move(analyzer);
    m_load.reset();
    m_loadButton->setEnabled(m_loadAnalyzer && !m_layout.entities.empty());
}

void BlueprintView::setLoadOverlay(bool on) {
    if (on == m_showLoad) return;
    m_showLoad = on;
    {
        QSignalBlocker b(m_loadButton);
        m_loadButton->setChecked(on);
    }
    if (m_showGameSprites && !m_layout.entities.empty()) {
        setGridAndEntities(m_layout, false);
        return;
    }
    if (on) applyLoadOverlay();
    else clearLoadOverlay();
}

void BlueprintView::clearLoadOverlay() {
    m_flashTimer->stop();
    for (auto* it : m_overlayItems) {
        m_scene->removeItem(it);
        delete it;
    }
    m_overlayItems.clear();
    m_overItems.clear();
    if (m_marker) {
        m_scene->removeItem(m_marker);
        delete m_marker;
        m_marker = nullptr;
    }
    for (auto& [e, item] : m_machineItems) {
        item->setUtilisation(-1);
        item->setToolTip(item->data(0).toString());
    }
    m_legend->hide();
    m_bottleneckPanel->hide();
}

void BlueprintView::applyLoadOverlay() {
    clearLoadOverlay();
    if (!m_loadAnalyzer || m_layout.entities.empty()) return;
    if (!m_load) m_load = std::make_unique<LoadReport>(m_loadAnalyzer(m_layout));
    const LoadReport& rep = *m_load;
    auto name = [&](const std::string& id) { return m_nameLookup ? m_nameLookup(id) : QString::fromStdString(id); };
    auto itemsText = [&](const LoadEntry& le) {
        QStringList names;
        for (const auto& it : le.items) names << name(it);
        return names.isEmpty() ? QString(le.fluid ? "no fluid" : "nothing") : names.join(" + ");
    };
    auto tipText = [&](const LoadEntry& le) {
        const BlueprintEntity& ent = m_layout.entities[le.entity];
        return QString("%1\n~%2/s of %3/s (%4%)\n%5 at %6, %7")
            .arg(itemsText(le), rateText(le.flow), rateText(le.cap))
            .arg(qRound(le.ratio() * 100))
            .arg(QString::fromStdString(ent.name))
            .arg(le.x)
            .arg(le.y);
    };
    auto add = [&](const LoadEntry& le) {
        const BlueprintEntity& ent = m_layout.entities[le.entity];
        const std::string& n = ent.name;
        const bool horizontal = ent.direction == Direction::East || ent.direction == Direction::West;
        double w = 1, h = 1, inset = 0.06;
        if (n.find("splitter") != std::string::npos) (horizontal ? h : w) = 2;
        else if (n == "pump" || n == "kr-steel-pump") (horizontal ? w : h) = 2;
        else if (le.fluid) inset = 0.16; // pipes: round, to tell them from belts
        const QRectF r((ent.x - w / 2 + inset) * kTile, (ent.y - h / 2 + inset) * kTile, (w - 2 * inset) * kTile,
                       (h - 2 * inset) * kTile);
        const double ratio = le.ratio();
        QColor c = ratio > 1.0 + 1e-3 ? kOver : loadColor(ratio);
        c.setAlpha(205);
        const bool round = le.fluid && w == 1 && h == 1;
        QAbstractGraphicsShapeItem* item = round ? static_cast<QAbstractGraphicsShapeItem*>(m_scene->addEllipse(r, QPen(QColor("#BFE3FF"), 1.5), QBrush(c)))
                                                 : m_scene->addRect(r, Qt::NoPen, QBrush(c));
        item->setZValue(1.5); // above the belt, under its arrow
        item->setToolTip(tipText(le));
        m_overlayItems.push_back(item);
        if (ratio > 1.0 + 1e-3) {
            const QBrush hb(QColor(20, 0, 0, 200), Qt::BDiagPattern);
            QAbstractGraphicsShapeItem* hatch = round ? static_cast<QAbstractGraphicsShapeItem*>(m_scene->addEllipse(r, QPen(QColor("#2A0000"), 0), hb))
                                                      : m_scene->addRect(r, QPen(QColor("#2A0000"), 0), hb);
            hatch->setZValue(1.6);
            hatch->setToolTip(item->toolTip());
            m_overlayItems.push_back(hatch);
            m_overItems.push_back(item);
            m_overItems.push_back(hatch);
        }
    };
    for (const auto& le : rep.belts) add(le);
    for (const auto& le : rep.pipes) add(le);

    std::unordered_map<int, const MachineLoad*> use;
    for (const auto& m : rep.machines) use[m.entity] = &m;
    for (auto& [e, item] : m_machineItems) {
        auto it = use.find(e);
        if (it == use.end()) continue;
        const MachineLoad& m = *it->second;
        item->setUtilisation(m.use());
        QString line = m.planned < 0 ? QString("\nBusy: not in the plan")
                                     : QString("\nBusy ~%1% (%2 machines needed, %3 built)")
                                           .arg(qRound(m.use() * 100))
                                           .arg(m.planned, 0, 'f', 2)
                                           .arg(m.built);
        item->setToolTip(item->data(0).toString() + line);
    }

    // Worst spots
    m_bottleneckList->clear();
    const auto worst = rep.bottlenecks(0.9, 8);
    for (const auto& le : worst) {
        auto* it = new QListWidgetItem(QString("%1%  %2  ~%3 of %4/s")
                                           .arg(qRound(le.ratio() * 100), 3)
                                           .arg(itemsText(le), rateText(le.flow), rateText(le.cap)));
        it->setForeground(le.ratio() > 1.0 + 1e-3 ? QColor("#FF6B60") : loadColor(le.ratio()).lighter(115));
        it->setData(Qt::UserRole, le.entity);
        it->setToolTip(tipText(le));
        m_bottleneckList->addItem(it);
    }
    if (worst.empty()) {
        auto* it = new QListWidgetItem("No belt or pipe above 90% of capacity");
        it->setData(Qt::UserRole, -1);
        it->setForeground(QColor("#9AA0A8"));
        m_bottleneckList->addItem(it);
    }
    const int rows = m_bottleneckList->count();
    m_bottleneckList->setFixedHeight(rows * (m_bottleneckList->sizeHintForRow(0) + 1) + 4);
    m_bottleneckPanel->adjustSize();
    m_legend->show();
    m_bottleneckPanel->show();
    placeOverlayWidgets();
    m_legend->raise();
    m_bottleneckPanel->raise();
    m_flashDim = false;
    if (!m_overItems.empty()) m_flashTimer->start();
}

void BlueprintView::showBottleneck(int entity) {
    if (entity < 0 || entity >= static_cast<int>(m_layout.entities.size())) return;
    const BlueprintEntity& e = m_layout.entities[entity];
    const QPointF c(e.x * kTile, e.y * kTile);
    m_autoFit = false;
    // Zoom in far enough to see the tiles.
    const double s = transform().m11();
    if (s * kTile < 12) {
        const double f = 12.0 / (s * kTile);
        scale(f, f);
    }
    centerOn(c);
    if (m_marker) {
        m_scene->removeItem(m_marker);
        delete m_marker;
    }
    auto* ring = m_scene->addEllipse(c.x() - 2.5 * kTile, c.y() - 2.5 * kTile, 5 * kTile, 5 * kTile,
                                     QPen(QColor("#FFFFFF"), 3, Qt::DashLine), Qt::NoBrush);
    ring->setZValue(10);
    m_marker = ring;
    resetCachedContent();
}

void BlueprintView::placeOverlayWidgets() {
    const QRect vg = viewport()->geometry();
    m_loadButton->adjustSize();
    m_loadButton->move(vg.left() + 8, vg.top() + 8);
    m_loadButton->raise();
    m_spritesButton->adjustSize();
    m_spritesButton->move(m_loadButton->geometry().right() + 6, vg.top() + 8);
    m_spritesButton->raise();
    m_legend->move(vg.left() + 8, vg.top() + 8 + m_loadButton->height() + 6);
    m_bottleneckPanel->move(vg.right() - m_bottleneckPanel->width() - 8, vg.top() + 8);
}

void BlueprintView::fitToLayout() {
    if (m_layoutRect.isNull()) return;
    fitInView(m_layoutRect.adjusted(-kTile, -kTile, kTile, kTile), Qt::KeepAspectRatio);
    resetCachedContent();
    m_autoFit = true;
}

void BlueprintView::resizeEvent(QResizeEvent *event) {
    QGraphicsView::resizeEvent(event);
    placeOverlayWidgets();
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
    if (event->key() == Qt::Key_L && m_loadButton->isEnabled()) {
        setLoadOverlay(!m_showLoad);
        return;
    }
    if (event->key() == Qt::Key_G && m_spritesButton->isEnabled()) {
        setGameSprites(!m_showGameSprites);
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
