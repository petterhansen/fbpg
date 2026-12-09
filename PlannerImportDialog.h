#pragma once
// "Import plan" dialog: paste an export string or open a file, pick the
// plan and target, and see what will be loaded.

#include "PlannerImport.h"
#include <QDialog>
#include <QTimer>

class QComboBox;
class QPlainTextEdit;
class QTextBrowser;
class QPushButton;

class PlannerImportDialog : public QDialog {
public:
    PlannerImportDialog(const DataProcessor& data, const std::string& preferredMachine, QWidget* parent = nullptr);
    // Valid after the dialog was accepted.
    const PlannerSetup& setup() const { return m_setup; }

private:
    void showResult(); // after m_result changed
    void fillTargets();
    void apply();
    void openFile();

    const DataProcessor& m_data;
    std::string m_preferredMachine;
    ImportResult m_result;
    PlannerSetup m_setup;

    QPlainTextEdit* m_text = nullptr;
    QComboBox* m_planCombo = nullptr;
    QComboBox* m_targetCombo = nullptr;
    QTextBrowser* m_details = nullptr;
    QPushButton* m_loadButton = nullptr;
    QTimer m_parseTimer;
};
