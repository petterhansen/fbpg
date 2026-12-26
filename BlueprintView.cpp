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
#include <QStandardPaths>
#include <QCoreApplication>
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

QString findModsDir() {
    QString env = qEnvironmentVariable("FBPG_FACTORIO_MODS");
    if (!env.isEmpty() && QDir(env).exists()) return env;
    QString appData = qEnvironmentVariable("APPDATA");
    if (!appData.isEmpty() && QDir(appData + "/Factorio/mods").exists()) return appData + "/Factorio/mods";
    return {};
}

QString findManifestPath(const QString& dataDir) {
    QStringList cands;
    if (!dataDir.isEmpty()) cands << QDir(dataDir).filePath("sprite-manifest.json");
    cands << QCoreApplication::applicationDirPath() + "/../../game-json/sprite-manifest.json"
          << QCoreApplication::applicationDirPath() + "/game-json/sprite-manifest.json"
          << "game-json/sprite-manifest.json";
    for (const QString& p : cands) {
        if (QFileInfo::exists(p)) return p;
    }
    return {};
}

const char* dirNameOf(int dir) {
    switch (dir) {
        case Direction::North: return "north";
        case Direction::East:  return "east";
        case Direction::South: return "south";
        case Direction::West:  return "west";
        default:               return "north";
    }
}

int pipeBit(int dx, int dy) {
    if (dy == -1 && dx == 0) return 1; // North
    if (dx == 1 && dy == 0)  return 2; // East
    if (dy == 1 && dx == 0)  return 4; // South
    if (dx == -1 && dy == 0) return 8; // West
    return 0;
}

// Belt tiers by tier keyword: yellow, red, blue, green, purple.
QColor tierColor(const std::string& name) {
    if (name.find("superior") != std::string::npos || name.find("deep-space") != std::string::npos) return QColor("#B57BE8");
    if (name.find("advanced") != std::string::npos || name.find("turbo") != std::string::npos) return QColor("#5FC46A");
    if (name.find("express") != std::string::npos) return QColor("#4FA3E8");
    if (name.find("fast") != std::string::npos) return QColor("#E2574C");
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
    setViewportUpdateMode(QGraphicsView::FullViewportUpdate);
    setCacheMode(QGraphicsView::CacheNone);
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

void BlueprintView::setDataDir(const QString& dir) {
    m_dataDir = dir;
    m_spriteSheet = QPixmap();
    m_iconCache.clear();
    if (const QString sheet = QDir(dir).filePath("icons.png"); QFileInfo::exists(sheet)) loadSpritesheet(sheet);
    m_spriteInitTried = false;
    if (m_showGameSprites && !ensureSpriteLoader()) setGameSprites(false);
}

bool BlueprintView::ensureSpriteLoader() {
    if (m_spriteInitTried) return m_spriteLoader.isReady();
    m_spriteInitTried = true;
    QString manifest = findManifestPath(m_dataDir);
    if (manifest.isEmpty() || m_factorioDataDir.isEmpty()) return false;
    return m_spriteLoader.init(manifest, m_factorioDataDir, findModsDir());
}

void BlueprintView::setGameSprites(bool on) {
    if (on && !ensureSpriteLoader()) on = false;
    if (on == m_showGameSprites) {
        QSignalBlocker b(m_spritesButton);
        m_spritesButton->setChecked(on);
        return;
    }
    m_showGameSprites = on;
    {
        QSignalBlocker b(m_spritesButton);
        m_spritesButton->setChecked(on);
    }
    if (!m_layout.entities.empty()) setGridAndEntities(m_layout, false);
}

void BlueprintView::drawBackground(QPainter* painter, const QRectF& rect) {
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, false);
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
    painter->restore();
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

    // Precompute neighbor connectivity for pipe auto-tiling and belt curves when game sprites are active.
    QSet<quint64> plainPipeTiles;
    QHash<quint64, int> ptgDirAt;
    QHash<quint64, int> beltFlowAt;
    auto tileKey = [](int tx, int ty) -> quint64 {
        return (quint64(quint32(tx)) << 32) | quint64(quint32(ty));
    };
    auto stepOfDir = [](int dir, int& dx, int& dy) {
        dx = (dir == Direction::East) ? 1 : (dir == Direction::West) ? -1 : 0;
        dy = (dir == Direction::South) ? 1 : (dir == Direction::North) ? -1 : 0;
    };
    if (m_showGameSprites && !m_showLoad) {
        for (const auto& ent : layoutInfo.entities) {
            int tx = static_cast<int>(std::floor(ent.x)), ty = static_cast<int>(std::floor(ent.y));
            if (ent.name.find("pipe-to-ground") != std::string::npos) {
                ptgDirAt.insert(tileKey(tx, ty), ent.direction);
            } else if (ent.name.find("pipe") != std::string::npos) {
                plainPipeTiles.insert(tileKey(tx, ty));
            } else if (ent.name.find("transport-belt") != std::string::npos ||
                       ent.name.find("underground-belt") != std::string::npos) {
                beltFlowAt.insert(tileKey(tx, ty), ent.direction);
            } else if (ent.name.find("splitter") != std::string::npos) {
                beltFlowAt.insert(tileKey(tx, ty), ent.direction);
                if (ent.direction == Direction::East || ent.direction == Direction::West) {
                    beltFlowAt.insert(tileKey(tx, static_cast<int>(std::floor(ent.y - 0.5))), ent.direction);
                    beltFlowAt.insert(tileKey(tx, static_cast<int>(std::floor(ent.y + 0.5))), ent.direction);
                } else {
                    beltFlowAt.insert(tileKey(static_cast<int>(std::floor(ent.x - 0.5)), ty), ent.direction);
                    beltFlowAt.insert(tileKey(static_cast<int>(std::floor(ent.x + 0.5)), ty), ent.direction);
                }
            }
        }
    }
    auto addEntityLayers = [&](const BlueprintEntity& ent, const std::string& variant, double zBase, const QString& tip = {}) -> bool {
        if (!m_showGameSprites || m_showLoad || !m_spriteLoader.isReady()) return false;
        auto layers = m_spriteLoader.layersFor(ent.name, variant, tileSize);
        if (layers.empty()) return false;
        for (size_t li = 0; li < layers.size(); ++li) {
            const auto& lay = layers[li];
            auto* item = m_scene->addPixmap(lay.pixmap);
            item->setPos((ent.x + lay.shiftX - lay.widthTiles / 2.0) * tileSize,
                         (ent.y + lay.shiftY - lay.heightTiles / 2.0) * tileSize);
            item->setZValue(zBase + li * 0.01);
            item->setTransformationMode(Qt::SmoothTransformation);
            if (!tip.isEmpty()) item->setToolTip(tip);
        }
        return true;
    };

    for (size_t ei = 0; ei < layoutInfo.entities.size(); ++ei) {
        const BlueprintEntity& ent = layoutInfo.entities[ei];
        // Match by substring so belts/inserters chosen in Settings
        // (fast-transport-belt, bulk-inserter, ...) are drawn too.
        const std::string& n = ent.name;
        const std::string dName = dirNameOf(ent.direction);
        grow(ent.x - 0.5, ent.y - 0.5, 1, 1);
        if (n.find("inserter") != std::string::npos) {
            if (!addEntityLayers(ent, "default", 2.0)) {
                QColor c = n.find("long-handed") != std::string::npos ? QColor("#B565C9") // not the red of fast belts
                         : n.find("fast") != std::string::npos ? QColor("#3F8FD0")
                         : n.find("bulk") != std::string::npos || n.find("stack") != std::string::npos ? QColor("#5FAF5A")
                                                                                                      : QColor("#D9B23A");
                addRect(ent.x - 0.32, ent.y - 0.32, 0.64, 0.64, QPen(kBorder), QBrush(c), 2);
            } else if (m_showGameSprites && !m_showLoad) {
                auto handLayers = m_spriteLoader.layersFor(ent.name, "hand", tileSize);
                for (size_t li = 0; li < handLayers.size(); ++li) {
                    const auto& lay = handLayers[li];
                    // Hand PNG points straight up (-Y); rotate around the inserter center toward pickup direction.
                    QTransform tr;
                    tr.rotate(ent.direction * 22.5);
                    QPixmap rot = lay.pixmap.transformed(tr, Qt::SmoothTransformation);
                    double reachTiles = (li == 0 ? 0.25 : 0.50);
                    double rx = 0.0, ry = -reachTiles;
                    if (ent.direction == Direction::East)       { rx = reachTiles;  ry = 0.0; }
                    else if (ent.direction == Direction::South) { rx = 0.0;         ry = reachTiles; }
                    else if (ent.direction == Direction::West)  { rx = -reachTiles; ry = 0.0; }
                    auto* item = m_scene->addPixmap(rot);
                    item->setPos((ent.x + rx) * tileSize - rot.width() / 2.0,
                                 (ent.y + ry) * tileSize - rot.height() / 2.0);
                    item->setZValue(2.2 + li * 0.01);
                    item->setTransformationMode(Qt::SmoothTransformation);
                }
            }
        } else if (n.find("splitter") != std::string::npos) {
            // 1 tile along the flow, 2 tiles across it.
            bool horizontal = (ent.direction == Direction::East || ent.direction == Direction::West);
            double w = horizontal ? 1.0 : 2.0, h = horizontal ? 2.0 : 1.0;
            if (!addEntityLayers(ent, dName, 1.0)) {
                addRect(ent.x - w / 2, ent.y - h / 2, w, h, QPen(tierColor(n), 1.5), QBrush(QColor("#3A3E45")), 1);
                addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, tierColor(n));
            }
        } else if (n.find("underground-belt") != std::string::npos) {
            std::string ugVar = (ent.undergroundType == "input" ? "in_" : "out_") + dName;
            if (!addEntityLayers(ent, ugVar, 1.0)) {
                bool entrance = (ent.undergroundType == "input");
                addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(kBorder), QBrush(QColor(entrance ? "#4A3A28" : "#5A4630")), 1);
                addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, tierColor(n));
            }
        } else if (n.find("transport-belt") != std::string::npos) {
            std::string bVar = dName;
            if (m_showGameSprites && !m_showLoad) {
                int tx = static_cast<int>(std::floor(ent.x)), ty = static_cast<int>(std::floor(ent.y));
                int backDir = (ent.direction + 8) % 16;
                int bdx = 0, bdy = 0;
                stepOfDir(backDir, bdx, bdy);
                auto fedFrom = [&](int sideDir) {
                    int sdx = 0, sdy = 0;
                    stepOfDir(sideDir, sdx, sdy);
                    auto it = beltFlowAt.find(tileKey(tx + sdx, ty + sdy));
                    return it != beltFlowAt.end() && it.value() == (sideDir + 8) % 16;
                };
                if (!fedFrom(backDir)) {
                    int leftDir = (ent.direction + 12) % 16;
                    int rightDir = (ent.direction + 4) % 16;
                    bool fL = fedFrom(leftDir), fR = fedFrom(rightDir);
                    if (fL && !fR) {
                        bVar = std::string(dirNameOf(leftDir)) + "_to_" + dName;
                    } else if (fR && !fL) {
                        bVar = std::string(dirNameOf(rightDir)) + "_to_" + dName;
                    }
                }
            }
            if (!addEntityLayers(ent, bVar, 1.0)) {
                addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(kBorder), QBrush(QColor("#34373D")), 1);
                addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, tierColor(n));
            }
            // Item icons on belts that start a line (schematic mode only).
            if (!m_showGameSprites || m_showLoad) {
                if (ent.beltIcons.size() == 1) {
                    addIcon(ent.beltIcons[0], ent.x - 0.25, ent.y - 0.25, 0.5, 3);
                } else if (ent.beltIcons.size() >= 2) {
                    addIcon(ent.beltIcons[0], ent.x - 0.5, ent.y - 0.25, 0.5, 3);
                    addIcon(ent.beltIcons[1], ent.x, ent.y - 0.25, 0.5, 3);
                }
            }
        } else if (n.find("pipe") != std::string::npos) {
            bool toGround = n.find("to-ground") != std::string::npos;
            std::string pVar = dName;
            if (!toGround && m_showGameSprites && !m_showLoad) {
                int mask = 0;
                int tx = static_cast<int>(std::floor(ent.x)), ty = static_cast<int>(std::floor(ent.y));
                static constexpr int kdx[4] = {0, 1, 0, -1}, kdy[4] = {-1, 0, 1, 0};
                static constexpr int kOpp[4] = {Direction::South, Direction::West, Direction::North, Direction::East};
                for (int d = 0; d < 4; ++d) {
                    quint64 nk = tileKey(tx + kdx[d], ty + kdy[d]);
                    if (plainPipeTiles.contains(nk)) {
                        mask |= pipeBit(kdx[d], kdy[d]);
                    } else {
                        auto pit = ptgDirAt.find(nk);
                        if (pit != ptgDirAt.end() && pit.value() == kOpp[d]) mask |= pipeBit(kdx[d], kdy[d]);
                    }
                }
                pVar = "m" + std::to_string(mask);
            }
            if (!addEntityLayers(ent, pVar, 1.0)) {
                // Pipes teal, apart from the blue of fast inserters; heat pipes orange.
                const bool heat = n.find("heat-pipe") != std::string::npos;
                addRect(ent.x - 0.3, ent.y - 0.3, 0.6, 0.6, QPen(QColor(heat ? "#5A2A12" : "#11433F")),
                        QBrush(QColor(heat ? "#D9682F" : toGround ? "#1F7A72" : "#2FB3A6")), 1);
                if (toGround) addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, QColor("#C4F5EF"));
            }
        } else if (n.find("electric-pole") != std::string::npos || n.find("substation") != std::string::npos ||
                   n.find("pylon") != std::string::npos) {
            double half = (n.find("medium") != std::string::npos || n.find("small") != std::string::npos) ? 0.35 : 0.85;
            grow(ent.x - half, ent.y - half, 2 * half, 2 * half);
            if (!addEntityLayers(ent, "default", 3.0)) {
                addRect(ent.x - half, ent.y - half, 2 * half, 2 * half, QPen(QColor("#F2C14E"), 2), QBrush(QColor("#6E6248")), 2);
            }
        } else if (n == "display-panel") {
            auto* panel = addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(QColor("#6FA8DC")), QBrush(QColor("#1F3A5A")), 2);
            panel->setToolTip(QString::fromStdString(ent.text));
            IconCoords c;
            QPixmap p;
            if (!ent.iconName.empty()) {
                const std::string fullId = ent.iconType + "-" + ent.iconName;
                if (!m_spriteSheet.isNull() && m_iconLookup && m_iconLookup(fullId, c))
                    p = icon(c.x, c.y, tileSize * 3 / 4);
                else if (ensureSpriteLoader())
                    p = m_spriteLoader.iconFor(fullId, tileSize * 3 / 4);
            }
            if (!p.isNull()) {
                auto* item = m_scene->addPixmap(p);
                item->setPos((ent.x - 0.375) * tileSize, (ent.y - 0.375) * tileSize);
                item->setZValue(3);
                item->setTransformationMode(Qt::SmoothTransformation);
                item->setToolTip(QString::fromStdString(ent.text));
            }
        } else if (n == "straight-rail" || n == "train-stop") { // 2x2
            grow(ent.x - 1, ent.y - 1, 2, 2);
            bool stop = n == "train-stop";
            addRect(ent.x - 1, ent.y - (stop ? 1 : 0.4), 2, stop ? 2 : 0.8, QPen(kBorder), QBrush(QColor(stop ? "#8A3B3B" : "#77736B")), 1);
        } else if (n.find("pump") != std::string::npos && n.find("offshore") == std::string::npos && n.find("pumpjack") == std::string::npos) {
            // 1 x 2 along the flow
            bool horizontal = (ent.direction == Direction::East || ent.direction == Direction::West);
            double w = horizontal ? 2.0 : 1.0, h = horizontal ? 1.0 : 2.0;
            grow(ent.x - w / 2, ent.y - h / 2, w, h);
            if (!addEntityLayers(ent, dName, 1.5)) {
                addRect(ent.x - w / 2 + 0.1, ent.y - h / 2 + 0.1, w - 0.2, h - 0.2, QPen(QColor("#163B57")), QBrush(QColor("#2E6E9E")), 1);
                addDirectionArrow(ent.x, ent.y, ent.direction, tileSize, QColor("#BFE3FF"));
            }
        } else if (n == "constant-combinator") {
            addRect(ent.x - 0.5, ent.y - 0.5, 1, 1, QPen(kBorder), QBrush(QColor("#5555AA")), 2);
        } else if (n.find("chest") != std::string::npos || n.find("warehouse") != std::string::npos ||
                   n.find("strongbox") != std::string::npos) {
            if (!addEntityLayers(ent, "default", 2.0)) {
                addRect(ent.x - 0.4, ent.y - 0.4, 0.8, 0.8, QPen(QColor("#B08850")), QBrush(QColor("#6B5233")), 2);
            }
        } else if (auto mit = machines.find(n); mit == machines.end()) {
            // Not a production step: beacons, boilers, steam engines, reactors, solar panels, ...
            const bool beacon = n.find("beacon") != std::string::npos;
            double bw = beacon ? 3.0 : 1.0, bh = bw;
            if (ei < layoutInfo.footprints.size()) {
                bw = layoutInfo.footprints[ei][2];
                bh = layoutInfo.footprints[ei][3];
            }
            QRectF r((ent.x - bw / 2.0) * tileSize, (ent.y - bh / 2.0) * tileSize, bw * tileSize, bh * tileSize);
            bounds |= r;
            QString tip = m_nameLookup ? m_nameLookup("item-" + n) : QString::fromStdString(n);
            for (const auto& [mn, mc] : ent.items)
                tip += QString("\n%1 × %2").arg(mc).arg(m_nameLookup ? m_nameLookup("item-" + mn) : QString::fromStdString(mn));
            if (!addEntityLayers(ent, beacon ? "default" : dName, 1.5, tip)) {
                QPixmap pix;
                IconCoords c;
                if (!m_spriteSheet.isNull() && m_iconLookup && m_iconLookup("item-" + n, c)) pix = icon(c.x, c.y, 64);
                if (pix.isNull() && ensureSpriteLoader()) pix = m_spriteLoader.iconFor("item-" + n, 64);
                auto* item = new MachineGraphicsItem(r, QColor(beacon ? "#2D6B73" : "#6B5A2E"), pix);
                item->setToolTip(tip);
                m_scene->addItem(item);
            }
        } else {
            const MachineInfo& m = *mit->second;
            QRectF r((ent.x - m.width / 2.0) * tileSize, (ent.y - m.height / 2.0) * tileSize, m.width * tileSize, m.height * tileSize);
            bounds |= r;
            auto name = [&](const std::string& id) { return m_nameLookup ? m_nameLookup(id) : QString::fromStdString(id); };
            QString tip = name(m.id);
            if (!ent.recipe.empty()) tip = name(ent.recipe) + " (" + tip + ")";
            for (const auto& [mn, mc] : ent.items)
                tip += QString("\n%1 × %2").arg(mc).arg(name("item-" + mn));
            // Game sprites mode: authentic multi-layer entity sprites with NO recipe icon stamped on top.
            if (!addEntityLayers(ent, dName, 1.5, tip)) {
                QPixmap pix;
                IconCoords c;
                if (!m_spriteSheet.isNull() && !ent.recipe.empty() && m_iconLookup && m_iconLookup(ent.recipe, c)) pix = icon(c.x, c.y, 64);
                if (pix.isNull() && !m_spriteSheet.isNull()) pix = icon(m.iconCoords.x, m.iconCoords.y, 64);
                if (pix.isNull() && ensureSpriteLoader()) {
                    if (!ent.recipe.empty()) pix = m_spriteLoader.iconFor(ent.recipe, 64);
                    if (pix.isNull()) pix = m_spriteLoader.iconFor(m.id, 64);
                }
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
        else if (n.find("pump") != std::string::npos && n.find("offshore") == std::string::npos && n.find("pumpjack") == std::string::npos) (horizontal ? w : h) = 2;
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
    QRectF r = m_layoutRect.adjusted(-kTile, -kTile, kTile, kTile);
    // Leave a strip at the top for the buttons, which would hide machines there.
    const double strip = m_loadButton->height() + 12.0;
    const double w = viewport()->width(), h = viewport()->height() - strip;
    if (w > 0.0 && h > strip) r.setTop(r.top() - strip / std::min(w / r.width(), h / r.height()));
    fitInView(r, Qt::KeepAspectRatio);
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
