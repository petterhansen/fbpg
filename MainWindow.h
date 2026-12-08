#pragma once

#include <QMainWindow>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QPushButton>
#include <QTextEdit>
#include "BlueprintView.h"
#include "DataProcessor.h"

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

private slots:
    void onGenerateClicked();
    void onCopyClicked();

private:
    void setupUi();
    
    BlueprintView* m_view;
    QComboBox* m_recipeCombo;
    QDoubleSpinBox* m_targetRateSpin;
    QTextEdit* m_blueprintOutput;
    
    DataProcessor m_processor;
};
