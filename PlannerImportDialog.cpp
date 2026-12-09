#include "PlannerImportDialog.h"
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTextBrowser>
#include <QVBoxLayout>
#include <cmath>

PlannerImportDialog::PlannerImportDialog(const DataProcessor& data, const std::string& preferredMachine, QWidget* parent)
    : QDialog(parent), m_data(data), m_preferredMachine(preferredMachine) {
    setWindowTitle("Import plan");
    resize(720, 640);
    auto* layout = new QVBoxLayout(this);

    auto* intro = new QLabel("Paste an export string from Factory Planner, Helmod or YAFC (share string), "
                             "or open a YAFC project file.");
    intro->setWordWrap(true);
    layout->addWidget(intro);

    m_text = new QPlainTextEdit();
    m_text->setPlaceholderText("Export string…");
    m_text->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    m_text->setMaximumHeight(140);
    layout->addWidget(m_text);

    auto* fileRow = new QHBoxLayout();
    auto* openButton = new QPushButton("Open file…");
    fileRow->addWidget(openButton);
    fileRow->addStretch();
    layout->addLayout(fileRow);

    auto* form = new QFormLayout();
    m_planCombo = new QComboBox();
    m_targetCombo = new QComboBox();
    form->addRow("Plan:", m_planCombo);
    form->addRow("Target:", m_targetCombo);
    layout->addLayout(form);

    m_details = new QTextBrowser();
    layout->addWidget(m_details, 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    m_loadButton = buttons->addButton("Load plan", QDialogButtonBox::AcceptRole);
    m_loadButton->setEnabled(false);
    layout->addWidget(buttons);

    m_parseTimer.setSingleShot(true);
    m_parseTimer.setInterval(250);
    connect(&m_parseTimer, &QTimer::timeout, this, [this] {
        m_result = parsePlannerExport(m_text->toPlainText().toStdString());
        showResult();
    });
    connect(m_text, &QPlainTextEdit::textChanged, this, [this] { m_parseTimer.start(); });
    connect(openButton, &QPushButton::clicked, this, [this] { openFile(); });
    connect(m_planCombo, &QComboBox::currentIndexChanged, this, [this] { fillTargets(); });
    connect(m_targetCombo, &QComboBox::currentIndexChanged, this, [this] { apply(); });
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

void PlannerImportDialog::openFile() {
    QString path = QFileDialog::getOpenFileName(this, "Open plan", QString(),
                                                "Plans (*.yafc *.json *.txt);;All files (*)");
    if (path.isEmpty()) return;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        m_details->setHtml("<span style='color:#E05050'>Cannot open " + path.toHtmlEscaped() + "</span>");
        return;
    }
    QByteArray bytes = f.readAll();
    // Large files (YAFC projects) are not worth showing in the box.
    QSignalBlocker blocker(m_text);
    m_text->setPlainText(bytes.size() < 200000 ? QString::fromUtf8(bytes) : QString("[%1: %2 KB]").arg(path).arg(bytes.size() / 1024));
    m_parseTimer.stop();
    m_result = parsePlannerExport(bytes.toStdString());
    showResult();
}

void PlannerImportDialog::showResult() {
    QSignalBlocker blocker(m_planCombo);
    m_planCombo->clear();
    for (size_t i = 0; i < m_result.plans.size(); ++i) {
        const auto& plan = m_result.plans[i];
        QString name = QString::fromStdString(plan.name);
        m_planCombo->addItem(QString("%1 (%2 lines)").arg(name.isEmpty() ? QString("Plan %1").arg(i + 1) : name).arg(plan.lines.size()));
    }
    m_planCombo->setEnabled(m_result.plans.size() > 1);
    fillTargets();
}

void PlannerImportDialog::fillTargets() {
    QSignalBlocker blocker(m_targetCombo);
    m_targetCombo->clear();
    int index = m_planCombo->currentIndex();
    if (index >= 0 && index < static_cast<int>(m_result.plans.size())) {
        for (const auto& id : importTargets(m_result.plans[index], m_data))
            m_targetCombo->addItem(QString::fromStdString(m_data.getItemName(id)), QString::fromStdString(id));
    }
    m_targetCombo->setEnabled(m_targetCombo->count() > 1);
    apply();
}

void PlannerImportDialog::apply() {
    m_setup = PlannerSetup{};
    m_loadButton->setEnabled(false);
    auto esc = [](const std::string& s) { return QString::fromStdString(s).toHtmlEscaped(); };
    QString html;
    if (!m_result.format.empty()) html += "<b>Format:</b> " + esc(m_result.format) + "<br>";
    if (!m_result.error.empty()) {
        if (!m_text->toPlainText().trimmed().isEmpty())
            html += "<span style='color:#E05050'>" + esc(m_result.error).replace("\n", "<br>") + "</span>";
        m_details->setHtml(html);
        return;
    }
    int index = m_planCombo->currentIndex();
    if (index < 0 || index >= static_cast<int>(m_result.plans.size())) {
        m_details->setHtml(html);
        return;
    }
    const ImportedPlan& plan = m_result.plans[index];
    m_setup = applyImportedPlan(plan, m_data, m_targetCombo->currentData().toString().toStdString(), m_preferredMachine);

    if (!m_setup.valid) {
        html += "<p style='color:#E05050'>" + esc(m_setup.error).replace("\n", "<br>") + "</p>";
    } else {
        ProductionPlan p = m_data.planProduction(m_setup.targetItem, m_setup.rate, m_setup.options);
        html += QString("<b>Target:</b> %1 at %2 /s — %3 steps, %4 machines, %5 inputs<br>")
                    .arg(esc(m_data.getItemName(m_setup.targetItem)))
                    .arg(m_setup.rate, 0, 'g', 4)
                    .arg(p.stages.size())
                    .arg(p.totalMachines)
                    .arg(p.inputs.size());
        html += "<table cellspacing=4><tr><th align=left>Step</th><th align=left>Recipe</th><th align=left>Machine</th><th>Count</th></tr>";
        for (auto it = p.stages.rbegin(); it != p.stages.rend(); ++it) {
            QString mods;
            auto m = m_setup.modules.find(it->recipeId);
            if (m != m_setup.modules.end()) {
                for (const auto& [id, n] : m->second.modules) mods += QString(" %1×%2").arg(esc(m_data.getItemName(id))).arg(n);
                if (!m->second.beacon.empty()) mods += QString(" + %1 %2").arg(m->second.beaconCount).arg(esc(m_data.getItemName(m->second.beacon)));
            }
            html += QString("<tr><td>%1</td><td>%2</td><td>%3<small>%4</small></td><td align=right>%5</td></tr>")
                        .arg(esc(m_data.getItemName(it->itemId)), esc(it->recipeId), esc(m_data.getItemName(it->machineId)), mods)
                        .arg(it->machinesExact, 0, 'f', 2);
        }
        html += "</table>";
        if (!p.inputs.empty()) {
            QStringList inputs;
            for (const auto& in : p.inputs) inputs << esc(m_data.getItemName(in.itemId)) + QString(" %1/s").arg(in.rate, 0, 'g', 3);
            html += "<p><b>Inputs:</b> " + inputs.join(", ") + "</p>";
        }
        m_loadButton->setEnabled(true);
    }
    if (!m_setup.notes.empty()) {
        html += "<p><b>Notes:</b><ul>";
        for (const auto& n : m_setup.notes) html += "<li>" + esc(n) + "</li>";
        html += "</ul></p>";
    }
    m_details->setHtml(html);
}
