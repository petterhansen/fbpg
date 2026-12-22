#pragma once
#include <QString>

namespace FactorioSync {

// Locate local Factorio executable (FBPG_FACTORIO_EXE, Steam libraries, standalone installs).
QString findFactorioExe();

// Locate local Factorio mods folder (FBPG_FACTORIO_MODS, %APPDATA%/Factorio/mods).
QString findFactorioModsDir();

// Convert a Factorio data-raw-dump.json into FBPG's data files in `outGameJsonDir`:
//   - data.json
//   - fluid-ports.json
//   - sprite-manifest.json
// `referenceDir` (the shipped game-json, may be empty) supplies what a dump does not
// contain: in-game probe results. English names come from the *-locale.json files next
// to the dump if they are there, else from `referenceDir`.
bool convertRawDump(const QString& rawDumpPath, const QString& referenceDir, const QString& outGameJsonDir,
                    QString& errOut, QString& summaryOut);

// Run `factorio.exe --dump-data` and `--dump-prototype-locale` against a temporary
// write-data folder (safe even while Factorio is open) and convert the result.
// Pass an empty `modsDir` to dump pure vanilla Factorio.
bool syncFromFactorio(const QString& factorioExe, const QString& modsDir, const QString& referenceDir,
                      const QString& outGameJsonDir, QString& errOut, QString& summaryOut);

// Put `newDir` in place of `targetDir`, keeping the previous one as `targetDir`.bak.
// On failure `targetDir` is as before.
bool installDataDir(const QString& newDir, const QString& targetDir, QString& errOut);

} // namespace FactorioSync
