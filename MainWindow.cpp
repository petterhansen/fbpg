#include "MainWindow.h"
#include <QDockWidget>
#include <QVBoxLayout>
#include <QLabel>
#include <QApplication>
#include <QClipboard>
#include "NoWheelComboBox.h"
#include <cmath>
#include <iostream>

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent) {
    setupUi();
    
    // Load actual data
    if (m_processor.loadData("e:/Projects/FBPG/game-json/data.json")) {
        m_view->loadSpritesheet("e:/Projects/FBPG/game-json/icons.png");
        // Settings must be filled before recipes are added: adding the first
        // recipe triggers a generate, which reads these combos.
        populateSettings();
        auto recipes = m_processor.getAllRecipeIds();
        // Sort recipes alphabetically for convenience
        std::sort(recipes.begin(), recipes.end());
        for (const auto& recipe : recipes) {
            m_recipeCombo->addItem(QString::fromStdString(recipe));
        }
    } else {
        std::cerr << "Failed to load data.json" << std::endl;
        m_recipeCombo->addItem("Error loading data");
    }
}

MainWindow::~MainWindow() {
}

void MainWindow::populateSettings() {
    // Fill a combo and pre-select the vanilla default if the data has it.
    auto fill = [](QComboBox* combo, const std::vector<std::string>& values, const char* preferred) {
        QSignalBlocker blocker(combo);
        combo->clear();
        for (const auto& v : values) combo->addItem(QString::fromStdString(v));
        int idx = combo->findText(preferred);
        if (idx >= 0) combo->setCurrentIndex(idx);
    };
    fill(m_settingsBeltCombo, m_processor.getAvailableBelts(), "transport-belt");
    fill(m_settingsInserterCombo, m_processor.getAvailableInserters(), "inserter");
    fill(m_settingsAssemblerCombo, m_processor.getAvailableAssemblers(), "assembling-machine-3");
}

void MainWindow::onSettingsChanged() {
    // The default assembler decides the per-stage machine combos, so rebuild them.
    QMetaObject::invokeMethod(this, "buildStagesUI", Qt::QueuedConnection);
}

void MainWindow::setupUi() {
    setWindowTitle("Factorio Blueprint Generator");
    resize(1024, 768);

    // Center Viewport
    m_view = new BlueprintView(this);
    setCentralWidget(m_view);

    // Left Panel (Tabs)
    QDockWidget* leftDock = new QDockWidget("Configuration", this);
    m_tabWidget = new QTabWidget();
    
    // Planner Tab
    QWidget* plannerTab = new QWidget();
    QVBoxLayout* plannerLayout = new QVBoxLayout(plannerTab);
    
    plannerLayout->addWidget(new QLabel("Recipe:"));
    m_recipeCombo = new NoWheelComboBox();
    m_recipeCombo->setEditable(true);
    m_recipeCombo->setInsertPolicy(QComboBox::NoInsert);
    connect(m_recipeCombo, &QComboBox::currentIndexChanged, this, &MainWindow::onRecipeChanged);
    plannerLayout->addWidget(m_recipeCombo);

    plannerLayout->addWidget(new QLabel("Target Rate (items/sec):"));
    m_targetRateSpin = new QDoubleSpinBox();
    m_targetRateSpin->setRange(0.1, 10000.0);
    m_targetRateSpin->setValue(10.0);
    plannerLayout->addWidget(m_targetRateSpin);

    plannerLayout->addWidget(new QLabel("Stages:"));
    m_stagesScrollArea = new QScrollArea();
    m_stagesScrollArea->setWidgetResizable(true);
    m_stagesWidget = new QWidget();
    m_stagesLayout = new QVBoxLayout(m_stagesWidget);
    m_stagesScrollArea->setWidget(m_stagesWidget);
    plannerLayout->addWidget(m_stagesScrollArea, 1);
    
    QPushButton* generateBtn = new QPushButton("Generate");
    connect(generateBtn, &QPushButton::clicked, this, &MainWindow::onGenerateClicked);
    plannerLayout->addWidget(generateBtn);
    
    m_tabWidget->addTab(plannerTab, "Planner");
    
    // Settings Tab
    QWidget* settingsTab = new QWidget();
    QVBoxLayout* settingsLayout = new QVBoxLayout(settingsTab);
    
    settingsLayout->addWidget(new QLabel("Default Belt:"));
    // Filled by populateSettings() once data.json has loaded.
    m_settingsBeltCombo = new NoWheelComboBox();
    connect(m_settingsBeltCombo, &QComboBox::currentIndexChanged, this, &MainWindow::onSettingsChanged);
    settingsLayout->addWidget(m_settingsBeltCombo);

    settingsLayout->addWidget(new QLabel("Default Inserter:"));
    m_settingsInserterCombo = new NoWheelComboBox();
    connect(m_settingsInserterCombo, &QComboBox::currentIndexChanged, this, &MainWindow::onSettingsChanged);
    settingsLayout->addWidget(m_settingsInserterCombo);

    settingsLayout->addWidget(new QLabel("Default Assembler:"));
    m_settingsAssemblerCombo = new NoWheelComboBox();
    connect(m_settingsAssemblerCombo, &QComboBox::currentIndexChanged, this, &MainWindow::onSettingsChanged);
    settingsLayout->addWidget(m_settingsAssemblerCombo);
    
    settingsLayout->addStretch();
    m_tabWidget->addTab(settingsTab, "Settings");
    
    leftDock->setWidget(m_tabWidget);
    leftDock->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
    addDockWidget(Qt::LeftDockWidgetArea, leftDock);

    // Bottom Panel (Export)
    QDockWidget* bottomDock = new QDockWidget("Export", this);
    QWidget* bottomWidget = new QWidget();
    QVBoxLayout* bottomLayout = new QVBoxLayout(bottomWidget);
    
    m_blueprintOutput = new QTextEdit();
    m_blueprintOutput->setReadOnly(true);
    bottomLayout->addWidget(m_blueprintOutput);
    
    QPushButton* copyBtn = new QPushButton("Copy to Clipboard");
    connect(copyBtn, &QPushButton::clicked, this, &MainWindow::onCopyClicked);
    bottomLayout->addWidget(copyBtn);
    
    bottomDock->setWidget(bottomWidget);
    bottomDock->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
    addDockWidget(Qt::BottomDockWidgetArea, bottomDock);
}

void MainWindow::onRecipeChanged() {
    // Top-level recipe changed, clear all overrides
    m_userRecipeOverrides.clear();
    m_userMachineOverrides.clear();
    buildStagesUI();
}

void MainWindow::buildStagesUI() {
    // Clear old UI
    QLayoutItem* item;
    while ((item = m_stagesLayout->takeAt(0)) != nullptr) {
        if (item->widget()) {
            delete item->widget();
        }
        delete item;
    }
    m_stageRecipeCombos.clear();
    m_stageMachineCombos.clear();
    
    std::string recipe = m_recipeCombo->currentText().toStdString();
    double rate = m_targetRateSpin->value();
    
    m_currentStages = m_processor.getDependencyStages(recipe, rate, m_userRecipeOverrides);
    
    for (size_t i = 0; i < m_currentStages.size(); ++i) {
        const auto& stage = m_currentStages[i];
        
        QLabel* itemLbl = new QLabel("Item: " + QString::fromStdString(stage.itemId));
        m_stagesLayout->addWidget(itemLbl);
        
        QComboBox* recipeCombo = new NoWheelComboBox();
        recipeCombo->setProperty("stageIndex", (int)i);
        for (const auto& r : stage.availableRecipes) {
            recipeCombo->addItem(QString::fromStdString(r));
        }
        recipeCombo->setCurrentText(QString::fromStdString(stage.recipeId));
        connect(recipeCombo, &QComboBox::currentIndexChanged, this, &MainWindow::onStageRecipeChanged);
        
        QComboBox* machineCombo = new NoWheelComboBox();
        machineCombo->setProperty("stageIndex", (int)i);
        for (const auto& m : stage.availableMachines) {
            machineCombo->addItem(QString::fromStdString(m));
        }
        
        auto machIt = m_userMachineOverrides.find(stage.recipeId);
        if (machIt != m_userMachineOverrides.end()) {
            machineCombo->setCurrentText(QString::fromStdString(machIt->second));
        } else {
            // No user choice: use the default assembler from Settings if it can
            // make this recipe. Machine ids carry an "item-"/"entity-" prefix.
            QString def = m_settingsAssemblerCombo->currentText();
            for (const char* prefix : {"item-", "entity-"}) {
                int idx = machineCombo->findText(QString(prefix) + def);
                if (!def.isEmpty() && idx >= 0) {
                    machineCombo->setCurrentIndex(idx);
                    break;
                }
            }
        }
        connect(machineCombo, &QComboBox::currentIndexChanged, this, &MainWindow::onStageMachineChanged);
        
        m_stagesLayout->addWidget(recipeCombo);
        m_stagesLayout->addWidget(machineCombo);
        
        m_stageRecipeCombos.push_back(recipeCombo);
        m_stageMachineCombos.push_back(machineCombo);
    }
    m_stagesLayout->addStretch();
    
    // Auto-generate preview after building
    onGenerateClicked();
}

void MainWindow::onStageRecipeChanged() {
    QComboBox* senderCombo = qobject_cast<QComboBox*>(sender());
    if (!senderCombo) return;
    
    int index = senderCombo->property("stageIndex").toInt();
    if (index >= 0 && index < m_currentStages.size()) {
        std::string itemId = m_currentStages[index].itemId;
        std::string newRecipe = senderCombo->currentText().toStdString();
        m_userRecipeOverrides[itemId] = newRecipe;
        
        // Rebuild UI safely after event loop finishes processing this signal
        QMetaObject::invokeMethod(this, "buildStagesUI", Qt::QueuedConnection);
    }
}

void MainWindow::onStageMachineChanged() {
    QComboBox* senderCombo = qobject_cast<QComboBox*>(sender());
    if (!senderCombo) return;
    
    int index = senderCombo->property("stageIndex").toInt();
    if (index >= 0 && index < m_currentStages.size()) {
        std::string recipeId = m_currentStages[index].recipeId;
        std::string newMachine = senderCombo->currentText().toStdString();
        m_userMachineOverrides[recipeId] = newMachine;
        
        // No need to rebuild UI, just regenerate the blueprint layout
        onGenerateClicked();
    }
}

void MainWindow::onGenerateClicked() {
    std::string recipe = m_recipeCombo->currentText().toStdString();
    double rate = m_targetRateSpin->value();
    
    // Recompute stages to get accurate rate calculation based on current spinbox value
    m_currentStages = m_processor.getDependencyStages(recipe, rate, m_userRecipeOverrides);
    
    std::unordered_map<std::string, std::string> selections;
    for (size_t i = 0; i < m_currentStages.size() && i < m_stageMachineCombos.size(); ++i) {
        selections[m_currentStages[i].recipeId] = m_stageMachineCombos[i]->currentText().toStdString();
    }
    
    GlobalSettings settings;
    settings.defaultBelt = m_settingsBeltCombo->currentText().toStdString();
    settings.defaultInserter = m_settingsInserterCombo->currentText().toStdString();
    settings.defaultAssembler = m_settingsAssemblerCombo->currentText().toStdString();
    
    LayoutInfo info = m_processor.generateBlueprint(m_currentStages, selections, settings);
    if (!info.error.empty()) {
        // Too large to lay out: show why, and clear the preview.
        m_blueprintOutput->setPlainText(QString::fromStdString(info.error));
    } else {
        m_blueprintOutput->setPlainText(QString::fromStdString(info.blueprintString));
    }

    m_view->setGridAndEntities(info);
}

void MainWindow::onCopyClicked() {
    QApplication::clipboard()->setText(m_blueprintOutput->toPlainText());
}
