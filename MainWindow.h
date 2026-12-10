#pragma once

#include <QMainWindow>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QSpinBox>
#include <QCheckBox>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QTextEdit>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QTabWidget>
#include <QTimer>
#include <QElapsedTimer>
#include <atomic>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include "BlueprintView.h"
#include "DataProcessor.h"
#include "PlannerImport.h"

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

private slots:
    void onCopyClicked();
    void onTargetChanged();
    void onResetClicked();
    void onImportClicked();
    void onAlternativeActivated(QListWidgetItem* item);
    void onInputItemChanged(QListWidgetItem* item);
    void replan();

private:
    void setupUi();
    void populateSettings();
    void populateTargets();
    PlannerOptions currentOptions() const;
    void requestReplan();
    // Lock the current tree's choices before a user edit, so only that edit changes.
    void lockCurrentChoices();

    void rebuildStepsUi();
    void rebuildInputsUi();
    void startAlternativesSearch();
    void showAlternatives(const std::vector<PlanAlternative>& alternatives);
    void generateLayout();
    void showLayout(const LayoutInfo& info, const QString& key);

    QString itemLabel(const std::string& itemId) const;
    static QString formatRate(double rate);

    BlueprintView* m_view = nullptr;
    QTabWidget* m_tabWidget = nullptr;

    // Planner tab
    QComboBox* m_targetCombo = nullptr;
    QDoubleSpinBox* m_targetRateSpin = nullptr;
    QComboBox* m_targetRateUnitCombo = nullptr;
    QLabel* m_effectiveRateLabel = nullptr;
    QSpinBox* m_maxDepthSpin = nullptr;
    QCheckBox* m_hiddenRecipesCheck = nullptr;
    QCheckBox* m_lpSolverCheck = nullptr;
    QLabel* m_summaryLabel = nullptr;
    QLabel* m_warningsLabel = nullptr; // what the layout could not connect
    QListWidget* m_alternativesList = nullptr;
    QWidget* m_stepsWidget = nullptr;
    QVBoxLayout* m_stepsLayout = nullptr;
    QListWidget* m_inputsList = nullptr;

    // Settings tab
    QComboBox* m_settingsBeltCombo = nullptr;
    QComboBox* m_settingsMaxBeltCombo = nullptr;
    QComboBox* m_settingsInserterCombo = nullptr;
    QComboBox* m_settingsInserterResearchCombo = nullptr;
    QComboBox* m_settingsPoleCombo = nullptr;
    QComboBox* m_settingsModeCombo = nullptr;
    QCheckBox* m_settingsFoldCheck = nullptr;
    QCheckBox* m_settingsTrainsCheck = nullptr;
    QComboBox* m_settingsMachineModuleModeCombo = nullptr;
    QComboBox* m_settingsMachineModuleCombo = nullptr;
    QCheckBox* m_settingsBeaconsCheck = nullptr;
    QComboBox* m_settingsBeaconCombo = nullptr;
    QComboBox* m_settingsBeaconModuleCombo = nullptr;
    QComboBox* m_settingsAssemblerCombo = nullptr;
    QComboBox* m_settingsSurfaceCombo = nullptr; // SE: planet or space

    QLineEdit* m_blueprintOutput = nullptr;
    QLabel* m_layoutInfoLabel = nullptr;  // size and entity count of the shown layout
    QPushButton* m_copyButton = nullptr;
    QString m_lastLayoutKey;              // target + layout options: refit the view when it changes
    QTimer m_replanTimer;
    QTimer m_layoutTickTimer;
    QElapsedTimer m_layoutElapsed;

    // Planner state
    ProductionPlan m_plan;
    std::unordered_map<std::string, std::string> m_recipeChoices;  // item -> recipe
    std::unordered_map<std::string, std::string> m_machineChoices; // recipe -> machine
    std::unordered_set<std::string> m_suppliedItems;
    std::unordered_map<std::string, ImportedModules> m_importedModules; // recipe -> modules from the last import
    bool m_populating = false;

    // Alternatives run on a worker thread; a newer generation cancels older ones.
    int m_generation = 0;
    int m_layoutGeneration = 0; // bumped per layout request; older results are dropped
    bool m_layoutBusy = false;
    std::shared_ptr<std::atomic<int>> m_latestGeneration = std::make_shared<std::atomic<int>>(0);

    DataProcessor m_processor;
};
