#pragma once
#include <QString>

namespace FactorioSync {

// Locate local Factorio executable (FBPG_FACTORIO_EXE, Steam libraries, standalone installs).
QString findFactorioExe();

// Locate local Factorio mods folder (FBPG_FACTORIO_MODS, %APPDATA%/Factorio/mods).
QString findFactorioModsDir();

// Convert an existing Factorio data-raw-dump.json into FBPG's game-json/ files:
//   - data.json
//   - fluid-ports.json
//   - sprite-manifest.json
bool convertRawDump(const QString& rawDumpPath, const QString& outGameJsonDir,
                    QString& errOut, QString& summaryOut);

// Run `factorio.exe --dump-data` against a temporary write-data folder (safe even while
// Factorio is open) and convert the dump into `outGameJsonDir`.
// Pass an empty `modsDir` to dump pure vanilla Factorio.
bool syncFromFactorio(const QString& factorioExe, const QString& modsDir,
                      const QString& outGameJsonDir, QString& errOut, QString& summaryOut);

} // namespace FactorioSync
