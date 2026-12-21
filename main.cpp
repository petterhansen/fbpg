#include <QApplication>
#include <QIcon>
#include "CrashHandler.h"
#include "MainWindow.h"

int main(int argc, char *argv[]) {
    CrashHandler::install();
    QApplication a(argc, argv);
    a.setWindowIcon(QIcon(":/app.png"));
    CrashHandler::startWatchdog(&a, 15000);
    QObject::connect(&a, &QCoreApplication::aboutToQuit, [] {
        CrashHandler::stopWatchdog();
    });
    MainWindow w;
    w.show();
    int rc = a.exec();
    CrashHandler::stopWatchdog();
    return rc;
}
