#include "SpriteLoader.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <nlohmann/json.hpp>
#include <zlib.h>
#include <cstring>

namespace {
quint16 readU16(const uchar* p) { return quint16(p[0]) | (quint16(p[1]) << 8); }
quint32 readU32(const uchar* p) {
    return quint32(p[0]) | (quint32(p[1]) << 8) | (quint32(p[2]) << 16) | (quint32(p[3]) << 24);
}
} // namespace

bool SpriteLoader::init(const QString& manifestPath, const QString& factorioDataDir, const QString& modsDir) {
    m_ready = false;
    m_factorioDataDir = factorioDataDir;
    m_manifest.clear();
    m_icons.clear();
    m_unpackedModDirs.clear();
    m_zipIndices.clear();
    m_rawSheets.clear();
    m_layerCache.clear();
    m_iconCache.clear();

    if (factorioDataDir.isEmpty() || !QFileInfo::exists(manifestPath)) return false;

    QFile f(manifestPath);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QByteArray data = f.readAll();
    auto doc = nlohmann::json::parse(data.constData(), data.constData() + data.size(), nullptr, false);
    if (doc.is_discarded() || !doc.contains("entities") || !doc["entities"].is_object()) return false;

    for (auto it = doc["entities"].begin(); it != doc["entities"].end(); ++it) {
        if (!it.value().is_object()) continue;
        QString entName = QString::fromStdString(it.key());
        auto& variants = m_manifest[entName];
        for (auto vit = it.value().begin(); vit != it.value().end(); ++vit) {
            if (!vit.value().is_array()) continue;
            QString vName = QString::fromStdString(vit.key());
            auto& list = variants[vName];
            for (const auto& lay : vit.value()) {
                if (!lay.is_object() || !lay.contains("file")) continue;
                ManifestLayerSpec s;
                s.file = QString::fromStdString(lay["file"].get<std::string>());
                s.x = lay.value("x", 0);
                s.y = lay.value("y", 0);
                s.w = lay.value("w", 0);
                s.h = lay.value("h", 0);
                s.scale = lay.value("scale", 1.0);
                if (lay.contains("shift") && lay["shift"].is_array() && lay["shift"].size() >= 2) {
                    s.shiftX = lay["shift"][0].get<double>();
                    s.shiftY = lay["shift"][1].get<double>();
                }
                if (s.w > 0 && s.h > 0) list.push_back(std::move(s));
            }
        }
    }

    if (doc.contains("icons") && doc["icons"].is_object()) {
        for (auto it = doc["icons"].begin(); it != doc["icons"].end(); ++it) {
            if (!it.value().is_object() || !it.value().contains("file")) continue;
            IconSpec is;
            is.file = QString::fromStdString(it.value()["file"].get<std::string>());
            is.size = it.value().value("size", 64);
            if (!is.file.isEmpty() && is.size > 0)
                m_icons.insert(QString::fromStdString(it.key()), std::move(is));
        }
    }

    if (!modsDir.isEmpty() && QDir(modsDir).exists()) indexModsDir(modsDir);
    m_ready = !m_manifest.isEmpty();
    return m_ready;
}

void SpriteLoader::clearCache() {
    m_rawSheets.clear();
    m_layerCache.clear();
    m_iconCache.clear();
}

bool SpriteLoader::hasEntity(const std::string& name) const {
    return m_manifest.contains(QString::fromStdString(name));
}

void SpriteLoader::indexModsDir(const QString& modsDir) {
    QDir dir(modsDir);
    for (const QFileInfo& fi : dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QString baseName = fi.isDir() ? fi.fileName() : fi.completeBaseName();
        // Factorio mod names look like "Krastorio2Assets_2.1.4".
        int us = baseName.lastIndexOf('_');
        if (us <= 0) continue;
        QString modName = baseName.left(us);
        if (fi.isDir()) {
            m_unpackedModDirs.insert(modName, fi.absoluteFilePath());
        } else if (fi.suffix().compare("zip", Qt::CaseInsensitive) == 0) {
            // Keep asset zips indexed (skip tiny irrelevant zips if needed, or index all).
            indexZip(modName, fi.absoluteFilePath());
        }
    }
}

void SpriteLoader::indexZip(const QString& modName, const QString& zipPath) {
    QFile f(zipPath);
    if (!f.open(QIODevice::ReadOnly)) return;
    const qint64 fileSize = f.size();
    if (fileSize < 22) return;

    // Locate End of Central Directory (EOCD) record within the last 64KB + 22 bytes.
    const qint64 tailLen = qMin<qint64>(fileSize, 65557);
    f.seek(fileSize - tailLen);
    QByteArray tail = f.read(tailLen);
    const uchar* tp = reinterpret_cast<const uchar*>(tail.constData());
    qint64 eocdPos = -1;
    for (qint64 i = tail.size() - 22; i >= 0; --i) {
        if (tp[i] == 0x50 && tp[i + 1] == 0x4b && tp[i + 2] == 0x05 && tp[i + 3] == 0x06) {
            eocdPos = i;
            break;
        }
    }
    if (eocdPos < 0) return;
    const quint16 numEntries = readU16(tp + eocdPos + 10);
    const quint32 cdSize = readU32(tp + eocdPos + 12);
    const quint32 cdOffset = readU32(tp + eocdPos + 16);
    if (qint64(cdOffset) + qint64(cdSize) > fileSize) return;

    f.seek(cdOffset);
    QByteArray cd = f.read(cdSize);
    const uchar* p = reinterpret_cast<const uchar*>(cd.constData());
    const uchar* end = p + cd.size();
    auto& table = m_zipIndices[modName];
    for (quint16 i = 0; i < numEntries && p + 46 <= end; ++i) {
        if (readU32(p) != 0x02014b50u) break;
        const quint16 method = readU16(p + 10);
        const quint32 compSize = readU32(p + 20);
        const quint32 uncompSize = readU32(p + 24);
        const quint16 nameLen = readU16(p + 28);
        const quint16 extraLen = readU16(p + 30);
        const quint16 commentLen = readU16(p + 32);
        const quint32 localOff = readU32(p + 42);
        if (p + 46 + nameLen + extraLen + commentLen > end) break;
        QString entryName = QString::fromUtf8(reinterpret_cast<const char*>(p + 46), nameLen);
        p += 46 + nameLen + extraLen + commentLen;
        if (!entryName.endsWith(".png", Qt::CaseInsensitive)) continue;
        // Strip leading "<modname>_<version>/" directory so lookups match "__modname__/rest".
        int slash = entryName.indexOf('/');
        QString rel = (slash >= 0) ? entryName.mid(slash + 1) : entryName;
        table.insert(rel, ZipEntry{zipPath, method, compSize, uncompSize, localOff});
    }
}

QByteArray SpriteLoader::readZipEntry(const ZipEntry& e) {
    QFile f(e.zipPath);
    if (!f.open(QIODevice::ReadOnly)) return {};
    if (!f.seek(e.localHeaderOffset)) return {};
    uchar hdr[30];
    if (f.read(reinterpret_cast<char*>(hdr), 30) != 30) return {};
    if (readU32(hdr) != 0x04034b50u) return {};
    const quint16 nameLen = readU16(hdr + 26);
    const quint16 extraLen = readU16(hdr + 28);
    if (!f.seek(qint64(e.localHeaderOffset) + 30 + nameLen + extraLen)) return {};
    QByteArray comp = f.read(e.compSize);
    if (comp.size() != qint64(e.compSize)) return {};
    if (e.compMethod == 0) return comp; // stored
    if (e.compMethod != 8) return {};   // only deflate supported

    QByteArray out;
    out.resize(static_cast<qsizetype>(e.uncompSize));
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return {};
    zs.next_in = reinterpret_cast<Bytef*>(comp.data());
    zs.avail_in = static_cast<uInt>(comp.size());
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    int ret = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    if (ret != Z_STREAM_END) return {};
    return out;
}

QByteArray SpriteLoader::readFactorioFile(const QString& virtualPath) {
    if (!virtualPath.startsWith("__")) return {};
    int endMod = virtualPath.indexOf("__/", 2);
    if (endMod < 0) return {};
    QString modName = virtualPath.mid(2, endMod - 2);
    QString rel = virtualPath.mid(endMod + 3);

    // 1. Check Factorio's built-in data/<modName>/<rel> (__base__, __core__, etc.)
    QString direct = m_factorioDataDir + "/" + modName + "/" + rel;
    if (QFileInfo::exists(direct)) {
        QFile f(direct);
        if (f.open(QIODevice::ReadOnly)) return f.readAll();
    }
    // 2. Check unpacked mod directory.
    auto uit = m_unpackedModDirs.find(modName);
    if (uit != m_unpackedModDirs.end()) {
        QString mp = uit.value() + "/" + rel;
        if (QFileInfo::exists(mp)) {
            QFile f(mp);
            if (f.open(QIODevice::ReadOnly)) return f.readAll();
        }
    }
    // 3. Check indexed mod zip.
    auto zit = m_zipIndices.find(modName);
    if (zit != m_zipIndices.end()) {
        auto eit = zit.value().find(rel);
        if (eit != zit.value().end()) return readZipEntry(eit.value());
    }
    return {};
}

QPixmap SpriteLoader::loadSheet(const QString& virtualPath) {
    auto it = m_rawSheets.find(virtualPath);
    if (it != m_rawSheets.end()) return *it;
    QByteArray bytes = readFactorioFile(virtualPath);
    QPixmap pix;
    if (!bytes.isEmpty()) pix.loadFromData(bytes, "PNG");
    m_rawSheets.insert(virtualPath, pix);
    return pix;
}

std::vector<SpriteLayer> SpriteLoader::layersFor(const std::string& name, const std::string& variant, int tileSize) {
    if (!m_ready) return {};
    const QString eKey = QString::fromStdString(name);
    auto mit = m_manifest.find(eKey);
    if (mit == m_manifest.end()) return {};

    QString vKey = QString::fromStdString(variant);
    auto vit = mit.value().find(vKey);
    if (vit == mit.value().end()) vit = mit.value().find("default");
    if (vit == mit.value().end()) vit = mit.value().find("north");
    if (vit == mit.value().end()) return {};

    const QString cacheKey = QString("%1|%2|%3").arg(eKey, vit.key()).arg(tileSize);
    auto cit = m_layerCache.find(cacheKey);
    if (cit != m_layerCache.end()) return *cit;

    std::vector<SpriteLayer> out;
    out.reserve(vit.value().size());
    for (const auto& s : vit.value()) {
        QPixmap sheet = loadSheet(s.file);
        if (sheet.isNull()) continue;
        if (s.x < 0 || s.y < 0 || s.x + s.w > sheet.width() || s.y + s.h > sheet.height()) continue;
        // Factorio base sprite resolution is 32 px per tile at scale 1.0 (64 px at scale 0.5).
        const double wTiles = (s.w * s.scale) / 32.0;
        const double hTiles = (s.h * s.scale) / 32.0;
        const int targetW = qMax(1, qRound(wTiles * tileSize));
        const int targetH = qMax(1, qRound(hTiles * tileSize));
        QPixmap pix = sheet.copy(s.x, s.y, s.w, s.h).scaled(targetW, targetH, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        out.push_back({std::move(pix), s.shiftX, s.shiftY, wTiles, hTiles});
    }
    m_layerCache.insert(cacheKey, out);
    return out;
}

QPixmap SpriteLoader::iconFor(const std::string& id, int targetPx) {
    if (!m_ready || id.empty() || targetPx <= 0) return {};
    const QString key = QString("%1|%2").arg(QString::fromStdString(id)).arg(targetPx);
    auto cit = m_iconCache.find(key);
    if (cit != m_iconCache.end()) return *cit;

    QString qid = QString::fromStdString(id);
    auto it = m_icons.find(qid);
    if (it == m_icons.end()) {
        // Try stripped prefix or adding item-/fluid-
        int dash = qid.indexOf('-');
        QString bare = (qid.startsWith("item-") || qid.startsWith("fluid-")) ? qid.mid(dash + 1) : qid;
        it = m_icons.find(bare);
        if (it == m_icons.end()) it = m_icons.find("item-" + bare);
        if (it == m_icons.end()) it = m_icons.find("fluid-" + bare);
    }
    QPixmap out;
    if (it != m_icons.end()) {
        QPixmap sheet = loadSheet(it->file);
        if (!sheet.isNull()) {
            const int sz = qMin(it->size, qMin(sheet.width(), sheet.height()));
            if (sz > 0)
                out = sheet.copy(0, 0, sz, sz).scaled(targetPx, targetPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
    }
    m_iconCache.insert(key, out);
    return out;
}
