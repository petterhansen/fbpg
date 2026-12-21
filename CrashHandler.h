#pragma once
#include <string>

class QObject;

namespace CrashHandler {

// Install unhandled-exception handler (writes crash.log and shows native alert).
void install();

// Record the last high-level UI action for crash / hang diagnostics.
void setAction(const std::string& action);

// Start a background heartbeat watchdog that shows a native alert if the GUI
// thread stops responding for more than `timeoutMs`.
void startWatchdog(QObject* app, int timeoutMs = 15000);

// Stop the background watchdog cleanly before exit.
void stopWatchdog();

} // namespace CrashHandler
