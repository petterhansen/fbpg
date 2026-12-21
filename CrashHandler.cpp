#include "CrashHandler.h"
#include <QCoreApplication>
#include <QTimer>
#include <atomic>
#include <chrono>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

std::mutex g_mutex;
std::string g_lastAction = "startup";
std::string g_logPath = "crash.log";
std::atomic<bool> g_running{false};
std::atomic<long long> g_lastBeatMs{0};
std::thread g_watchdogThread;

long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string timestampStr() {
    std::time_t t = std::time(nullptr);
    char buf[64];
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

std::string getActionCopy() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_lastAction;
}

void writeLogLine(const std::string& msg) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::ofstream out(g_logPath, std::ios::app);
    if (out.is_open()) {
        out << "[" << timestampStr() << "] " << msg << "\n";
        out.flush();
    }
}

#ifdef _WIN32
std::wstring toWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS* ep) {
    DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
    void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    std::ostringstream oss;
    oss << "CRASH: unhandled exception 0x" << std::hex << code
        << " at 0x" << reinterpret_cast<uintptr_t>(addr)
        << " | last action: " << getActionCopy();
    writeLogLine(oss.str());

    std::string text = "An error occurred in the main process!\n\n"
                       + oss.str() + "\n\nDetails were written to:\n" + g_logPath;
    MessageBoxW(nullptr, toWide(text).c_str(), L"Factorio Blueprint Generator",
                MB_OK | MB_ICONERROR | MB_TOPMOST);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

} // namespace

namespace CrashHandler {

void install() {
#ifdef _WIN32
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        std::wstring wp(exePath);
        size_t pos = wp.find_last_of(L"\\/");
        if (pos != std::wstring::npos) wp = wp.substr(0, pos + 1) + L"crash.log";
        int n = WideCharToMultiByte(CP_UTF8, 0, wp.c_str(), static_cast<int>(wp.size()), nullptr, 0, nullptr, nullptr);
        std::string p(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wp.c_str(), static_cast<int>(wp.size()), p.data(), n, nullptr, nullptr);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_logPath = std::move(p);
    }
    SetUnhandledExceptionFilter(unhandledExceptionFilter);
#endif
}

void setAction(const std::string& action) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_lastAction = action;
}

void startWatchdog(QObject* app, int timeoutMs) {
    if (g_running.exchange(true)) return;
    g_lastBeatMs.store(nowMs());

    auto* beat = new QTimer(app);
    beat->setInterval(500);
    QObject::connect(beat, &QTimer::timeout, app, [] {
        g_lastBeatMs.store(nowMs());
    });
    beat->start();

    g_watchdogThread = std::thread([timeoutMs] {
        while (g_running.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            if (!g_running.load()) break;
            const long long age = nowMs() - g_lastBeatMs.load();
            if (age < timeoutMs) continue;

            const long long secs = age / 1000;
            const std::string action = getActionCopy();
            std::ostringstream oss;
            oss << "HANG: main window unresponsive for " << secs << "s | last action: " << action;
            writeLogLine(oss.str());

#ifdef _WIN32
            std::string text = "An error occurred in the main process!\n\n"
                               "The main window has not responded for " + std::to_string(secs) + "s.\n"
                               "Last action: " + action + "\n\n"
                               "Details were written to:\n" + g_logPath + "\n\n"
                               "Click Retry to keep waiting, or Cancel to close.";
            int choice = MessageBoxW(nullptr, toWide(text).c_str(), L"Factorio Blueprint Generator",
                                     MB_RETRYCANCEL | MB_ICONERROR | MB_TOPMOST);
            if (choice == IDCANCEL) {
                ExitProcess(1);
            }
            // User chose Retry: reset timer so we wait another full interval before alerting again.
            g_lastBeatMs.store(nowMs());
#else
            g_lastBeatMs.store(nowMs());
#endif
        }
    });
}

void stopWatchdog() {
    if (!g_running.exchange(false)) return;
    if (g_watchdogThread.joinable()) g_watchdogThread.join();
}

} // namespace CrashHandler
