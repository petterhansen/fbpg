#include "MainWindow.h"
#include "CrashHandler.h"
#include "FactorioSync.h"
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QProgressDialog>
#include <QDockWidget>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QApplication>
#include <QClipboard>
#include <QTextDocumentFragment>
#include <QCompleter>
#include <QThreadPool>
#include <QSplitter>
#include <QSettings>
#include <QStyledItemDelegate>
#include <QDialog>
#include <QDialogButtonBox>
#include <map>
#include <cmath>
#include <climits>
#include <QTimer>
#include <iostream>
#include "NoWheelComboBox.h"
#include "PlannerImportDialog.h"
#include "LoadAnalysis.h"

namespace {
const char* reasonText(InputReason r) {
    switch (r) {
        case InputReason::Raw: return "raw resource";
        case InputReason::Supplied: return "supplied";
        case InputReason::DepthLimit: return "below max depth";
        case InputReason::NoRecipe: return "no usable recipe";
        case InputReason::Cycle: return "recipe loop";
        case InputReason::OtherSurface: return "other surface, import";
    }
    return "";
}
constexpr int kMaxAlternatives = 10;

// Rows as high as their text: the Windows 11 style makes them so high that
// short lists show two or three.
class CompactRows : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override {
        QSize s = QStyledItemDelegate::sizeHint(option, index);
        s.setHeight(option.fontMetrics.height() + 4);
        return s;
    }
};

QListWidget* compactList() {
    auto* list = new QListWidget();
    list->setItemDelegate(new CompactRows(list));
    return list;
}

// Needed machines before rounding up; a tiny need must not read as none.
QString machinesText(double exact) {
    return exact > 0.0 && exact < 0.01 ? QString("<0.01") : QString::number(exact, 'f', 2);
}

QString settingsPath() { return QCoreApplication::applicationDirPath() + "/fbpg.ini"; }

// "Sync with Factorio" writes here; the shipped game-json stays as it is.
QString syncedDataDir() { return QCoreApplication::applicationDirPath() + "/game-json-synced"; }

QString shippedDataDir() {
    return QString::fromStdString(DataProcessor::findDataDir(QCoreApplication::applicationDirPath().toStdString()));
}

// The data in `dir`, or null if it cannot be used.
std::shared_ptr<DataProcessor> loadProcessor(const QString& dir) {
    auto p = std::make_shared<DataProcessor>();
    if (!p->loadData(QDir(dir).filePath("data.json").toStdString()) || p->getTargetItems().empty()) return nullptr;
    return p;
}
} // namespace

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent) {
    m_replanTimer.setSingleShot(true);
    m_replanTimer.setInterval(150); // coalesce bursts of edits (typing a rate, etc.)
    connect(&m_replanTimer, &QTimer::timeout, this, &MainWindow::replan);
    m_layoutTickTimer.setInterval(500);
    connect(&m_layoutTickTimer, &QTimer::timeout, this, [this] {
        if (!m_layoutBusy) return;
        qint64 secs = m_layoutElapsed.elapsed() / 1000;
        m_layoutInfoLabel->setText(QString("Calculating layout… (%1s)").arg(secs));
    });

    setupUi();

    // Synced data unless the user went back to the shipped data; FBPG_DATA_DIR overrides both.
    const bool wantSynced = qEnvironmentVariableIsEmpty("FBPG_DATA_DIR") &&
                            QSettings(settingsPath(), QSettings::IniFormat).value("dataSource").toString() != "shipped";
    std::shared_ptr<DataProcessor> loaded;
    for (const QString& dir : {wantSynced ? syncedDataDir() : QString(), shippedDataDir()}) {
        if (loaded || dir.isEmpty()) continue;
        loaded = loadProcessor(dir);
        if (loaded) m_dataDir = dir;
    }
    updateDataSourceUi();
    if (loaded) {
        m_processor = loaded;
        m_view->setDataDir(m_dataDir);
        // Machines show what their recipe makes (the plan's step for that recipe).
        m_view->setIconLookup([this](const std::string& recipe, IconCoords& c) {
            for (const auto& s : m_plan.stages)
                if (s.recipeId == recipe) return m_processor->getItemIcon(s.itemId, c);
            return m_processor->getItemIcon(recipe, c); // an item or fluid id
        });
        m_view->setNameLookup([this](const std::string& id) {
            for (const auto& s : m_plan.stages)
                if (s.recipeId == id) return itemLabel(s.itemId);
            return itemLabel(id);
        });
        m_view->setLoadAnalyzer([this](const LayoutInfo& info) {
            // A power plant is not the plan's line.
            return analyzeLoad(info, m_powerPlantShown ? std::vector<ProductionStage>{} : m_plan.stages, *m_processor);
        });
        populateSettings();
        populateTargets();
        loadSettings();
        replan();
    } else {
        std::cerr << "Failed to load data.json" << std::endl;
        m_summaryLabel->setText(shippedDataDir().isEmpty() ? "No game data found: put a game-json folder with data.json next to the program"
                                                           : "Error loading " + shippedDataDir() + "data.json");
    }
}

MainWindow::~MainWindow() {
    saveSettings();
    // Cancel any alternatives search and wait for it before members go away.
    m_latestGeneration->store(-1);
    QThreadPool::globalInstance()->waitForDone();
}

// ---------------------------------------------------------------------------
// UI construction
// ---------------------------------------------------------------------------

void MainWindow::setupUi() {
    setWindowTitle("Factorio Blueprint Generator");
    resize(1280, 860);

    m_view = new BlueprintView(this);
    setCentralWidget(m_view);

    QDockWidget* leftDock = new QDockWidget("Configuration", this);
    m_tabWidget = new QTabWidget();

    // ---- Planner tab ----
    QWidget* plannerTab = new QWidget();
    QVBoxLayout* plannerLayout = new QVBoxLayout(plannerTab);

    QFormLayout* form = new QFormLayout();
    m_targetCombo = new NoWheelComboBox();
    m_targetCombo->setEditable(true);
    m_targetCombo->setInsertPolicy(QComboBox::NoInsert);
    m_targetCombo->completer()->setFilterMode(Qt::MatchContains);
    m_targetCombo->completer()->setCompletionMode(QCompleter::PopupCompletion);
    connect(m_targetCombo, &QComboBox::currentIndexChanged, this, &MainWindow::onTargetChanged);
    form->addRow("Target item:", m_targetCombo);

    m_targetRateSpin = new QDoubleSpinBox();
    m_targetRateSpin->setRange(0.01, 100000.0);
    m_targetRateSpin->setDecimals(2);
    m_targetRateSpin->setValue(1.0);
    connect(m_targetRateSpin, &QDoubleSpinBox::valueChanged, this, &MainWindow::requestReplan);

    m_targetRateUnitCombo = new NoWheelComboBox();
    m_targetRateUnitCombo->addItem("items / s", 0);
    m_targetRateUnitCombo->addItem("items / min", 1);
    m_targetRateUnitCombo->addItem("belts (default)", 2);
    m_targetRateUnitCombo->addItem("machines", 3);
    m_targetRateUnitCombo->setToolTip("Rate unit: items/s, items/min (SPM), multiples of Default Belt speed, or exact target-machine count.");
    connect(m_targetRateUnitCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);

    m_addTargetBtn = new QPushButton("+");
    m_addTargetBtn->setFixedWidth(28);
    m_addTargetBtn->setToolTip("Keep this target and pick another one: all of them are built together.");

    auto* rateRow = new QWidget();
    auto* rateLayout = new QHBoxLayout(rateRow);
    rateLayout->setContentsMargins(0, 0, 0, 0);
    rateLayout->setSpacing(4);
    rateLayout->addWidget(m_targetRateSpin, 1);
    rateLayout->addWidget(m_targetRateUnitCombo);
    rateLayout->addWidget(m_addTargetBtn);
    form->addRow("Target rate:", rateRow);

    m_effectiveRateLabel = new QLabel();
    m_effectiveRateLabel->setStyleSheet("color: #888; font-size: 11px;");
    m_effectiveRateLabel->hide();
    form->addRow("", m_effectiveRateLabel);

    m_extraTargetsWidget = new QWidget();
    auto* extraLayout = new QVBoxLayout(m_extraTargetsWidget);
    extraLayout->setContentsMargins(0, 2, 0, 2);
    extraLayout->setSpacing(2);
    auto* extraHeader = new QHBoxLayout();
    auto* extraLbl = new QLabel("Built together (double-click to remove):");
    extraLbl->setStyleSheet("color: #aaa; font-size: 11px;");
    auto* clearTargetsBtn = new QPushButton("Clear");
    clearTargetsBtn->setFixedHeight(20);
    extraHeader->addWidget(extraLbl, 1);
    extraHeader->addWidget(clearTargetsBtn);
    extraLayout->addLayout(extraHeader);
    m_extraTargetsList = compactList();
    m_extraTargetsList->setMaximumHeight(76);
    extraLayout->addWidget(m_extraTargetsList);
    m_extraTargetsWidget->hide();
    form->addRow(m_extraTargetsWidget);

    connect(m_addTargetBtn, &QPushButton::clicked, this, [this] {
        std::string target = m_targetCombo->currentData().toString().toStdString();
        if (target.empty()) return;
        for (const auto& t : m_extraTargets)
            if (t.itemId == target) return; // there already; replan() keeps its rate up to date
        m_extraTargets.push_back({target, currentTargetRate(), m_targetRateSpin->value(), m_targetRateUnitCombo->currentIndex()});
        refreshExtraTargets();
        requestReplan();
    });
    connect(clearTargetsBtn, &QPushButton::clicked, this, [this] {
        m_extraTargets.clear();
        refreshExtraTargets();
        requestReplan();
    });
    connect(m_extraTargetsList, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        int row = m_extraTargetsList->row(item);
        if (row >= 0 && row < static_cast<int>(m_extraTargets.size())) {
            m_extraTargets.erase(m_extraTargets.begin() + row);
            refreshExtraTargets();
            requestReplan();
        }
    });

    m_maxDepthSpin = new QSpinBox();
    m_maxDepthSpin->setRange(1, 30);
    m_maxDepthSpin->setValue(8);
    m_maxDepthSpin->setToolTip("Items deeper than this many steps are treated as inputs.");
    connect(m_maxDepthSpin, &QSpinBox::valueChanged, this, &MainWindow::requestReplan);
    form->addRow("Max depth:", m_maxDepthSpin);

    m_hiddenRecipesCheck = new QCheckBox("Offer recycling / by-product recipes");
    connect(m_hiddenRecipesCheck, &QCheckBox::toggled, this, [this] {
        // Choices may point at recipes that are no longer offered.
        m_recipeChoices.clear();
        requestReplan();
    });
    form->addRow(m_hiddenRecipesCheck);
    m_lpSolverCheck = new QCheckBox("LP solver (balance cycles && by-products)");
    m_lpSolverCheck->setToolTip("Use Two-Phase Simplex linear programming to balance multi-output recipes (e.g. oil cracking) and recipe cycles.");
    connect(m_lpSolverCheck, &QCheckBox::toggled, this, &MainWindow::requestReplan);
    form->addRow(m_lpSolverCheck);
    plannerLayout->addLayout(form);

    QHBoxLayout* summaryRow = new QHBoxLayout();
    m_summaryLabel = new QLabel();
    m_summaryLabel->setWordWrap(true);
    summaryRow->addWidget(m_summaryLabel, 1);
    QPushButton* resetBtn = new QPushButton("Reset to cheapest");
    resetBtn->setToolTip("Drop all recipe choices and let the planner pick the cheapest tree again.");
    connect(resetBtn, &QPushButton::clicked, this, &MainWindow::onResetClicked);
    summaryRow->addWidget(resetBtn);
    QPushButton* importBtn = new QPushButton("Import plan…");
    importBtn->setToolTip("Load a plan from Factory Planner, Helmod or YAFC.");
    connect(importBtn, &QPushButton::clicked, this, &MainWindow::onImportClicked);
    summaryRow->addWidget(importBtn);
    plannerLayout->addLayout(summaryRow);

    m_warningsLabel = new QLabel();
    m_warningsLabel->setWordWrap(true);
    m_warningsLabel->setStyleSheet("color: #E0A030;");
    m_warningsLabel->hide();
    plannerLayout->addWidget(m_warningsLabel);

    // Resizable sections; the production steps get most of the height.
    auto section = [](const QString& title, QWidget* body) {
        QWidget* w = new QWidget();
        QVBoxLayout* l = new QVBoxLayout(w);
        l->setContentsMargins(0, 0, 0, 0);
        l->addWidget(new QLabel(title));
        l->addWidget(body, 1);
        return w;
    };
    QSplitter* splitter = new QSplitter(Qt::Vertical);
    splitter->setChildrenCollapsible(false);

    m_alternativesList = compactList();
    connect(m_alternativesList, &QListWidget::itemActivated, this, &MainWindow::onAlternativeActivated);
    splitter->addWidget(section("Alternative lines (one recipe changed, double-click to use):", m_alternativesList));

    QScrollArea* stepsScroll = new QScrollArea();
    stepsScroll->setWidgetResizable(true);
    stepsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_stepsWidget = new QWidget();
    m_stepsLayout = new QVBoxLayout(m_stepsWidget);
    stepsScroll->setWidget(m_stepsWidget);
    splitter->addWidget(section("Production steps (raw side first):", stepsScroll));

    m_inputsList = compactList();
    connect(m_inputsList, &QListWidget::itemChanged, this, &MainWindow::onInputItemChanged);
    splitter->addWidget(section("Inputs to the line (untick a supplied item to build it):", m_inputsList));

    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 3);
    splitter->setStretchFactor(2, 1);
    splitter->setSizes({150, 400, 150});
    plannerLayout->addWidget(splitter, 1);

    m_tabWidget->addTab(plannerTab, "Planner");

    // ---- Settings tab ----
    QWidget* settingsTab = new QWidget();
    QVBoxLayout* settingsLayout = new QVBoxLayout(settingsTab);

    settingsLayout->addWidget(new QLabel("Default Belt:"));
    m_settingsBeltCombo = new NoWheelComboBox();
    connect(m_settingsBeltCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsBeltCombo);

    settingsLayout->addWidget(new QLabel("Max Researched Belt:"));
    m_settingsMaxBeltCombo = new NoWheelComboBox();
    m_settingsMaxBeltCombo->setToolTip("Highest belt tier the layout is allowed to use. Defaults to the Default Belt so unresearched faster belts are never used.");
    connect(m_settingsMaxBeltCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsMaxBeltCombo);

    settingsLayout->addWidget(new QLabel("Default Inserter:"));
    m_settingsInserterCombo = new NoWheelComboBox();
    connect(m_settingsInserterCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsInserterCombo);

    settingsLayout->addWidget(new QLabel("Boiler fuel:"));
    m_settingsFuelCombo = new NoWheelComboBox();
    m_settingsFuelCombo->setToolTip("What boilers (steam) and other burner machines burn. It comes into the line from outside, on its own belt.");
    connect(m_settingsFuelCombo, &QComboBox::currentIndexChanged, this, [this] {
        setBurnerFuel(m_settingsFuelCombo->currentData().toString().toStdString());
        requestReplan();
    });
    settingsLayout->addWidget(m_settingsFuelCombo);

    // Items per swing decide how many inserters (and machines) a step needs.
    settingsLayout->addWidget(new QLabel("Inserter capacity research:"));
    m_settingsInserterResearchCombo = new NoWheelComboBox();
    m_settingsInserterResearchCombo->addItem("None", 0);
    for (int level = 1; level <= 7; ++level)
        m_settingsInserterResearchCombo->addItem(QString("Inserter capacity bonus %1").arg(level), level);
    connect(m_settingsInserterResearchCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsInserterResearchCombo);

    settingsLayout->addWidget(new QLabel("Layout Mode:"));
    m_settingsModeCombo = new NoWheelComboBox();
    m_settingsModeCombo->addItem("Spacious - one column per step", 0);
    m_settingsModeCombo->addItem("Compact - split tall steps", 1);
    m_settingsModeCombo->addItem("Dense - paired columns, small gaps", 2);
    m_settingsModeCombo->addItem("Dual-sided - stages on both sides of the bus", 3);
    m_settingsModeCombo->addItem("Synthesizer - 2D place & route (experimental)", 4);
    m_settingsModeCombo->addItem("Human - readable, tileable, single belt tier", 5);
    m_settingsModeCombo->setCurrentIndex(1);
    connect(m_settingsModeCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsModeCombo);
    m_settingsFoldCheck = new QCheckBox("Square fold - stack the line in strips");
    m_settingsFoldCheck->setToolTip("Cuts a long line into strips stacked into a near-square, with belts and pipes "
                                    "carrying items between strips. Slower to lay out; falls back to one line "
                                    "when the transfers cannot be routed.");
    connect(m_settingsFoldCheck, &QCheckBox::toggled, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsFoldCheck);
    m_settingsTrainsCheck = new QCheckBox("Train stations - unload inputs, load the product");
    connect(m_settingsTrainsCheck, &QCheckBox::toggled, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsTrainsCheck);

    settingsLayout->addWidget(new QLabel("Machine Modules:"));
    m_settingsMachineModuleModeCombo = new NoWheelComboBox();
    m_settingsMachineModuleModeCombo->addItem("Off (imported plans only)", static_cast<int>(MachineModuleMode::Off));
    m_settingsMachineModuleModeCombo->addItem("Auto - deploy to fix shortfalls / quotas", static_cast<int>(MachineModuleMode::AutoShortfall));
    m_settingsMachineModuleModeCombo->addItem("Always - fill all eligible machines", static_cast<int>(MachineModuleMode::Always));
    m_settingsMachineModuleModeCombo->addItem("Smart Prod + Speed (Prod in eligible, Speed elsewhere)", static_cast<int>(MachineModuleMode::SmartProdSpeed));
    connect(m_settingsMachineModuleModeCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsMachineModuleModeCombo);

    settingsLayout->addWidget(new QLabel("Default Machine Module:"));
    m_settingsMachineModuleCombo = new NoWheelComboBox();
    connect(m_settingsMachineModuleCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsMachineModuleCombo);

    m_settingsBeaconsCheck = new QCheckBox("Use beacons - speed-boost machine columns");
    connect(m_settingsBeaconsCheck, &QCheckBox::toggled, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsBeaconsCheck);
    settingsLayout->addWidget(new QLabel("Beacon:"));
    m_settingsBeaconCombo = new NoWheelComboBox();
    connect(m_settingsBeaconCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsBeaconCombo);
    settingsLayout->addWidget(new QLabel("Beacon Module:"));
    m_settingsBeaconModuleCombo = new NoWheelComboBox();
    connect(m_settingsBeaconModuleCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsBeaconModuleCombo);

    settingsLayout->addWidget(new QLabel("Electric Pole:"));
    m_settingsPoleCombo = new NoWheelComboBox();
    connect(m_settingsPoleCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsPoleCombo);

    settingsLayout->addWidget(new QLabel("Default Assembler:"));
    m_settingsAssemblerCombo = new NoWheelComboBox();
    connect(m_settingsAssemblerCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsAssemblerCombo);

    settingsLayout->addWidget(new QLabel("Surface (Space Exploration):"));
    m_settingsSurfaceCombo = new NoWheelComboBox();
    m_settingsSurfaceCombo->addItem("Planet - no space machines", static_cast<int>(Surface::Planet));
    m_settingsSurfaceCombo->addItem("Space - space belts and pipes, scaffolding", static_cast<int>(Surface::Space));
    connect(m_settingsSurfaceCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsSurfaceCombo);

    settingsLayout->addWidget(new QLabel("Blueprint Rotation:"));
    m_settingsRotationCombo = new NoWheelComboBox();
    m_settingsRotationCombo->addItem("0° (East)", 0);
    m_settingsRotationCombo->addItem("90° CW (South)", 1);
    m_settingsRotationCombo->addItem("180° (West)", 2);
    m_settingsRotationCombo->addItem("270° CW (North)", 3);
    connect(m_settingsRotationCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsRotationCombo);

    auto* syncBtn = new QPushButton("Sync with Factorio…");
    syncBtn->setToolTip("Run Factorio --dump-data against your installed game & mods and use its items, recipes and machines. The shipped data is kept.");
    connect(syncBtn, &QPushButton::clicked, this, &MainWindow::onSyncFactorio);
    settingsLayout->addWidget(syncBtn);
    m_dataSourceLabel = new QLabel();
    m_dataSourceLabel->setWordWrap(true);
    settingsLayout->addWidget(m_dataSourceLabel);
    m_dataSourceBtn = new QPushButton();
    connect(m_dataSourceBtn, &QPushButton::clicked, this, &MainWindow::onSwitchDataSource);
    settingsLayout->addWidget(m_dataSourceBtn);

    settingsLayout->addStretch();
    // Scrolls, so the window also fits small screens.
    QScrollArea* settingsScroll = new QScrollArea();
    settingsScroll->setWidgetResizable(true);
    settingsScroll->setFrameShape(QFrame::NoFrame);
    settingsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    settingsScroll->setWidget(settingsTab);
    m_tabWidget->addTab(settingsScroll, "Settings");

    // ---- Power Plant tab ----
    QWidget* powerTab = new QWidget();
    QFormLayout* powerForm = new QFormLayout(powerTab);
    m_powerTypeCombo = new NoWheelComboBox();
    m_powerTypeCombo->addItem("Automatic (smallest for the target)", static_cast<int>(PowerPlantType::Best));
    m_powerTypeCombo->addItem("Steam (Boiler + 2× Steam Engine)", static_cast<int>(PowerPlantType::SteamBoilers));
    m_powerTypeCombo->addItem("Nuclear (2×N Reactor Array)", static_cast<int>(PowerPlantType::Nuclear2xN));
    m_powerTypeCombo->addItem("Solar + Accumulators (24:20)", static_cast<int>(PowerPlantType::SolarAccum));
    m_powerTypeCombo->addItem("Gas Power Station (K2)", static_cast<int>(PowerPlantType::GasPower));
    m_powerTypeCombo->addItem("Biomethanol Loop (Water + Air, Net+)", static_cast<int>(PowerPlantType::BiomethanolLoop));
    powerForm->addRow("Plant type:", m_powerTypeCombo);

    m_powerTargetSpin = new QDoubleSpinBox();
    m_powerTargetSpin->setRange(0.5, 50000.0);
    m_powerTargetSpin->setDecimals(1);
    m_powerTargetSpin->setValue(36.0);
    m_powerTargetSpin->setSuffix(" MW");
    powerForm->addRow("Target output:", m_powerTargetSpin);

    m_powerModuleCombo = new NoWheelComboBox();
    m_powerModuleCombo->addItem("No modules", 0);
    for (int l = 1; l <= 3; ++l) m_powerModuleCombo->addItem(QString("Up to level %1").arg(l), l);
    m_powerModuleCombo->setCurrentIndex(2);
    m_powerModuleCombo->setToolTip("Modules the biomethanol plant may use in its machines and beacons.\nThe search picks the mix that needs the least room.");
    powerForm->addRow("Modules:", m_powerModuleCombo);
    m_powerBeaconCheck = new QCheckBox("Use beacons");
    m_powerBeaconCheck->setChecked(true);
    m_powerBeaconCheck->setToolTip("Lets the biomethanol plant use beacons, at most one per machine.");
    powerForm->addRow(QString(), m_powerBeaconCheck);

    m_powerMatchBtn = new QPushButton("Match factory draw (0.0 MW)");
    connect(m_powerMatchBtn, &QPushButton::clicked, this, [this] {
        if (m_lastFactoryPowerMW > 0.1) m_powerTargetSpin->setValue(m_lastFactoryPowerMW);
        onGeneratePowerPlant();
    });
    powerForm->addRow(m_powerMatchBtn);

    m_powerGenBtn = new QPushButton("Generate Power Plant Blueprint");
    connect(m_powerGenBtn, &QPushButton::clicked, this, &MainWindow::onGeneratePowerPlant);
    powerForm->addRow(m_powerGenBtn);
    m_powerNotes = new QLabel();
    m_powerNotes->setWordWrap(true);
    m_powerNotes->setTextInteractionFlags(Qt::TextSelectableByMouse);
    powerForm->addRow(m_powerNotes);
    m_tabWidget->addTab(powerTab, "Power Plant");

    // ---- BOM & Power tab ----
    QWidget* bomTab = new QWidget();
    QVBoxLayout* bomLayout = new QVBoxLayout(bomTab);
    m_bomPowerLabel = new QLabel("Estimated power: —");
    m_bomPowerLabel->setWordWrap(true);
    bomLayout->addWidget(m_bomPowerLabel);
    m_bomList = compactList();
    bomLayout->addWidget(m_bomList, 1);

    auto* bookHeader = new QHBoxLayout();
    auto* bookLbl = new QLabel("Blueprint Book (double-click to remove):");
    bookLbl->setStyleSheet("font-weight: bold;");
    auto* addBookBtn = new QPushButton("+ Add Current");
    auto* copyBookBtn = new QPushButton("Copy Book");
    auto* clearBookBtn = new QPushButton("Clear");
    bookHeader->addWidget(bookLbl, 1);
    bookHeader->addWidget(addBookBtn);
    bookHeader->addWidget(copyBookBtn);
    bookHeader->addWidget(clearBookBtn);
    bomLayout->addLayout(bookHeader);

    m_bookList = compactList();
    m_bookList->setMaximumHeight(110);
    bomLayout->addWidget(m_bookList);

    auto refreshBook = [this]() {
        m_bookList->clear();
        for (size_t i = 0; i < m_bookEntries.size(); ++i)
            m_bookList->addItem(QString("%1. %2").arg(i + 1).arg(QString::fromStdString(m_bookEntries[i].first)));
    };
    connect(addBookBtn, &QPushButton::clicked, this, [this, refreshBook]() {
        if (m_blueprintString.empty()) return;
        std::string plainInfo = m_layoutInfoLabel
            ? QTextDocumentFragment::fromHtml(m_layoutInfoLabel->text()).toPlainText().simplified().toStdString()
            : "";
        std::string label = m_powerPlantShown ? "Power plant (" + plainInfo + ")"
                            : m_plan.valid    ? m_processor->getItemName(m_plan.targetItem) + " (" + plainInfo + ")"
                                              : (plainInfo.empty() ? "Blueprint" : plainInfo);
        m_bookEntries.push_back({label, m_blueprintString});
        refreshBook();
    });
    connect(copyBookBtn, &QPushButton::clicked, this, [this, copyBookBtn]() {
        if (m_bookEntries.empty()) return;
        std::string book = m_processor->encodeBlueprintBook(m_bookEntries, "FBPG Blueprint Book");
        if (book.empty()) return;
        QApplication::clipboard()->setText(QString::fromStdString(book));
        copyBookBtn->setText("Copied!");
        QTimer::singleShot(1200, copyBookBtn, [copyBookBtn]() { copyBookBtn->setText("Copy Book"); });
    });
    connect(clearBookBtn, &QPushButton::clicked, this, [this, refreshBook]() {
        m_bookEntries.clear();
        refreshBook();
    });
    connect(m_bookList, &QListWidget::itemDoubleClicked, this, [this, refreshBook](QListWidgetItem* item) {
        int row = m_bookList->row(item);
        if (row >= 0 && row < static_cast<int>(m_bookEntries.size())) {
            m_bookEntries.erase(m_bookEntries.begin() + row);
            refreshBook();
        }
    });

    m_tabWidget->addTab(bomTab, "BOM && Power");

    leftDock->setWidget(m_tabWidget);
    leftDock->setMinimumWidth(420);
    leftDock->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
    addDockWidget(Qt::LeftDockWidgetArea, leftDock);

    // ---- Export: one row under the view ----
    QDockWidget* bottomDock = new QDockWidget("Blueprint", this);
    QWidget* bottomWidget = new QWidget();
    QHBoxLayout* bottomLayout = new QHBoxLayout(bottomWidget);
    bottomLayout->setContentsMargins(6, 4, 6, 6);
    m_layoutInfoLabel = new QLabel();
    m_layoutInfoLabel->setToolTip("Layout view: drag to pan, wheel to zoom, F or double-click to fit");
    bottomLayout->addWidget(m_layoutInfoLabel);
    m_blueprintOutput = new QLineEdit();
    m_blueprintOutput->setReadOnly(true);
    m_blueprintOutput->setPlaceholderText("No blueprint");
    bottomLayout->addWidget(m_blueprintOutput, 1);
    m_rerollButton = new QPushButton("Optimize 2D…");
    m_rerollButton->setToolTip("Search multiple Simulated Annealing seeds within a time limit and keep the smallest 2D layout.");
    m_rerollButton->hide();
    connect(m_rerollButton, &QPushButton::clicked, this, &MainWindow::onOptimize2DClicked);
    bottomLayout->addWidget(m_rerollButton);
    m_copyButton = new QPushButton("Copy blueprint");
    m_copyButton->setDefault(true);
    m_copyButton->setMinimumWidth(130);
    connect(m_copyButton, &QPushButton::clicked, this, &MainWindow::onCopyClicked);
    bottomLayout->addWidget(m_copyButton);
    bottomDock->setWidget(bottomWidget);
    bottomDock->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
    addDockWidget(Qt::BottomDockWidgetArea, bottomDock);
}

void MainWindow::populateSettings() {
    auto fill = [](QComboBox* combo, const std::vector<std::string>& values, const char* preferred) {
        QSignalBlocker blocker(combo);
        combo->clear();
        for (const auto& v : values) combo->addItem(QString::fromStdString(v));
        int idx = combo->findText(preferred);
        if (idx >= 0) combo->setCurrentIndex(idx);
    };
    fill(m_settingsBeltCombo, m_processor->getAvailableBelts(), "transport-belt");
    {
        QSignalBlocker bMax(m_settingsMaxBeltCombo);
        m_settingsMaxBeltCombo->clear();
        m_settingsMaxBeltCombo->addItem("Same as Default Belt", QString(""));
        for (const auto& v : m_processor->getAvailableBelts())
            m_settingsMaxBeltCombo->addItem(QString::fromStdString(v), QString::fromStdString(v));
        m_settingsMaxBeltCombo->addItem("Unlimited (all tiers)", QString("*"));
        m_settingsMaxBeltCombo->setCurrentIndex(0);
    }
    fill(m_settingsInserterCombo, m_processor->getAvailableInserters(), "inserter");
    {
        QSignalBlocker b(m_settingsFuelCombo);
        m_settingsFuelCombo->clear();
        for (const auto& id : m_processor->fuelItems())
            m_settingsFuelCombo->addItem(QString::fromStdString(m_processor->getItemName(id)), QString::fromStdString(id));
        int idx = m_settingsFuelCombo->findData(QString::fromStdString(m_processor->burnerFuel()));
        if (idx >= 0) m_settingsFuelCombo->setCurrentIndex(idx);
    }
    fill(m_settingsPoleCombo, m_processor->getAvailablePoles(), "substation");
    fill(m_settingsAssemblerCombo, m_processor->getAvailableAssemblers(), "assembling-machine-3");
    {
        QSignalBlocker b1(m_settingsBeaconCombo), b2(m_settingsBeaconModuleCombo), b3(m_settingsMachineModuleCombo);
        m_settingsBeaconCombo->clear();
        for (const auto& id : m_processor->getAvailableBeacons())
            m_settingsBeaconCombo->addItem(QString::fromStdString(m_processor->getItemName(id)), QString::fromStdString(id));
        int bi = m_settingsBeaconCombo->findData(QString("item-beacon"));
        if (bi >= 0) m_settingsBeaconCombo->setCurrentIndex(bi);

        m_settingsBeaconModuleCombo->clear();
        m_settingsMachineModuleCombo->clear();
        for (const auto& id : m_processor->getAvailableModules()) {
            ModuleInfo mi;
            if (!m_processor->getModuleInfo(id, mi)) continue;
            m_settingsMachineModuleCombo->addItem(QString::fromStdString(m_processor->getItemName(id)), QString::fromStdString(id));
            if (mi.speed > 0.0 && mi.productivity == 0.0)
                m_settingsBeaconModuleCombo->addItem(QString::fromStdString(m_processor->getItemName(id)), QString::fromStdString(id));
        }
        int miIdx = m_settingsBeaconModuleCombo->findData(QString("item-speed-module-3"));
        if (miIdx >= 0) m_settingsBeaconModuleCombo->setCurrentIndex(miIdx);
        int mmIdx = m_settingsMachineModuleCombo->findData(QString("item-speed-module-3"));
        if (mmIdx >= 0) m_settingsMachineModuleCombo->setCurrentIndex(mmIdx);
    }
}

void MainWindow::populateTargets() {
    QSignalBlocker blocker(m_targetCombo);
    m_targetCombo->clear();

    auto items = m_processor->getTargetItems();
    std::unordered_map<std::string, int> nameCount;
    for (const auto& id : items) ++nameCount[m_processor->getItemName(id)];

    for (const auto& id : items) {
        std::string name = m_processor->getItemName(id);
        QString label = QString::fromStdString(name);
        if (nameCount[name] > 1) label += " [" + QString::fromStdString(id) + "]";
        m_targetCombo->addItem(label, QString::fromStdString(id));
    }
    int idx = m_targetCombo->findData(QString("item-electronic-circuit"));
    m_targetCombo->setCurrentIndex(idx >= 0 ? idx : 0);
}

// ---------------------------------------------------------------------------
// State changes
// ---------------------------------------------------------------------------

PlannerOptions MainWindow::currentOptions() const {
    PlannerOptions o;
    o.preferredMachine = m_settingsAssemblerCombo->currentText().toStdString();
    o.maxDepth = m_maxDepthSpin->value();
    o.includeHiddenRecipes = m_hiddenRecipesCheck->isChecked();
    o.recipeChoices = m_recipeChoices;
    o.machineChoices = m_machineChoices;
    o.suppliedItems = m_suppliedItems;
    for (const auto& [rid, im] : m_importedModules) {
        StageModules sm;
        for (const auto& [modId, cnt] : im.modules)
            if (cnt > 0) sm.modules.push_back({modId, std::max(1, static_cast<int>(std::round(cnt)))});
        sm.beacon = im.beacon;
        sm.beaconCount = im.beaconCount;
        for (const auto& [modId, cnt] : im.beaconModules)
            if (cnt > 0) sm.beaconModules.push_back({modId, std::max(1, static_cast<int>(std::round(cnt)))});
        o.stageModules[rid] = std::move(sm);
    }
    o.useBeacons = m_settingsBeaconsCheck->isChecked();
    o.defaultBeacon = m_settingsBeaconCombo->currentData().toString().toStdString();
    o.defaultBeaconModule = m_settingsBeaconModuleCombo->currentData().toString().toStdString();
    o.machineModuleMode = static_cast<MachineModuleMode>(m_settingsMachineModuleModeCombo->currentData().toInt());
    o.defaultMachineModule = m_settingsMachineModuleCombo->currentData().toString().toStdString();
    {
        std::string mb = m_settingsMaxBeltCombo->currentData().toString().toStdString();
        if (mb.empty()) mb = m_settingsBeltCombo->currentText().toStdString();
        else if (mb == "*") mb.clear();
        o.maxBeltSpeed = mb.empty() ? 0.0 : m_processor->getBeltSpeed(mb);
    }
    o.useLpSolver = m_lpSolverCheck->isChecked();
    o.surface = static_cast<Surface>(m_settingsSurfaceCombo->currentData().toInt());
    return o;
}

void MainWindow::requestReplan() {
    // Deferred: edits often come from widgets that replan() deletes.
    m_synthKeepBest = false;
    m_synthTimeBudget = 12.0;
    m_synthMaxAttempts = 3;
    m_replanTimer.start();
}

void MainWindow::lockCurrentChoices() {
    for (const auto& [item, recipe] : m_plan.choices) m_recipeChoices.emplace(item, recipe);
}

void MainWindow::onTargetChanged() {
    m_recipeChoices.clear(); // choices belong to the old tree; supplied items and machines carry over
    // A target of the list comes back with its own rate.
    const std::string target = m_targetCombo->currentData().toString().toStdString();
    for (const auto& t : m_extraTargets) {
        if (t.itemId != target) continue;
        QSignalBlocker b1(m_targetRateSpin), b2(m_targetRateUnitCombo);
        m_targetRateUnitCombo->setCurrentIndex(t.unit);
        m_targetRateSpin->setValue(t.value);
    }
    requestReplan();
}

void MainWindow::onResetClicked() {
    m_recipeChoices.clear();
    m_machineChoices.clear();
    m_importedModules.clear();
    requestReplan();
}

void MainWindow::onImportClicked() {
    PlannerImportDialog dialog(*m_processor, m_settingsAssemblerCombo->currentText().toStdString(), this);
    if (dialog.exec() != QDialog::Accepted || !dialog.setup().valid) return;
    const PlannerSetup& s = dialog.setup();
    m_recipeChoices = s.options.recipeChoices;
    m_machineChoices = s.options.machineChoices;
    m_suppliedItems = s.options.suppliedItems;
    m_importedModules = s.modules;
    {
        QSignalBlocker b1(m_targetCombo), b2(m_targetRateSpin), b3(m_maxDepthSpin), b4(m_targetRateUnitCombo);
        m_targetCombo->setCurrentIndex(m_targetCombo->findData(QString::fromStdString(s.targetItem)));
        m_targetRateUnitCombo->setCurrentIndex(0);
        m_targetRateSpin->setValue(s.rate);
        m_maxDepthSpin->setValue(s.options.maxDepth);
    }
    replan();
}

void MainWindow::onAlternativeActivated(QListWidgetItem* item) {
    QString itemId = item->data(Qt::UserRole).toString();
    QString recipeId = item->data(Qt::UserRole + 1).toString();
    if (itemId.isEmpty()) return; // status line
    lockCurrentChoices();
    m_recipeChoices[itemId.toStdString()] = recipeId.toStdString();
    requestReplan();
}

void MainWindow::onInputItemChanged(QListWidgetItem* item) {
    if (m_populating) return;
    QString itemId = item->data(Qt::UserRole).toString();
    if (itemId.isEmpty() || item->checkState() == Qt::Checked) return;
    lockCurrentChoices();
    m_suppliedItems.erase(itemId.toStdString()); // build it again
    requestReplan();
}

// ---------------------------------------------------------------------------
// Planning
// ---------------------------------------------------------------------------

double MainWindow::currentTargetRate() const {
    const std::string target = m_targetCombo->currentData().toString().toStdString();
    double rawVal = m_targetRateSpin->value();
    int unit = m_targetRateUnitCombo->currentData().toInt();
    double ratePerSec = rawVal;
    if (unit == 1) {
        ratePerSec = rawVal / 60.0;
    } else if (unit == 2) {
        std::string beltId = m_settingsBeltCombo->currentText().toStdString();
        double beltSpd = m_processor->getBeltSpeed(beltId);
        ratePerSec = rawVal * (beltSpd > 0.0 ? beltSpd : 15.0);
    } else if (unit == 3) {
        ProductionPlan probe = m_processor->planProduction(target, 1.0, currentOptions());
        double machForOne = 0.0;
        if (probe.valid) {
            for (const auto& st : probe.stages) {
                if (st.itemId == target && st.machinesExact > 1e-9) {
                    machForOne = st.machinesExact;
                    break;
                }
            }
        }
        if (machForOne > 1e-9) ratePerSec = rawVal / machForOne;
    }
    return ratePerSec;
}

// The list shows everything that is built, also a selected target that was not added.
void MainWindow::refreshExtraTargets() {
    m_extraTargetsList->clear();
    const std::string target = m_targetCombo->currentData().toString().toStdString();
    bool listed = false;
    for (const auto& t : m_extraTargets) {
        m_extraTargetsList->addItem(itemLabel(t.itemId) + " @ " + formatRate(t.rate));
        listed |= t.itemId == target;
    }
    if (!listed && !target.empty())
        m_extraTargetsList->addItem(itemLabel(target) + " @ " + formatRate(currentTargetRate()) + "  (selected above, + keeps it)");
    m_extraTargetsWidget->setVisible(!m_extraTargets.empty());
}

void MainWindow::replan() {
    m_replanTimer.stop();
    std::string target = m_targetCombo->currentData().toString().toStdString();
    if (target.empty()) return;
    CrashHandler::setAction("replan: " + target);

    const PlannerOptions opts = currentOptions();
    const int unit = m_targetRateUnitCombo->currentData().toInt();
    const double ratePerSec = currentTargetRate();
    if (m_effectiveRateLabel) {
        if (unit == 0) {
            m_effectiveRateLabel->hide();
        } else {
            m_effectiveRateLabel->setText(QString("= %1 /s (%2 /min)")
                                              .arg(ratePerSec, 0, 'f', ratePerSec < 10.0 ? 2 : 1)
                                              .arg(ratePerSec * 60.0, 0, 'f', 1));
            m_effectiveRateLabel->show();
        }
    }

    if (m_extraTargets.empty()) {
        m_plan = m_processor->planProduction(target, ratePerSec, opts);
    } else {
        std::vector<std::pair<std::string, double>> allTargets = {{target, ratePerSec}};
        for (auto& t : m_extraTargets) {
            if (t.itemId == target) { // the boxes above edit it
                t.rate = ratePerSec;
                t.value = m_targetRateSpin->value();
                t.unit = m_targetRateUnitCombo->currentIndex();
            } else {
                allTargets.push_back({t.itemId, t.rate});
            }
        }
        refreshExtraTargets();
        m_plan = m_processor->planProductionMulti(allTargets, opts);
    }

    if (!m_plan.valid) {
        m_summaryLabel->setText(QString::fromStdString(m_plan.error));
    } else {
        m_summaryLabel->setText(QString("<b>%1</b> steps, <b>%2</b> machines, %3 inputs")
                                    .arg(m_plan.stages.size())
                                    .arg(m_plan.totalMachines)
                                    .arg(m_plan.inputs.size()));
    }
    for (const auto& w : m_plan.warnings) // surface notes (SE)
        m_summaryLabel->setText(m_summaryLabel->text() + "<br>" + QString::fromStdString(w).toHtmlEscaped());
    rebuildStepsUi();
    rebuildInputsUi();
    generateLayout();
    startAlternativesSearch();
}

QString MainWindow::itemLabel(const std::string& itemId) const {
    return QString::fromStdString(m_processor->getItemName(itemId));
}

QString MainWindow::formatRate(double rate) {
    return QString::number(rate, 'g', rate < 10 ? 3 : 5) + " /s";
}

void MainWindow::rebuildStepsUi() {
    QLayoutItem* li;
    while ((li = m_stepsLayout->takeAt(0)) != nullptr) {
        if (li->widget()) li->widget()->deleteLater();
        delete li;
    }

    for (const auto& stage : m_plan.stages) {
        const std::string itemId = stage.itemId;
        const std::string recipeId = stage.recipeId;
        bool isTarget = (itemId == m_plan.targetItem);

        QGroupBox* box = new QGroupBox(itemLabel(itemId) + "  —  " + formatRate(stage.targetRate) + (isTarget ? "  (target)" : ""));
        // A quiet frame: the Windows 11 style draws a bright one.
        box->setStyleSheet("QGroupBox { border: 1px solid rgba(128, 128, 128, 90); border-radius: 4px; margin-top: 1.2em; }"
                           "QGroupBox::title { subcontrol-origin: margin; left: 4px; font-weight: bold; }");
        QFormLayout* f = new QFormLayout(box);

        QComboBox* recipeCombo = new NoWheelComboBox();
        recipeCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        recipeCombo->setMinimumContentsLength(12); // long names must not widen the panel
        for (const auto& r : stage.availableRecipes) {
            QString text = QString::fromStdString(m_processor->getRecipeName(r));
            if (text.toStdString() != r) text += "  [" + QString::fromStdString(r) + "]";
            recipeCombo->addItem(text, QString::fromStdString(r));
        }
        recipeCombo->setCurrentIndex(recipeCombo->findData(QString::fromStdString(recipeId)));
        recipeCombo->setEnabled(stage.availableRecipes.size() > 1);
        connect(recipeCombo, &QComboBox::currentIndexChanged, this, [this, recipeCombo, itemId] {
            lockCurrentChoices();
            m_recipeChoices[itemId] = recipeCombo->currentData().toString().toStdString();
            requestReplan();
        });
        f->addRow("Recipe:", recipeCombo);

        QComboBox* machineCombo = new NoWheelComboBox();
        machineCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        machineCombo->setMinimumContentsLength(12); // long names must not widen the panel
        for (const auto& m : stage.availableMachines) {
            machineCombo->addItem(itemLabel(m), QString::fromStdString(m));
        }
        machineCombo->setCurrentIndex(machineCombo->findData(QString::fromStdString(stage.machineId)));
        connect(machineCombo, &QComboBox::currentIndexChanged, this, [this, machineCombo, recipeId] {
            lockCurrentChoices();
            m_machineChoices[recipeId] = machineCombo->currentData().toString().toStdString();
            requestReplan();
        });
        int machines = static_cast<int>(std::ceil(stage.machinesExact - 1e-9));
        QLabel* count = new QLabel(QString("× %1  (%2)").arg(machines).arg(machinesText(stage.machinesExact)));
        QHBoxLayout* machineRow = new QHBoxLayout();
        machineRow->addWidget(machineCombo, 1);
        machineRow->addWidget(count);
        f->addRow("Machine:", machineRow);

        if (!isTarget) {
            QCheckBox* supply = new QCheckBox("Supply from outside instead (bus, train, ...)");
            connect(supply, &QCheckBox::toggled, this, [this, itemId](bool on) {
                if (!on) return;
                lockCurrentChoices();
                m_suppliedItems.insert(itemId);
                requestReplan();
            });
            f->addRow(supply);
        }
        m_stepsLayout->addWidget(box);
    }
    m_stepsLayout->addStretch();
}

void MainWindow::rebuildInputsUi() {
    m_populating = true;
    m_inputsList->clear();
    for (const auto& in : m_plan.inputs) {
        auto* item = new QListWidgetItem(QString("%1  —  %2  (%3)")
                                             .arg(itemLabel(in.itemId), formatRate(in.rate), reasonText(in.reason)));
        if (in.reason == InputReason::Supplied) {
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(Qt::Checked);
            item->setData(Qt::UserRole, QString::fromStdString(in.itemId));
        }
        m_inputsList->addItem(item);
    }
    m_populating = false;
}

void MainWindow::startAlternativesSearch() {
    int gen = ++m_generation;
    m_latestGeneration->store(gen);
    m_alternativesList->clear();
    if (!m_plan.valid) return;
    m_alternativesList->addItem("Searching for alternatives…");

    ProductionPlan plan = m_plan;
    PlannerOptions options = currentOptions();
    auto latest = m_latestGeneration;
    std::shared_ptr<const DataProcessor> processor = m_processor;

    QThreadPool::globalInstance()->start([this, plan, options, latest, gen, processor] {
        auto alternatives = processor->findAlternatives(plan, options, kMaxAlternatives,
                                                        [latest, gen] { return latest->load() != gen; });
        if (latest->load() != gen) return; // superseded or shutting down
        QMetaObject::invokeMethod(this, [this, alternatives, gen] {
            if (gen == m_generation) showAlternatives(alternatives);
        }, Qt::QueuedConnection);
    });
}

void MainWindow::showAlternatives(const std::vector<PlanAlternative>& alternatives) {
    m_alternativesList->clear();
    if (alternatives.empty()) {
        m_alternativesList->addItem("No other recipes for any step of this line.");
        return;
    }
    for (const auto& alt : alternatives) {
        int delta = alt.totalMachines - m_plan.totalMachines;
        // Several recipes share a display name (e.g. "Copper plate"); add the id then.
        QString recipeText = QString::fromStdString(m_processor->getRecipeName(alt.recipeId));
        if (recipeText == itemLabel(alt.itemId)) recipeText += " [" + QString::fromStdString(alt.recipeId) + "]";
        QString text = QString("%1 ← %2:  %3 machines (%4%5), %6 steps")
                           .arg(itemLabel(alt.itemId))
                           .arg(recipeText)
                           .arg(alt.totalMachines)
                           .arg(delta >= 0 ? "+" : "")
                           .arg(delta)
                           .arg(alt.stageCount);
        auto* item = new QListWidgetItem(text);
        item->setData(Qt::UserRole, QString::fromStdString(alt.itemId));
        item->setData(Qt::UserRole + 1, QString::fromStdString(alt.recipeId));
        item->setToolTip(QString::fromStdString(alt.recipeId));
        m_alternativesList->addItem(item);
    }
}

// ---------------------------------------------------------------------------
// Layout / export
// ---------------------------------------------------------------------------

void MainWindow::generateLayout() {
    ++m_layoutGeneration; // any layout still running is now stale
    if (!m_plan.valid) {
        m_layoutWanted = false;
        m_layoutTickTimer.stop(); // a layout still running must not write its progress here
        m_blueprintString.clear();
        m_blueprintOutput->setText(QString::fromStdString(m_plan.error));
        m_copyButton->setEnabled(false);
        m_layoutInfoLabel->clear();
        m_powerPlantShown = false;
        m_view->setGridAndEntities(LayoutInfo{});
        updateBomTab(LayoutInfo{});
        m_warningsLabel->hide();
        return;
    }

    std::unordered_map<std::string, std::string> selections;
    for (const auto& stage : m_plan.stages) selections[stage.recipeId] = stage.machineId;

    GlobalSettings settings;
    settings.defaultBelt = m_settingsBeltCombo->currentText().toStdString();
    {
        std::string mb = m_settingsMaxBeltCombo->currentData().toString().toStdString();
        if (mb.empty()) settings.maxBelt = settings.defaultBelt;
        else if (mb != "*") settings.maxBelt = mb;
    }
    settings.defaultInserter = m_settingsInserterCombo->currentText().toStdString();
    settings.inserterResearch = m_settingsInserterResearchCombo->currentData().toInt();
    settings.defaultPole = m_settingsPoleCombo->currentText().toStdString();
    settings.layoutMode = m_settingsModeCombo->currentData().toInt();
    settings.squareFold = m_settingsFoldCheck->isChecked();
    settings.trainStations = m_settingsTrainsCheck->isChecked();
    settings.useBeacons = m_settingsBeaconsCheck->isChecked();
    settings.defaultBeacon = m_settingsBeaconCombo->currentData().toString().toStdString();
    settings.defaultBeaconModule = m_settingsBeaconModuleCombo->currentData().toString().toStdString();
    settings.defaultAssembler = m_settingsAssemblerCombo->currentText().toStdString();
    settings.surface = static_cast<Surface>(m_settingsSurfaceCombo->currentData().toInt());
    settings.rotation = m_settingsRotationCombo ? m_settingsRotationCombo->currentData().toInt() : 0;
    settings.synthSeedOffset = m_synthSeedOffset;
    settings.synthTimeBudget = m_synthTimeBudget;
    settings.synthMaxAttempts = m_synthMaxAttempts;
    settings.synthKeepBest = m_synthKeepBest;
    if (m_rerollButton) m_rerollButton->setVisible(settings.layoutMode == 4);
    saveSettings();

    // Refit the view for a new target or layout options; keep the view on smaller edits.
    QString key = QString::fromStdString(m_plan.targetItem) + "|" + QString::number(settings.layoutMode) + "|" +
                  QString::number(settings.squareFold) + QString::number(settings.trainStations) + "|" +
                  QString::number(settings.rotation);

    // Lay out off the UI thread (the square fold can take seconds). One
    // layout runs at a time; edits made meanwhile start a fresh one when it
    // ends, and its stale result is dropped.
    m_blueprintString.clear(); // the one shown no longer fits the plan
    m_copyButton->setEnabled(false);
    m_layoutInfoLabel->setText("Calculating layout…");
    m_layoutWanted = true;
    m_layoutTickTimer.start();
    if (m_layoutBusy) return;
    m_layoutBusy = true;
    m_layoutElapsed.start();
    QApplication::setOverrideCursor(Qt::BusyCursor);
    const int gen = m_layoutGeneration;
    auto stages = m_plan.stages;
    std::shared_ptr<const DataProcessor> processor = m_processor;
    QThreadPool::globalInstance()->start([this, gen, stages, selections, settings, key, processor] {
        LayoutInfo info = processor->generateBlueprint(stages, selections, settings);
        QMetaObject::invokeMethod(this, [this, gen, info = std::move(info), key] {
            m_layoutBusy = false;
            m_layoutTickTimer.stop();
            QApplication::restoreOverrideCursor();
            if (gen != m_layoutGeneration) {
                if (m_layoutWanted) generateLayout(); // the inputs changed meanwhile
                return;
            }
            m_powerPlantShown = false;
            showLayout(info, key);
        }, Qt::QueuedConnection);
    });
}

void MainWindow::showLayout(const LayoutInfo& info, const QString& key) {
    m_blueprintString = info.error.empty() ? info.blueprintString : std::string();
    m_copyButton->setEnabled(!m_blueprintString.empty());
    // Never show a cut text: copied by hand, the game would reject it.
    const QString output = QString::fromStdString(info.error.empty() ? info.blueprintString : info.error);
    m_blueprintOutput->setText(output.size() <= m_blueprintOutput->maxLength()
                                   ? output
                                   : QString("Blueprint of %1 characters, too long to show: use \"Copy blueprint\"").arg(output.size()));
    m_blueprintOutput->setCursorPosition(0);
    m_copyButton->setText("Copy blueprint");
    m_view->setGridAndEntities(info, key != m_lastLayoutKey);
    m_lastLayoutKey = key;

    if (info.footprints.empty()) {
        m_layoutInfoLabel->clear();
    } else {
        int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
        for (const auto& f : info.footprints) {
            x0 = std::min(x0, f[0]);
            y0 = std::min(y0, f[1]);
            x1 = std::max(x1, f[0] + f[2]);
            y1 = std::max(y1, f[1] + f[3]);
        }
        QString text = QString("<b>%1 × %2</b> tiles · %3 entities").arg(x1 - x0).arg(y1 - y0).arg(info.entities.size());
        if (info.estimatedPowerMW > 0.0) {
            text += QString(" · ⚡ %1 MW").arg(info.estimatedPowerMW, 0, 'f', info.estimatedPowerMW >= 10.0 ? 1 : 2);
            if (!m_powerPlantShown) { // a plant leaves the last factory's demand as it is
                m_lastFactoryPowerMW = info.estimatedPowerMW;
                if (m_powerMatchBtn)
                    m_powerMatchBtn->setText(QString("Match factory draw (%1 MW)").arg(m_lastFactoryPowerMW, 0, 'f', 1));
            }
        }
        if (!info.layoutBadge.empty()) {
            QString bg = info.layoutFallback ? "#5d4037" : "#1b5e20";
            QString fg = info.layoutFallback ? "#ffcc80" : "#a5d6a7";
            text += QString("  <span style='background:%1; color:%2; padding:1px 6px; border-radius:3px; font-weight:bold;'>%3</span>")
                        .arg(bg, fg, QString::fromStdString(info.layoutBadge).toHtmlEscaped());
        }
        m_layoutInfoLabel->setText(text);
    }
    updateBomTab(info);

    // What the player has to do or know (pipes to connect, machines added, ...).
    if (info.warnings.empty()) {
        m_warningsLabel->hide();
    } else {
        QStringList lines;
        const int shown = 3; // the rest in the tooltip; the steps need the room
        for (int i = 0; i < static_cast<int>(info.warnings.size()) && i < shown; ++i) {
            lines << QString::fromStdString(info.warnings[i]);
        }
        if (static_cast<int>(info.warnings.size()) > shown) {
            lines << QString("… and %1 more (hover to see all)").arg(info.warnings.size() - shown);
        }
        QStringList all;
        for (const auto& w : info.warnings) all << QString::fromStdString(w);
        m_warningsLabel->setText("Notes on this layout:\n• " + lines.join("\n• "));
        m_warningsLabel->setToolTip(all.join("\n"));
        m_warningsLabel->show();
    }
}

void MainWindow::onCopyClicked() {
    QApplication::clipboard()->setText(QString::fromStdString(m_blueprintString));
    m_copyButton->setText("Copied ✓");
    QTimer::singleShot(1500, m_copyButton, [b = m_copyButton] { b->setText("Copy blueprint"); });
}

void MainWindow::updateBomTab(const LayoutInfo& info) {
    if (!m_bomList || !m_bomPowerLabel) return;
    m_bomList->clear();
    m_bomPowerLabel->setText(QString("<b>Estimated Power:</b> %1 MW  (%2 entities)")
                                 .arg(info.estimatedPowerMW, 0, 'f', info.estimatedPowerMW >= 10.0 ? 1 : 2)
                                 .arg(info.entities.size()));
    std::map<std::string, int> counts;
    for (const auto& e : info.entities) {
        counts[e.name]++;
        for (const auto& [mName, cnt] : e.items) counts[mName] += cnt;
    }
    std::vector<std::pair<int, std::string>> sorted;
    sorted.reserve(counts.size());
    for (const auto& [nm, cnt] : counts) sorted.push_back({-cnt, nm});
    std::sort(sorted.begin(), sorted.end());
    for (const auto& [negCnt, nm] : sorted) {
        QString label = itemLabel("item-" + nm);
        if (label == QString::fromStdString("item-" + nm)) label = QString::fromStdString(nm);
        m_bomList->addItem(QString("%1×  %2").arg(-negCnt).arg(label));
    }
}

void MainWindow::onGeneratePowerPlant() {
    CrashHandler::setAction("generatePowerPlant");
    GlobalSettings settings;
    settings.defaultBelt = m_settingsBeltCombo->currentText().toStdString();
    settings.defaultInserter = m_settingsInserterCombo->currentText().toStdString();
    settings.defaultPole = m_settingsPoleCombo->currentText().toStdString();
    settings.surface = static_cast<Surface>(m_settingsSurfaceCombo->currentData().toInt());
    settings.rotation = m_settingsRotationCombo ? m_settingsRotationCombo->currentData().toInt() : 0;
    settings.plantModuleLevel = m_powerModuleCombo->currentData().toInt();
    settings.plantBeacons = m_powerBeaconCheck->isChecked();
    auto type = static_cast<PowerPlantType>(m_powerTypeCombo->currentData().toInt());
    LayoutInfo info = m_processor->generatePowerPlant(type, m_powerTargetSpin->value(), settings);
    // The plant replaces the line: drop a layout still running.
    ++m_layoutGeneration;
    m_layoutWanted = false;
    m_layoutTickTimer.stop();
    m_rerollButton->hide(); // it optimizes the line
    m_powerPlantShown = true;
    showLayout(info, QString("power|%1|%2|%3|%4|%5").arg(static_cast<int>(type)).arg(m_powerTargetSpin->value()).arg(settings.rotation)
                         .arg(settings.plantModuleLevel).arg(settings.plantBeacons));
    QStringList notes;
    if (!info.error.empty()) notes << QString::fromStdString(info.error);
    else {
        notes << QString::fromStdString(info.layoutBadge);
        for (const auto& w : info.warnings) notes << QString::fromStdString(w);
    }
    m_powerNotes->setText(notes.join("\n\n"));
}

void MainWindow::onOptimize2DClicked() {
    QDialog dlg(this);
    dlg.setWindowTitle("Optimize 2D Layout (Mode 4)");
    QFormLayout* fl = new QFormLayout(&dlg);

    QDoubleSpinBox* timeSpin = new QDoubleSpinBox(&dlg);
    timeSpin->setRange(1.0, 120.0);
    timeSpin->setDecimals(1);
    timeSpin->setValue(std::max(20.0, m_synthTimeBudget));
    timeSpin->setSuffix(" s");
    timeSpin->setToolTip("Search effort, measured in seconds of routing on a typical PC.\n"
                         "It counts search steps, not clock time, so the same settings always give the same layout.\n"
                         "The search keeps shrinking the best layouts it has found: more effort, smaller layout.");
    fl->addRow("Search effort:", timeSpin);

    QDialogButtonBox* bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(bb, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    fl->addRow(bb);

    if (dlg.exec() != QDialog::Accepted) return;
    ++m_synthSeedOffset;
    m_synthTimeBudget = timeSpin->value();
    m_synthMaxAttempts = 20000; // the effort is the limit
    m_synthKeepBest = true;
    generateLayout();
}

void MainWindow::saveSettings() const {
    QSettings s(settingsPath(), QSettings::IniFormat);
    if (m_targetCombo) s.setValue("targetItem", m_targetCombo->currentData().toString());
    if (m_targetRateSpin) s.setValue("targetRate", m_targetRateSpin->value());
    if (m_targetRateUnitCombo) s.setValue("rateUnit", m_targetRateUnitCombo->currentIndex());
    if (m_maxDepthSpin) s.setValue("maxDepth", m_maxDepthSpin->value());
    if (m_hiddenRecipesCheck) s.setValue("hiddenRecipes", m_hiddenRecipesCheck->isChecked());
    if (m_lpSolverCheck) s.setValue("lpSolver", m_lpSolverCheck->isChecked());
    if (m_powerModuleCombo) s.setValue("powerModules", m_powerModuleCombo->currentIndex());
    if (m_powerBeaconCheck) s.setValue("powerBeacons", m_powerBeaconCheck->isChecked());
    if (m_settingsBeltCombo) s.setValue("defaultBelt", m_settingsBeltCombo->currentText());
    if (m_settingsMaxBeltCombo) s.setValue("maxBelt", m_settingsMaxBeltCombo->currentData().toString());
    if (m_settingsInserterCombo) s.setValue("defaultInserter", m_settingsInserterCombo->currentText());
    if (m_settingsFuelCombo) s.setValue("burnerFuel", m_settingsFuelCombo->currentData().toString());
    if (m_settingsInserterResearchCombo) s.setValue("inserterResearch", m_settingsInserterResearchCombo->currentIndex());
    if (m_settingsPoleCombo) s.setValue("defaultPole", m_settingsPoleCombo->currentText());
    if (m_settingsModeCombo) s.setValue("layoutMode", m_settingsModeCombo->currentData().toInt());
    if (m_settingsFoldCheck) s.setValue("squareFold", m_settingsFoldCheck->isChecked());
    if (m_settingsTrainsCheck) s.setValue("trainStations", m_settingsTrainsCheck->isChecked());
    if (m_settingsMachineModuleModeCombo) s.setValue("machineModuleMode", m_settingsMachineModuleModeCombo->currentIndex());
    if (m_settingsMachineModuleCombo) s.setValue("defaultMachineModule", m_settingsMachineModuleCombo->currentData().toString());
    if (m_settingsBeaconsCheck) s.setValue("useBeacons", m_settingsBeaconsCheck->isChecked());
    if (m_settingsBeaconCombo) s.setValue("defaultBeacon", m_settingsBeaconCombo->currentData().toString());
    if (m_settingsBeaconModuleCombo) s.setValue("defaultBeaconModule", m_settingsBeaconModuleCombo->currentData().toString());
    if (m_settingsAssemblerCombo) s.setValue("defaultAssembler", m_settingsAssemblerCombo->currentText());
    if (m_settingsSurfaceCombo) s.setValue("surface", m_settingsSurfaceCombo->currentIndex());
    if (m_settingsRotationCombo) s.setValue("rotation", m_settingsRotationCombo->currentIndex());
}

void MainWindow::loadSettings() {
    QSettings s(settingsPath(), QSettings::IniFormat);
    if (!s.contains("layoutMode")) return;
    auto setComboData = [](QComboBox* c, const QVariant& v) {
        if (!c || !v.isValid()) return;
        QSignalBlocker b(c);
        int idx = c->findData(v);
        if (idx >= 0) c->setCurrentIndex(idx);
    };
    auto setComboText = [](QComboBox* c, const QString& v) {
        if (!c || v.isEmpty()) return;
        QSignalBlocker b(c);
        int idx = c->findText(v);
        if (idx >= 0) c->setCurrentIndex(idx);
    };
    auto setComboIdx = [](QComboBox* c, int idx) {
        if (!c || idx < 0 || idx >= c->count()) return;
        QSignalBlocker b(c);
        c->setCurrentIndex(idx);
    };
    setComboData(m_targetCombo, s.value("targetItem"));
    setComboIdx(m_targetRateUnitCombo, s.value("rateUnit", 0).toInt());
    if (m_targetRateSpin && s.contains("targetRate")) {
        QSignalBlocker b(m_targetRateSpin);
        m_targetRateSpin->setValue(s.value("targetRate", 1.0).toDouble());
    }
    if (m_maxDepthSpin && s.contains("maxDepth")) {
        QSignalBlocker b(m_maxDepthSpin);
        m_maxDepthSpin->setValue(s.value("maxDepth", 8).toInt());
    }
    if (m_hiddenRecipesCheck) { QSignalBlocker b(m_hiddenRecipesCheck); m_hiddenRecipesCheck->setChecked(s.value("hiddenRecipes", false).toBool()); }
    if (m_lpSolverCheck) { QSignalBlocker b(m_lpSolverCheck); m_lpSolverCheck->setChecked(s.value("lpSolver", false).toBool()); }
    m_powerModuleCombo->setCurrentIndex(std::clamp(s.value("powerModules", 2).toInt(), 0, 3));
    m_powerBeaconCheck->setChecked(s.value("powerBeacons", true).toBool());
    setComboText(m_settingsBeltCombo, s.value("defaultBelt").toString());
    setComboData(m_settingsMaxBeltCombo, s.value("maxBelt"));
    setComboText(m_settingsInserterCombo, s.value("defaultInserter").toString());
    setComboData(m_settingsFuelCombo, s.value("burnerFuel"));
    if (m_settingsFuelCombo) setBurnerFuel(m_settingsFuelCombo->currentData().toString().toStdString());
    setComboIdx(m_settingsInserterResearchCombo, s.value("inserterResearch", 0).toInt());
    setComboText(m_settingsPoleCombo, s.value("defaultPole").toString());
    setComboData(m_settingsModeCombo, s.value("layoutMode"));
    if (m_settingsFoldCheck) { QSignalBlocker b(m_settingsFoldCheck); m_settingsFoldCheck->setChecked(s.value("squareFold", false).toBool()); }
    if (m_settingsTrainsCheck) { QSignalBlocker b(m_settingsTrainsCheck); m_settingsTrainsCheck->setChecked(s.value("trainStations", false).toBool()); }
    setComboIdx(m_settingsMachineModuleModeCombo, s.value("machineModuleMode", 0).toInt());
    setComboData(m_settingsMachineModuleCombo, s.value("defaultMachineModule"));
    if (m_settingsBeaconsCheck) { QSignalBlocker b(m_settingsBeaconsCheck); m_settingsBeaconsCheck->setChecked(s.value("useBeacons", false).toBool()); }
    setComboData(m_settingsBeaconCombo, s.value("defaultBeacon"));
    setComboData(m_settingsBeaconModuleCombo, s.value("defaultBeaconModule"));
    setComboText(m_settingsAssemblerCombo, s.value("defaultAssembler").toString());
    setComboIdx(m_settingsSurfaceCombo, s.value("surface", 0).toInt());
    setComboIdx(m_settingsRotationCombo, s.value("rotation", 0).toInt());
}

void MainWindow::onSyncFactorio() {
    QString exe = FactorioSync::findFactorioExe();
    if (exe.isEmpty()) {
        exe = QFileDialog::getOpenFileName(this, "Locate factorio.exe", {}, "Factorio (factorio.exe)");
        if (exe.isEmpty()) return;
    }
    const QString mods = FactorioSync::findFactorioModsDir();
    auto choice = QMessageBox::question(
        this, "Sync with Factorio",
        QString("Factorio found:\n%1\n\nMods folder:\n%2\n\nSync with your installed mods?\n"
                "(Choose 'No' to sync pure Vanilla Factorio instead.)")
            .arg(exe, mods.isEmpty() ? "(none found — vanilla only)" : mods),
        QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel);
    if (choice == QMessageBox::Cancel) return;
    const QString useMods = (choice == QMessageBox::Yes) ? mods : QString();

    CrashHandler::setAction("syncFactorio");

    auto* prog = new QProgressDialog("Running Factorio --dump-data and converting prototypes…", QString(), 0, 0, this);
    prog->setWindowTitle("Syncing with Factorio");
    prog->setWindowModality(Qt::WindowModal);
    prog->setCancelButton(nullptr);
    prog->show();

    // The new data is written beside the old, loaded as a check, and only then put in place.
    const QString target = syncedDataDir(), fresh = target + ".new", shipped = shippedDataDir();
    auto* thread = QThread::create([this, exe, useMods, target, fresh, shipped, prog] {
        QString err, summary;
        std::shared_ptr<DataProcessor> processor;
        QDir(fresh).removeRecursively();
        if (FactorioSync::syncFromFactorio(exe, useMods, shipped, fresh, err, summary)) {
            processor = loadProcessor(fresh);
            if (!processor) err = "The synced data could not be loaded. The previous data stays in use.";
            else if (!FactorioSync::installDataDir(fresh, target, err)) processor.reset();
        }
        QDir(fresh).removeRecursively();
        QMetaObject::invokeMethod(this, [this, processor, err, summary, target, prog] {
            prog->close();
            prog->deleteLater();
            CrashHandler::setAction("idle");
            if (!processor) {
                QMessageBox::warning(this, "Sync failed", err);
                return;
            }
            useData(processor, target);
            QMessageBox::information(this, "Sync complete", summary + "\n\nWritten to:\n" + target);
        }, Qt::QueuedConnection);
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

// Shows data loaded from `dir`. Running searches and layouts keep the processor they started with.
void MainWindow::useData(std::shared_ptr<DataProcessor> processor, const QString& dir) {
    saveSettings();
    processor->setBurnerFuel(m_processor->burnerFuel());
    m_processor = std::move(processor);
    m_dataDir = dir;
    m_view->setDataDir(dir);
    QSettings(settingsPath(), QSettings::IniFormat).setValue("dataSource", dir == syncedDataDir() ? "synced" : "shipped");
    populateSettings();
    populateTargets();
    loadSettings();
    updateDataSourceUi();
    replan();
}

void MainWindow::onSwitchDataSource() {
    const QString dir = m_dataDir == syncedDataDir() ? shippedDataDir() : syncedDataDir();
    if (auto processor = loadProcessor(dir)) useData(processor, dir);
    else QMessageBox::warning(this, "Game data", "Could not load the game data in:\n" + dir);
}

void MainWindow::updateDataSourceUi() {
    const bool synced = m_dataDir == syncedDataDir();
    const QFileInfo data(QDir(m_dataDir).filePath("data.json"));
    QString text = "Game data: none";
    if (!m_dataDir.isEmpty())
        text = synced ? "Game data: synced with your Factorio on " + data.lastModified().toString("yyyy-MM-dd hh:mm")
                      : "Game data: shipped";
    m_dataSourceLabel->setText(text);
    m_dataSourceLabel->setToolTip(QDir::toNativeSeparators(m_dataDir));
    m_dataSourceBtn->setText(synced ? "Use shipped data" : "Use synced data");
    const QString other = synced ? shippedDataDir() : syncedDataDir();
    m_dataSourceBtn->setVisible(!other.isEmpty() && QFileInfo::exists(QDir(other).filePath("data.json")));
}

// Copies the processor, so running searches and layouts never see it change.
void MainWindow::setBurnerFuel(const std::string& fuelItemId) {
    if (fuelItemId == m_processor->burnerFuel()) return;
    auto next = std::make_shared<DataProcessor>(*m_processor);
    if (next->setBurnerFuel(fuelItemId)) m_processor = std::move(next);
}
