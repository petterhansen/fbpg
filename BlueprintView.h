#pragma once

#include <QGraphicsView>
#include <QGraphicsScene>
#include <QHash>
#include <QPixmap>
#include <functional>
#include "DataProcessor.h"

class BlueprintView : public QGraphicsView {
    Q_OBJECT
public:
    explicit BlueprintView(QWidget *parent = nullptr);
    void loadSpritesheet(const QString& path);
    // Recipe id (what it makes) or item/fluid id -> sprite pixel position; false if none.
    void setIconLookup(std::function<bool(const std::string&, IconCoords&)> lookup) { m_iconLookup = std::move(lookup); }
    // Recipe or machine id -> display name, for tooltips.
    void setNameLookup(std::function<QString(const std::string&)> lookup) { m_nameLookup = std::move(lookup); }
    // fit: zoom to show the whole layout (new target or layout options).
    void setGridAndEntities(const LayoutInfo& layoutInfo, bool fit = false);
    void fitToLayout();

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
    void addDirectionArrow(double cx, double cy, int direction, int tileSize, const QColor& color);
};
