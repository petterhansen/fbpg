#pragma once

#include <QMainWindow>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QPushButton>
#include <QTextEdit>
#include "BlueprintView.h"
#include "DataProcessor.h"
#include <QScrollArea>
#include <QVBoxLayout>
#include <QTabWidget>
#include <vector>

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

private slots:
    void onGenerateClicked();
    void onCopyClicked();
    void onRecipeChanged();
    void onStageRecipeChanged();
    void onStageMachineChanged();
    void buildStagesUI();
    void onSettingsChanged();

private:
    void setupUi();
    void populateSettings();
    
    BlueprintView* m_view;
    QComboBox* m_recipeCombo;
    QDoubleSpinBox* m_targetRateSpin;
    
    QScrollArea* m_stagesScrollArea;
    QWidget* m_stagesWidget;
    QVBoxLayout* m_stagesLayout;
    
    std::vector<ProductionStage> m_currentStages;
    std::vector<QComboBox*> m_stageRecipeCombos;
    std::vector<QComboBox*> m_stageMachineCombos;
    QTextEdit* m_blueprintOutput;
    
    std::unordered_map<std::string, std::string> m_userRecipeOverrides;
    std::unordered_map<std::string, std::string> m_userMachineOverrides;
    
    QTabWidget* m_tabWidget;
    QComboBox* m_settingsBeltCombo;
    QComboBox* m_settingsInserterCombo;
    QComboBox* m_settingsAssemblerCombo;
    
    DataProcessor m_processor;
};
