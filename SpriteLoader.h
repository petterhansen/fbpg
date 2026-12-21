#pragma once

#include <QByteArray>
#include <QHash>
#include <QPixmap>
#include <QString>
#include <vector>

struct SpriteLayer {
    QPixmap pixmap;
    double shiftX = 0.0; // in Factorio tiles relative to entity center
    double shiftY = 0.0;
    double widthTiles = 1.0;
    double heightTiles = 1.0;
};

struct ManifestLayerSpec {
    QString file; // e.g. "__base__/graphics/entity/..." or "__Krastorio2Assets__/..."
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    double scale = 1.0;
    double shiftX = 0.0;
    double shiftY = 0.0;
};

class SpriteLoader {
public:
    bool init(const QString& manifestPath, const QString& factorioDataDir, const QString& modsDir);
    bool isReady() const { return m_ready; }
    bool hasEntity(const std::string& name) const;
    // Returns draw-ordered multi-layer sprites scaled to tileSize pixels per Factorio tile.
    std::vector<SpriteLayer> layersFor(const std::string& name, const std::string& variant, int tileSize);
    // Returns an item/fluid/recipe icon loaded directly from Factorio data/ or mod zips.
    QPixmap iconFor(const std::string& id, int targetPx);
    void clearCache();

private:
    struct ZipEntry {
        QString zipPath;
        quint32 compMethod = 0;
        quint32 compSize = 0;
        quint32 uncompSize = 0;
        quint32 localHeaderOffset = 0;
    };

    void indexModsDir(const QString& modsDir);
    void indexZip(const QString& modName, const QString& zipPath);
    QByteArray readFactorioFile(const QString& virtualPath);
    QByteArray readZipEntry(const ZipEntry& e);
    QPixmap loadSheet(const QString& virtualPath);

    bool m_ready = false;
    QString m_factorioDataDir;
    QHash<QString, QString> m_unpackedModDirs;              // modName -> directory path
    QHash<QString, QHash<QString, ZipEntry>> m_zipIndices;  // modName -> (internal path -> ZipEntry)
    struct IconSpec {
        QString file;
        int size = 64;
    };
    QHash<QString, QHash<QString, std::vector<ManifestLayerSpec>>> m_manifest; // entity -> variant -> layers
    QHash<QString, IconSpec> m_icons;                                          // item-/fluid-/recipe -> icon file
    QHash<QString, QPixmap> m_rawSheets;
    QHash<QString, std::vector<SpriteLayer>> m_layerCache;
    QHash<QString, QPixmap> m_iconCache;
};
