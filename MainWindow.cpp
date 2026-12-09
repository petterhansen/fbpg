#include "MainWindow.h"
#include <QDockWidget>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QApplication>
#include <QClipboard>
#include <QCompleter>
#include <QThreadPool>
#include <QSplitter>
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
} // namespace

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent) {
    m_replanTimer.setSingleShot(true);
    m_replanTimer.setInterval(150); // coalesce bursts of edits (typing a rate, etc.)
    connect(&m_replanTimer, &QTimer::timeout, this, &MainWindow::replan);

    setupUi();

    if (m_processor.loadData("e:/Projects/FBPG/game-json/data.json")) {
        m_view->loadSpritesheet("e:/Projects/FBPG/game-json/icons.png");
        // Machines show what their recipe makes (the plan's step for that recipe).
        m_view->setIconLookup([this](const std::string& recipe, IconCoords& c) {
            for (const auto& s : m_plan.stages)
                if (s.recipeId == recipe) return m_processor.getItemIcon(s.itemId, c);
            return m_processor.getItemIcon(recipe, c); // an item or fluid id
        });
        m_view->setNameLookup([this](const std::string& id) {
            for (const auto& s : m_plan.stages)
                if (s.recipeId == id) return itemLabel(s.itemId);
            return itemLabel(id);
        });
        m_view->setLoadAnalyzer([this](const LayoutInfo& info) { return analyzeLoad(info, m_plan.stages, m_processor); });
        populateSettings();
        populateTargets();
        replan();
    } else {
        std::cerr << "Failed to load data.json" << std::endl;
        m_summaryLabel->setText("Error loading data.json");
    }
}

MainWindow::~MainWindow() {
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
    m_targetRateSpin->setRange(0.01, 10000.0);
    m_targetRateSpin->setDecimals(2);
    m_targetRateSpin->setValue(1.0);
    m_targetRateSpin->setSuffix(" /s");
    connect(m_targetRateSpin, &QDoubleSpinBox::valueChanged, this, &MainWindow::requestReplan);
    form->addRow("Target rate:", m_targetRateSpin);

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

    m_alternativesList = new QListWidget();
    connect(m_alternativesList, &QListWidget::itemActivated, this, &MainWindow::onAlternativeActivated);
    splitter->addWidget(section("Alternative lines (one recipe changed, double-click to use):", m_alternativesList));

    QScrollArea* stepsScroll = new QScrollArea();
    stepsScroll->setWidgetResizable(true);
    stepsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_stepsWidget = new QWidget();
    m_stepsLayout = new QVBoxLayout(m_stepsWidget);
    stepsScroll->setWidget(m_stepsWidget);
    splitter->addWidget(section("Production steps (raw side first):", stepsScroll));

    m_inputsList = new QListWidget();
    connect(m_inputsList, &QListWidget::itemChanged, this, &MainWindow::onInputItemChanged);
    splitter->addWidget(section("Inputs to the line (untick a supplied item to build it):", m_inputsList));

    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 4);
    splitter->setStretchFactor(2, 1);
    splitter->setSizes({110, 440, 110});
    plannerLayout->addWidget(splitter, 1);

    m_tabWidget->addTab(plannerTab, "Planner");

    // ---- Settings tab ----
    QWidget* settingsTab = new QWidget();
    QVBoxLayout* settingsLayout = new QVBoxLayout(settingsTab);

    settingsLayout->addWidget(new QLabel("Default Belt:"));
    m_settingsBeltCombo = new NoWheelComboBox();
    connect(m_settingsBeltCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsBeltCombo);

    settingsLayout->addWidget(new QLabel("Default Inserter:"));
    m_settingsInserterCombo = new NoWheelComboBox();
    connect(m_settingsInserterCombo, &QComboBox::currentIndexChanged, this, &MainWindow::requestReplan);
    settingsLayout->addWidget(m_settingsInserterCombo);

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

    settingsLayout->addStretch();
    m_tabWidget->addTab(settingsTab, "Settings");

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
    fill(m_settingsBeltCombo, m_processor.getAvailableBelts(), "transport-belt");
    fill(m_settingsInserterCombo, m_processor.getAvailableInserters(), "inserter");
    fill(m_settingsPoleCombo, m_processor.getAvailablePoles(), "substation");
    fill(m_settingsAssemblerCombo, m_processor.getAvailableAssemblers(), "assembling-machine-3");
}

void MainWindow::populateTargets() {
    QSignalBlocker blocker(m_targetCombo);
    m_targetCombo->clear();

    auto items = m_processor.getTargetItems();
    std::unordered_map<std::string, int> nameCount;
    for (const auto& id : items) ++nameCount[m_processor.getItemName(id)];

    for (const auto& id : items) {
        std::string name = m_processor.getItemName(id);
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
    o.surface = static_cast<Surface>(m_settingsSurfaceCombo->currentData().toInt());
    return o;
}

void MainWindow::requestReplan() {
    // Deferred: edits often come from widgets that replan() deletes.
    m_replanTimer.start();
}

void MainWindow::lockCurrentChoices() {
    for (const auto& [item, recipe] : m_plan.choices) m_recipeChoices.emplace(item, recipe);
}

void MainWindow::onTargetChanged() {
    m_recipeChoices.clear(); // choices belong to the old tree; supplied items and machines carry over
    requestReplan();
}

void MainWindow::onResetClicked() {
    m_recipeChoices.clear();
    m_machineChoices.clear();
    requestReplan();
}

void MainWindow::onImportClicked() {
    PlannerImportDialog dialog(m_processor, m_settingsAssemblerCombo->currentText().toStdString(), this);
    if (dialog.exec() != QDialog::Accepted || !dialog.setup().valid) return;
    const PlannerSetup& s = dialog.setup();
    m_recipeChoices = s.options.recipeChoices;
    m_machineChoices = s.options.machineChoices;
    m_suppliedItems = s.options.suppliedItems;
    m_importedModules = s.modules;
    {
        QSignalBlocker b1(m_targetCombo), b2(m_targetRateSpin), b3(m_maxDepthSpin);
        m_targetCombo->setCurrentIndex(m_targetCombo->findData(QString::fromStdString(s.targetItem)));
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

void MainWindow::replan() {
    m_replanTimer.stop();
    std::string target = m_targetCombo->currentData().toString().toStdString();
    if (target.empty()) return;

    m_plan = m_processor.planProduction(target, m_targetRateSpin->value(), currentOptions());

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
    return QString::fromStdString(m_processor.getItemName(itemId));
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
        QFormLayout* f = new QFormLayout(box);

        QComboBox* recipeCombo = new NoWheelComboBox();
        recipeCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        recipeCombo->setMinimumContentsLength(12); // long names must not widen the panel
        for (const auto& r : stage.availableRecipes) {
            QString text = QString::fromStdString(m_processor.getRecipeName(r));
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
        QLabel* count = new QLabel(QString("× %1  (%2)").arg(machines).arg(stage.machinesExact, 0, 'f', 2));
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
    const DataProcessor* processor = &m_processor;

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
        QString recipeText = QString::fromStdString(m_processor.getRecipeName(alt.recipeId));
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
        m_blueprintOutput->setText(QString::fromStdString(m_plan.error));
        m_copyButton->setEnabled(true);
        m_layoutInfoLabel->clear();
        m_view->setGridAndEntities(LayoutInfo{});
        m_warningsLabel->hide();
        return;
    }

    std::unordered_map<std::string, std::string> selections;
    for (const auto& stage : m_plan.stages) selections[stage.recipeId] = stage.machineId;

    GlobalSettings settings;
    settings.defaultBelt = m_settingsBeltCombo->currentText().toStdString();
    settings.defaultInserter = m_settingsInserterCombo->currentText().toStdString();
    settings.inserterResearch = m_settingsInserterResearchCombo->currentData().toInt();
    settings.defaultPole = m_settingsPoleCombo->currentText().toStdString();
    settings.layoutMode = m_settingsModeCombo->currentData().toInt();
    settings.squareFold = m_settingsFoldCheck->isChecked();
    settings.trainStations = m_settingsTrainsCheck->isChecked();
    settings.defaultAssembler = m_settingsAssemblerCombo->currentText().toStdString();
    settings.surface = static_cast<Surface>(m_settingsSurfaceCombo->currentData().toInt());

    // Refit the view for a new target or layout options; keep the view on smaller edits.
    QString key = QString::fromStdString(m_plan.targetItem) + "|" + QString::number(settings.layoutMode) + "|" +
                  QString::number(settings.squareFold) + QString::number(settings.trainStations);

    // Lay out off the UI thread (the square fold can take seconds). One
    // layout runs at a time; edits made meanwhile start a fresh one when it
    // ends, and its stale result is dropped.
    m_copyButton->setEnabled(false);
    m_layoutInfoLabel->setText("Laying out…");
    if (m_layoutBusy) return;
    m_layoutBusy = true;
    QApplication::setOverrideCursor(Qt::BusyCursor);
    const int gen = m_layoutGeneration;
    auto stages = m_plan.stages;
    DataProcessor* processor = &m_processor;
    QThreadPool::globalInstance()->start([this, gen, stages, selections, settings, key, processor] {
        LayoutInfo info = processor->generateBlueprint(stages, selections, settings);
        QMetaObject::invokeMethod(this, [this, gen, info = std::move(info), key] {
            m_layoutBusy = false;
            QApplication::restoreOverrideCursor();
            if (gen != m_layoutGeneration) {
                if (m_plan.valid) generateLayout(); // the inputs changed meanwhile
                return;
            }
            showLayout(info, key);
        }, Qt::QueuedConnection);
    });
}

void MainWindow::showLayout(const LayoutInfo& info, const QString& key) {
    m_copyButton->setEnabled(true);
    m_blueprintOutput->setText(QString::fromStdString(info.error.empty() ? info.blueprintString : info.error));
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
        m_layoutInfoLabel->setText(QString("<b>%1 × %2</b> tiles · %3 entities").arg(x1 - x0).arg(y1 - y0).arg(info.entities.size()));
    }

    // Things the layout could not connect (fluids, >3 ingredients, loops).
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
        m_warningsLabel->setText("Not connected automatically:\n• " + lines.join("\n• "));
        m_warningsLabel->setToolTip(all.join("\n"));
        m_warningsLabel->show();
    }
}

void MainWindow::onCopyClicked() {
    QApplication::clipboard()->setText(m_blueprintOutput->text());
    m_copyButton->setText("Copied ✓");
    QTimer::singleShot(1500, m_copyButton, [b = m_copyButton] { b->setText("Copy blueprint"); });
}
