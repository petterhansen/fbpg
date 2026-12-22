#pragma once

#include <QGraphicsView>
#include <QGraphicsScene>
#include <QHash>
#include <QPixmap>
#include <functional>
#include <memory>
#include <vector>
#include "DataProcessor.h"
#include "LoadAnalysis.h"
#include "SpriteLoader.h"

class MachineGraphicsItem;
class QFrame;
class QListWidget;
class QTimer;
class QToolButton;

class BlueprintView : public QGraphicsView {
    Q_OBJECT
public:
    explicit BlueprintView(QWidget *parent = nullptr);
    void loadSpritesheet(const QString& path);
    // Icons and sprite manifest of the data in use; takes effect with the next layout shown.
    void setDataDir(const QString& dir);
    // Recipe id (what it makes) or item/fluid id -> sprite pixel position; false if none.
    void setIconLookup(std::function<bool(const std::string&, IconCoords&)> lookup) { m_iconLookup = std::move(lookup); }
    // Recipe or machine id -> display name, for tooltips.
    void setNameLookup(std::function<QString(const std::string&)> lookup) { m_nameLookup = std::move(lookup); }
    // fit: zoom to show the whole layout (new target or layout options).
    void setGridAndEntities(const LayoutInfo& layoutInfo, bool fit = false);
    void fitToLayout();
    // Load overlay: belts and pipes coloured by load / capacity, machines by use.
    void setLoadAnalyzer(std::function<LoadReport(const LayoutInfo&)> analyzer);
    void setLoadOverlay(bool on);
    bool loadOverlay() const { return m_showLoad; }
    // Game sprites: load base Factorio entity PNGs locally from the user's install (no bundled assets).
    void setGameSprites(bool on);
    bool gameSprites() const { return m_showGameSprites; }

protected:
    void drawBackground(QPainter* painter, const QRectF& rect) override;
    void wheelEvent(QWheelEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;

private:
    QGraphicsScene* m_scene;
    QPixmap m_spriteSheet;
    QHash<quint64, QPixmap> m_iconCache;
    std::function<bool(const std::string&, IconCoords&)> m_iconLookup;
    std::function<QString(const std::string&)> m_nameLookup;
    QRectF m_layoutRect;
    bool m_autoFit = false; // keep fitting on resize until the user zooms or pans
    bool m_isPanning;
    QPoint m_lastMousePos;

    QPixmap icon(int px, int py, int size); // sprite at pixel (px, py), scaled to size
    bool ensureSpriteLoader();
    void addDirectionArrow(double cx, double cy, int direction, int tileSize, const QColor& color);
    void applyLoadOverlay();
    void clearLoadOverlay();
    void placeOverlayWidgets();
    void showBottleneck(int entity);

    // Load overlay
    LayoutInfo m_layout; // the shown layout, analysed on demand
    std::function<LoadReport(const LayoutInfo&)> m_loadAnalyzer;
    std::unique_ptr<LoadReport> m_load;
    bool m_showLoad = false;
    std::vector<std::pair<int, MachineGraphicsItem*>> m_machineItems; // entity index -> item
    std::vector<QGraphicsItem*> m_overlayItems;
    std::vector<QGraphicsItem*> m_overItems; // over capacity: flash
    QGraphicsItem* m_marker = nullptr;       // ring around the picked bottleneck
    QToolButton* m_loadButton = nullptr;
    QToolButton* m_spritesButton = nullptr;
    bool m_showGameSprites = false;
    bool m_spriteInitTried = false;
    QString m_factorioDataDir;
    QString m_dataDir;
    SpriteLoader m_spriteLoader;
    QWidget* m_legend = nullptr;
    QFrame* m_bottleneckPanel = nullptr;
    QListWidget* m_bottleneckList = nullptr;
    QTimer* m_flashTimer = nullptr;
    bool m_flashDim = false;
};
