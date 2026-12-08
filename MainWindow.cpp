#include "MainWindow.h"
#include <QDockWidget>
#include <QVBoxLayout>
#include <QLabel>
#include <QApplication>
#include <QClipboard>
#include <cmath>
#include <iostream>

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent) {
    setupUi();
    
    // Load actual data
    if (m_processor.loadData("e:/Projects/FBPG/game-json/data.json")) {
        auto recipes = m_processor.getAvailableRecipes();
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

void MainWindow::setupUi() {
    setWindowTitle("Factorio Blueprint Generator");
    resize(1024, 768);

    // Center Viewport
    m_view = new BlueprintView(this);
    setCentralWidget(m_view);

    // Left Panel (Inputs)
    QDockWidget* leftDock = new QDockWidget("Inputs", this);
    QWidget* leftWidget = new QWidget();
    QVBoxLayout* leftLayout = new QVBoxLayout(leftWidget);
    
    leftLayout->addWidget(new QLabel("Recipe:"));
    m_recipeCombo = new QComboBox();
    // Allow typing to search
    m_recipeCombo->setEditable(true);
    m_recipeCombo->setInsertPolicy(QComboBox::NoInsert);
    
    leftLayout->addWidget(m_recipeCombo);
    
    leftLayout->addWidget(new QLabel("Target Rate (items/sec):"));
    m_targetRateSpin = new QDoubleSpinBox();
    m_targetRateSpin->setRange(0.1, 10000.0);
    m_targetRateSpin->setValue(10.0);
    leftLayout->addWidget(m_targetRateSpin);
    
    QPushButton* generateBtn = new QPushButton("Generate");
    connect(generateBtn, &QPushButton::clicked, this, &MainWindow::onGenerateClicked);
    leftLayout->addWidget(generateBtn);
    leftLayout->addStretch();
    
    leftDock->setWidget(leftWidget);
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
    addDockWidget(Qt::BottomDockWidgetArea, bottomDock);
}

void MainWindow::onGenerateClicked() {
    std::string recipe = m_recipeCombo->currentText().toStdString();
    double rate = m_targetRateSpin->value();
    
    int machinesNeeded = 0;
    double width = 3.0;
    double height = 3.0;
    
    // Generate Blueprint String
    std::string bpString = m_processor.generateBlueprint(recipe, rate, machinesNeeded, width, height);
    m_blueprintOutput->setPlainText(QString::fromStdString(bpString));
    
    // Update view with correct dimensions
    m_view->setGridAndEntities(machinesNeeded, width, height);
}

void MainWindow::onCopyClicked() {
    QApplication::clipboard()->setText(m_blueprintOutput->toPlainText());
}
