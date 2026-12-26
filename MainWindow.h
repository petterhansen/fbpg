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
    void saveSettings() const;
    void loadSettings();
    void updateBomTab(const LayoutInfo& info);
    void refreshExtraTargets();
    double currentTargetRate() const; // per second, from the rate box and its unit
    void onGeneratePowerPlant();
    void onOptimize2DClicked();
    void onSyncFactorio();
    void onSwitchDataSource();
    void useData(std::shared_ptr<DataProcessor> processor, const QString& dir);
    void updateDataSourceUi();
    void setBurnerFuel(const std::string& fuelItemId);

    QString itemLabel(const std::string& itemId) const;
    static QString formatRate(double rate);

    BlueprintView* m_view = nullptr;
    QTabWidget* m_tabWidget = nullptr;

    // Planner tab
    QComboBox* m_targetCombo = nullptr;
    QDoubleSpinBox* m_targetRateSpin = nullptr;
    QComboBox* m_targetRateUnitCombo = nullptr;
    QLabel* m_effectiveRateLabel = nullptr;
    QPushButton* m_addTargetBtn = nullptr;
    QWidget* m_extraTargetsWidget = nullptr;
    QListWidget* m_extraTargetsList = nullptr;
    QSpinBox* m_maxDepthSpin = nullptr;
    QCheckBox* m_hiddenRecipesCheck = nullptr;
    QCheckBox* m_lpSolverCheck = nullptr;
    QLabel* m_summaryLabel = nullptr;
    QLabel* m_warningsLabel = nullptr; // notes from the layout
    QListWidget* m_alternativesList = nullptr;
    QWidget* m_stepsWidget = nullptr;
    QVBoxLayout* m_stepsLayout = nullptr;
    QListWidget* m_inputsList = nullptr;

    // Settings tab
    QComboBox* m_settingsBeltCombo = nullptr;
    QComboBox* m_settingsMaxBeltCombo = nullptr;
    QComboBox* m_settingsInserterCombo = nullptr;
    QComboBox* m_settingsFuelCombo = nullptr; // what boilers and other burner machines burn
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
    QComboBox* m_settingsRotationCombo = nullptr;

    QLabel* m_dataSourceLabel = nullptr;
    QPushButton* m_dataSourceBtn = nullptr; // shipped <-> synced data

    // Power Plant tab
    QComboBox* m_powerTypeCombo = nullptr;
    QDoubleSpinBox* m_powerTargetSpin = nullptr;
    QComboBox* m_powerModuleCombo = nullptr; // best module level a plant may plan with
    QCheckBox* m_powerBeaconCheck = nullptr;
    QLabel* m_powerNotes = nullptr;          // what the search found
    QPushButton* m_powerMatchBtn = nullptr;
    QPushButton* m_powerGenBtn = nullptr;

    // BOM & Power tab
    QLabel* m_bomPowerLabel = nullptr;
    QListWidget* m_bomList = nullptr;
    QListWidget* m_bookList = nullptr;
    std::vector<std::pair<std::string, std::string>> m_bookEntries;

    QLineEdit* m_blueprintOutput = nullptr; // display only: a line edit cuts its text at 32767 characters
    std::string m_blueprintString;          // the whole blueprint shown, empty without one
    QLabel* m_layoutInfoLabel = nullptr;  // size and entity count of the shown layout
    QPushButton* m_rerollButton = nullptr;
    QPushButton* m_copyButton = nullptr;
    int m_synthSeedOffset = 0;
    double m_synthTimeBudget = 12.0;
    int m_synthMaxAttempts = 3;
    bool m_synthKeepBest = false;
    double m_lastFactoryPowerMW = 0.0;
    bool m_powerPlantShown = false;       // the shown layout is a power plant, not the plan's line
    QString m_lastLayoutKey;              // target + layout options: refit the view when it changes
    QTimer m_replanTimer;
    QTimer m_layoutTickTimer;
    QElapsedTimer m_layoutElapsed;

    // Planner state
    ProductionPlan m_plan;
    struct ExtraTarget {
        std::string itemId;
        double rate = 0.0;  // per second
        double value = 0.0; // as entered, in `unit`
        int unit = 0;       // index in m_targetRateUnitCombo
    };
    std::vector<ExtraTarget> m_extraTargets; // targets built together; the selected one counts once
    std::unordered_map<std::string, std::string> m_recipeChoices;  // item -> recipe
    std::unordered_map<std::string, std::string> m_machineChoices; // recipe -> machine
    std::unordered_set<std::string> m_suppliedItems;
    std::unordered_map<std::string, ImportedModules> m_importedModules; // recipe -> modules from the last import
    bool m_populating = false;

    // Alternatives run on a worker thread; a newer generation cancels older ones.
    int m_generation = 0;
    int m_layoutGeneration = 0; // bumped per layout request; older results are dropped
    bool m_layoutBusy = false;
    bool m_layoutWanted = false; // lay the plan out again when the running, outdated layout ends
    std::shared_ptr<std::atomic<int>> m_latestGeneration = std::make_shared<std::atomic<int>>(0);

    // Never changed while in use: new data or fuel swaps in another processor, and
    // worker threads hold on to the one they started with.
    std::shared_ptr<DataProcessor> m_processor = std::make_shared<DataProcessor>();
    QString m_dataDir; // where m_processor's data came from
};
