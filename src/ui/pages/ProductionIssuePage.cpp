#include "ui/pages/ProductionIssuePage.h"

#include "core/IssueDepartment.h"
#include "services/InventoryService.h"
#include "services/OfficeTemplateService.h"
#include "ui/dialogs/DocumentTemplateDialog.h"
#include "ui/widgets/ComboBoxSearch.h"
#include "ui/widgets/StockLineTable.h"
#include "ui/widgets/TableExcelExport.h"

#include <QComboBox>
#include <QDateEdit>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QInputDialog>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QScopeGuard>
#include <QSignalBlocker>
#include <QSqlError>
#include <QSqlQuery>
#include <QTableWidget>
#include <QTextEdit>
#include <QUuid>
#include <QVBoxLayout>

#include <cmath>
#include <utility>

namespace {
constexpr int ProductModelRole = Qt::UserRole + 1;
constexpr int ProductNameRole = Qt::UserRole + 2;

double issuedKits(const QList<ProductionDemand> &demands, double perMachine, double plannedKits)
{
    if (demands.isEmpty()) return 0;
    double kits = plannedKits;
    for (const auto &line : demands) {
        if (line.unitUsage <= 0) continue;
        kits = qMin(kits, line.issued * perMachine / line.unitUsage);
    }
    return kits + 0.0000001 >= plannedKits ? plannedKits : std::floor(qMax(0.0, kits) + 0.0000001);
}
}

ProductionIssuePage::ProductionIssuePage(QSqlDatabase database,
                                         Session session,
                                         QWidget *parent)
    : QWidget(parent), m_database(std::move(database)), m_session(std::move(session))
{
    setObjectName(QStringLiteral("pageRoot"));
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    auto *pageScroll = new QScrollArea(this);
    pageScroll->setWidgetResizable(true);
    pageScroll->setFrameShape(QFrame::NoFrame);
    pageScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *pageBody = new QWidget(pageScroll);
    pageBody->setObjectName(QStringLiteral("pageRoot"));
    auto *pageLayout = new QVBoxLayout(pageBody);
    pageLayout->setContentsMargins(20, 20, 20, 20);
    pageLayout->setSpacing(12);
    pageLayout->setSizeConstraint(QLayout::SetMinimumSize);

    auto *panel = new QFrame(pageBody);
    panel->setObjectName(QStringLiteral("panel"));
    auto *panelLayout = new QVBoxLayout(panel);
    panelLayout->setContentsMargins(20, 18, 20, 20);
    m_heading = new QLabel(QStringLiteral("新建领料单"), panel);
    m_heading->setStyleSheet(QStringLiteral("font-size:17px;font-weight:600;"));
    panelLayout->addWidget(m_heading);

    auto *headerForm = new QFormLayout;
    headerForm->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    m_issueTypeCombo = new QComboBox(panel);
    m_issueTypeCombo->addItem(QStringLiteral("生产领料（可导入BOM用料）"), QStringLiteral("SCLL"));
    m_issueTypeCombo->addItem(QStringLiteral("售后领料"), QStringLiteral("SHLL"));
    m_issueTypeCombo->addItem(QStringLiteral("研发领料"), QStringLiteral("YFLL"));
    m_issueTypeCombo->addItem(QStringLiteral("其他领料"), QStringLiteral("QTLL"));
    m_productCombo = new QComboBox(panel);
    m_productCombo->setMinimumWidth(400); // 最小宽度
    ComboBoxSearch::enableContainsSearch(
        m_productCombo, QStringLiteral("输入产品名称检索"));
    m_productModelEdit = new QLineEdit(panel);
    m_productModelEdit->setReadOnly(true);
    m_productModelEdit->setPlaceholderText(QStringLiteral("选择产品名称后自动显示"));
    m_batchEdit = new QLineEdit(panel);
    m_batchEdit->setPlaceholderText(QStringLiteral("例如 PROD-202609-001"));
    m_issueQuantity = new QDoubleSpinBox(panel);
    m_issueQuantity->setObjectName(QStringLiteral("productionPlanQuantity"));
    m_issueQuantity->setDecimals(0);
    m_issueQuantity->setRange(1, 999999999999.0);
    m_issueQuantity->setValue(1.0);
    m_dateEdit = new QDateEdit(QDate::currentDate(), panel);
    m_dateEdit->setCalendarPopup(true);
    m_dateEdit->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
    m_handlerEdit = new QLineEdit(m_session.displayName, panel);
    m_handlerEdit->setProperty("currentUserDefault", true);
    m_handlerEdit->setProperty("lastCurrentUserDefault", m_session.displayName);
    m_numberLabel = new QLabel(QStringLiteral("提交时自动生成"), panel);
    m_numberLabel->setObjectName(QStringLiteral("mutedText"));
    m_notesEdit = new QTextEdit(panel);
    m_notesEdit->setMaximumHeight(65);
    headerForm->addRow(QStringLiteral("领料类型 *"), m_issueTypeCombo);
    headerForm->addRow(QStringLiteral("领料日期 *"), m_dateEdit);
    headerForm->addRow(QStringLiteral("领料人员"), m_handlerEdit);
    headerForm->addRow(QStringLiteral("领料单号"), m_numberLabel);
    headerForm->addRow(QStringLiteral("产品名称"), m_productCombo);
    headerForm->addRow(QStringLiteral("产品型号"), m_productModelEdit);
    headerForm->addRow(QStringLiteral("备注"), m_notesEdit);
    panelLayout->addLayout(headerForm);

    m_productionFieldsGroup = new QGroupBox(QStringLiteral("整机生产任务 / 半成品分次领料（可选）"), panel);
    auto *productionForm = new QFormLayout(m_productionFieldsGroup);
    productionForm->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    productionForm->addRow(QStringLiteral("生产批次"), m_batchEdit);
    m_quantityLabel = new QLabel(QStringLiteral("批次计划台数"), m_productionFieldsGroup);
    productionForm->addRow(m_quantityLabel, m_issueQuantity);
    m_taskCombo = new QComboBox(m_productionFieldsGroup);
    m_taskCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_taskCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    ComboBoxSearch::enableContainsSearch(m_taskCombo, QStringLiteral("按整机生产批次选择任务"));
    productionForm->insertRow(0, QStringLiteral("继续已有任务"), m_taskCombo);
    m_stageCombo = new QComboBox(m_productionFieldsGroup);
    m_stageCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_stageCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    productionForm->addRow(QStringLiteral("本次领料组件 / 阶段"), m_stageCombo);
    m_componentQuantity = new QDoubleSpinBox(m_productionFieldsGroup);
    m_componentQuantity->setObjectName(QStringLiteral("productionComponentQuantity"));
    m_componentQuantity->setDecimals(6);
    m_componentQuantity->setRange(0.000001, 999999999999.0);
    m_componentQuantity->setKeyboardTracking(false);
    m_componentQuantity->setValue(1);
    m_componentQuantity->setToolTip(QStringLiteral("填写本次要领齐的组件数量。已领过的配套物料自动抵扣，实领数量可逐行调整。"));
    productionForm->addRow(QStringLiteral("本次组件数量"), m_componentQuantity);
    m_stageSummary = new QLabel(m_productionFieldsGroup);
    m_stageSummary->setWordWrap(true);
    productionForm->addRow(m_stageSummary);
    m_demandTable = new QTableWidget(0, 5, m_productionFieldsGroup);
    m_demandTable->setHorizontalHeaderLabels({QStringLiteral("物料编码"),QStringLiteral("物料名称"),
        QStringLiteral("计划用量"),QStringLiteral("已领（扣除退料/撤销）"),QStringLiteral("未领数量")});
    m_demandTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_demandTable->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_demandTable->horizontalHeader()->setStretchLastSection(true);
    m_demandTable->setMinimumHeight(160);
    productionForm->addRow(m_demandTable);
    m_remainingButton = new QPushButton(QStringLiteral("带入本阶段未领物料"), m_productionFieldsGroup);
    auto *progressFullscreen = new QPushButton(QStringLiteral("全屏查看用料进度"), m_productionFieldsGroup);
    productionForm->addRow(m_remainingButton, progressFullscreen);
    connect(m_remainingButton, &QPushButton::clicked, this, [this] { importStageBom(true); });
    connect(progressFullscreen, &QPushButton::clicked, this, [this] {
        TableExcelExport::fullScreenTable(m_demandTable, QStringLiteral("生产阶段用料进度"), this,
                                        [this] { refreshStageProgress(); });
    });
    m_processBomButton = new QPushButton(QStringLiteral("按工艺组领料"), m_productionFieldsGroup);
    productionForm->addRow(QStringLiteral("工艺 BOM"), m_processBomButton);
    connect(m_processBomButton, &QPushButton::clicked, this, &ProductionIssuePage::importProcessBom);
    panelLayout->addWidget(m_productionFieldsGroup);

    m_lines = new StockLineTable(m_database, StockLineTable::Mode::Outbound, panel);
    m_lines->setKeepEmptyWhenNoRows(true);
    m_lines->setIssueOptionsMode(true);
    m_lines->setProductionUsageMode(true);
    m_lines->setProductionQuantity(m_issueQuantity->value());
    m_submitButton = new QPushButton(QStringLiteral("确认并领料"), m_lines);
    m_submitButton->setProperty("primary", true);
    m_submitButton->setFixedSize(110, 34);
    m_submitButton->setEnabled(m_session.canPostProduction());
    m_lines->addToolbarAction(m_submitButton);
    m_usageHint = new QLabel(
        QStringLiteral("按生产批次选择工艺 BOM 中的工艺组，带入剩余未领物料。"),
        panel);
    m_usageHint->setObjectName(QStringLiteral("mutedText"));
    m_usageHint->setWordWrap(true);
    panelLayout->addWidget(m_usageHint);
    panelLayout->addWidget(m_lines);
    pageLayout->addWidget(panel);

    auto *recentPanel = new QFrame(pageBody);
    recentPanel->setObjectName(QStringLiteral("panel"));
    auto *recentLayout = new QVBoxLayout(recentPanel);
    auto *recentToolbar = new QHBoxLayout;
    m_recentHeading = new QLabel(recentPanel);
    recentToolbar->addWidget(m_recentHeading);
    recentToolbar->addStretch();
    auto *editRecentButton = new QPushButton(QStringLiteral("修改单据"), recentPanel);
    editRecentButton->setProperty("primary", true);
    auto *fullScreenRecentButton = new QPushButton(QStringLiteral("全屏显示"), recentPanel);
    recentToolbar->addWidget(editRecentButton);
    recentToolbar->addWidget(fullScreenRecentButton);
    recentLayout->addLayout(recentToolbar);
    m_recentTable = new QTableWidget(0, 6, recentPanel);
    m_recentTable->setProperty("businessDocumentTable", true);
    m_recentTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_recentTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_recentTable->horizontalHeader()->setStretchLastSection(true);
    m_recentTable->setMinimumHeight(180);
    recentLayout->addWidget(m_recentTable);
    pageLayout->addWidget(recentPanel, 1);
    pageScroll->setWidget(pageBody);
    root->addWidget(pageScroll);

    connect(editRecentButton, &QPushButton::clicked, this, [this] {
        TableExcelExport::editSelectedBusinessDocument(
            m_recentTable, this, [this] { refreshProductionStages(); });
    });
    connect(m_recentTable, &QTableWidget::cellDoubleClicked, this,
            [this](int row, int) {
        m_recentTable->setCurrentCell(row, 0);
        m_recentTable->selectRow(row);
        TableExcelExport::editSelectedBusinessDocument(
            m_recentTable, m_recentTable->window(),
            [this] { refreshProductionStages(); }, this->window());
    });
    connect(fullScreenRecentButton, &QPushButton::clicked, this, [this] {
        TableExcelExport::fullScreenTable(
            m_recentTable, m_recentHeading->text(), this, [this] { refreshProductionStages(); });
    });
    connect(m_submitButton, &QPushButton::clicked, this, &ProductionIssuePage::submit);
    connect(m_issueQuantity, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this] {
        if (m_taskRunId == 0) updateStageChoices();
        refreshStageProgress();
    });
    connect(m_taskCombo, qOverload<int>(&QComboBox::activated), this, [this] { selectProductionTask(); });
    connect(m_stageCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
        m_defaultComponentQuantity = true;
        m_lines->clearLines();
        refreshStageProgress();
        prefillComponent();
    });
    connect(m_componentQuantity, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this] {
        m_defaultComponentQuantity = false;
        refreshStageProgress();
        prefillComponent();
    });
    connect(m_batchEdit, &QLineEdit::editingFinished, this, [this] {
        if (m_batchEdit->property("lastStageBatch").toString() == m_batchEdit->text().trimmed()) return;
        m_lines->clearLines();
        refreshProductionStages();
        prefillComponent();
    });
    connect(m_lines, &StockLineTable::productionBomRequested,
            this, &ProductionIssuePage::importProductBom);
    connect(m_issueTypeCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
        m_lines->clearLines();
        updateIssueType();
        refreshRecentDocuments();
    });
    connect(m_productCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
        m_lines->clearLines();
        m_batchEdit->clear();
        m_productModelEdit->setText(
            m_productCombo->currentData(ProductModelRole).toString());
        updateIssueType();
        refreshProductionStages();
    });
    updateIssueType();
    resetSubmissionToken();
    refreshReferenceData();
}

void ProductionIssuePage::resetSubmissionToken()
{
    m_submissionToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
}

void ProductionIssuePage::updateIssueType()
{
    const bool production = m_issueTypeCombo->currentData().toString() == QStringLiteral("SCLL");
    const bool hasProductionProduct = production
        && m_productCombo->currentData().toLongLong() > 0;
    m_productModelEdit->setText(
        m_productCombo->currentData(ProductModelRole).toString());
    m_productionFieldsGroup->setVisible(production);
    m_batchEdit->setEnabled(hasProductionProduct);
    m_issueQuantity->setEnabled(hasProductionProduct);
    m_processBomButton->setEnabled(hasProductionProduct && m_session.canPostProduction());
    if (m_stageCombo && !m_stageCombo->currentData().toString().isEmpty()) m_processBomButton->setEnabled(false);
    m_lines->setIssueType(m_issueTypeCombo->currentData().toString());
    m_lines->setProductionUsageMode(hasProductionProduct);
    m_lines->setMaterialCategoryFilter(QString());
    m_heading->setText(QStringLiteral("新建%1单")
                           .arg(m_issueTypeCombo->currentText().section(QStringLiteral("（"), 0, 0)));
    m_usageHint->setText(
        production
            ? (hasProductionProduct
                ? QStringLiteral("选择生产批次、领料组件，填写本次组件数量后会带入剩余物料。可逐行调整库存批次和实领数量。")
                : QStringLiteral("生产信息可以不填。当前为直接领料模式，可逐项添加物料并手工填写领用数量；选择成品后可导入BOM并按台数计算。"))
            : QStringLiteral("点击“添加物料”逐项选择本次领用的物料、仓库、库位、批次和数量。"));
    m_submitButton->setEnabled(m_session.canPostProduction());
}

void ProductionIssuePage::refreshReferenceData()
{
    const QVariant selected = m_productCombo->currentData();
    const QSignalBlocker productBlocker(m_productCombo);
    m_productCombo->clear();
    m_productCombo->addItem(QStringLiteral("不选择产品"), qlonglong(0));
    m_productCombo->setItemData(0, QString(), ProductModelRole);
    m_productCombo->setItemData(0, QString(), ProductNameRole);
    QSqlQuery products(m_database);
    products.exec(QStringLiteral(
        "SELECT m.id,m.code,m.name,m.specification FROM materials m "
        "JOIN material_categories c ON c.id=m.category_id "
        "WHERE m.is_active=1 AND c.code='FINISHED' ORDER BY m.name,m.code"));
    while (products.next()) {
        const int index = m_productCombo->count();
        m_productCombo->addItem(products.value(2).toString(), products.value(0));
        m_productCombo->setItemData(index, products.value(3), ProductModelRole);
        m_productCombo->setItemData(index, products.value(2), ProductNameRole);
        m_productCombo->setItemData(
            index,
            QStringLiteral("%1  |  %2  |  %3")
                .arg(products.value(2).toString(), products.value(3).toString(),
                     products.value(1).toString()),
            Qt::ToolTipRole);
    }
    const int selectedIndex = m_productCombo->findData(selected);
    m_productCombo->setCurrentIndex(selectedIndex >= 0 ? selectedIndex : 0);
    m_lines->refreshReferenceData();
    {
        const QSignalBlocker taskBlocker(m_taskCombo);
        m_taskCombo->clear();
        m_taskCombo->addItem(QStringLiteral("新生产批次 / 手工填写"), qlonglong(0));
        QSqlQuery runs(m_database);
        if (runs.exec(QStringLiteral("SELECT id,batch_no,product_name FROM production_runs ORDER BY id DESC"))) {
            while (runs.next()) m_taskCombo->addItem(runs.value(1).toString() + QStringLiteral(" - ") + runs.value(2).toString(), runs.value(0));
        }
    }
    refreshProductionStages();
    updateIssueType();
}

void ProductionIssuePage::importProcessBom()
{
    QStringList stages;
    for (int i = 1; i < m_stageCombo->count(); ++i) stages.append(m_stageCombo->itemText(i));
    if (stages.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("尚无可领料阶段"),
            QStringLiteral("请先在物料维护的工艺 BOM 中填写该成品的装配和半成品用料。"));
        return;
    }
    QInputDialog choice(this);
    choice.setWindowTitle(QStringLiteral("按阶段领料"));
    choice.setLabelText(QStringLiteral("选择本次领料阶段"));
    choice.setComboBoxItems(stages);
    if (choice.exec() != QDialog::Accepted) return;
    m_stageCombo->setCurrentIndex(choice.findChild<QComboBox *>()->currentIndex() + 1);
}

void ProductionIssuePage::selectProductionTask()
{
    const auto id = m_taskCombo->currentData().toLongLong();
    m_lines->clearLines();
    if (id <= 0) {
        m_batchEdit->clear(); m_issueQuantity->setEnabled(true);
        refreshProductionStages(); return;
    }
    QSqlQuery q(m_database);
    q.prepare(QStringLiteral("SELECT batch_no,product_material_id FROM production_runs WHERE id=?"));
    q.addBindValue(id);
    if (!q.exec() || !q.next()) return;
    const int index = m_productCombo->findData(q.value(1));
    if (index < 0) { QMessageBox::warning(this, QStringLiteral("任务不可用"), QStringLiteral("该任务成品已停用或不存在。")); return; }
    const QSignalBlocker productBlock(m_productCombo);
    m_productCombo->setCurrentIndex(index);
    m_batchEdit->setText(q.value(0).toString());
    updateIssueType();
    refreshProductionStages();
    prefillComponent();
}

void ProductionIssuePage::refreshProductionStages()
{
    const auto refreshDocuments = qScopeGuard([this] { refreshRecentDocuments(); });
    const auto previousRunId = m_taskRunId;
    m_batchEdit->setProperty("lastStageBatch", m_batchEdit->text().trimmed());
    const QString previous = m_stageCombo->currentData().toString();
    const bool hadStages = m_stageCombo->count() > 1;
    const QSignalBlocker blocker(m_stageCombo);
    m_stageCombo->clear();
    m_stageCombo->addItem(QStringLiteral("手工领料（不统计阶段进度）"), QString());
    m_remainingButton->setEnabled(false);
    m_demandTable->setRowCount(0);
    const auto previousFingerprint = m_bomFingerprint;
    m_task = ProductionTask{};
    m_taskRunId = 0;
    m_history = {};
    m_savedPlanQuantity = 0;
    m_quantityLabel->setText(QStringLiteral("批次计划台数"));
    m_bomFingerprint.clear();
    const auto productId = m_productCombo->currentData().toLongLong();
    m_issueQuantity->setEnabled(productId > 0);
    if (productId <= 0) { refreshStageProgress(); return; }
    QSqlQuery run(m_database);
    run.prepare(QStringLiteral("SELECT id,planned_quantity FROM production_runs WHERE product_material_id=? AND batch_no=?"));
    run.addBindValue(productId);
    run.addBindValue(m_batchEdit->text().trimmed().toUpper());
    if (!run.exec()) { m_stageSummary->setText(run.lastError().text()); return; }
    if (run.next()) {
        m_taskRunId = run.value(0).toLongLong();
        m_savedPlanQuantity = run.value(1).toDouble();
        m_quantityLabel->setText(QStringLiteral("本次参考台数（批次计划 %1 台）").arg(m_savedPlanQuantity, 0, 'g', 12));
    }
    QString error;
    if (!ProductionTask::loadForPosting(m_database, m_taskRunId, productId, m_task, &error)) {
        m_stageSummary->setText(error); return;
    }
    m_bomFingerprint = m_task.fingerprint();
    if (!previousFingerprint.isEmpty() && previousFingerprint != m_bomFingerprint)
        m_lines->clearLines();
    if (!m_task.issueHistory(m_database, m_taskRunId, m_history, &error)) {
        m_stageSummary->setText(error);
        return;
    }
    if (m_history.hasUnassignedIssues) m_stageCombo->setItemText(0, QStringLiteral("整批汇总（含未分阶段记录）"));
    updateStageChoices();
    const int index = m_stageCombo->findData(previous);
    int selectedStage = index;
    if (index < 0 || (!hadStages && index == 0)) selectedStage = m_stageCombo->count() > 1 ? 1 : 0;
    if (previousRunId != m_taskRunId && m_history.hasUnassignedIssues) selectedStage = 0;
    m_stageCombo->setCurrentIndex(selectedStage);
    if (previousRunId != m_taskRunId || previousFingerprint != m_bomFingerprint
        || previous != m_stageCombo->currentData().toString()) m_defaultComponentQuantity = true;
    const QSignalBlocker taskBlocker(m_taskCombo);
    const int taskIndex = m_taskCombo->findData(m_taskRunId);
    m_taskCombo->setCurrentIndex(taskIndex >= 0 ? taskIndex : 0);
    refreshStageProgress();
}

void ProductionIssuePage::updateStageChoices()
{
    const QSignalBlocker blocker(m_stageCombo);
    QString error;
    const auto stages = m_task.issueStages();
    for (const auto &s : stages) {
        QList<ProductionDemand> demands;
        QString text;
        if (m_task.demand(m_history, s.key, taskPlanQuantity(), demands, &error)) {
            if (demands.isEmpty()) continue;
            int pending = 0;
            for (const auto &d : demands) if (d.remaining() > 0.0000001) ++pending;
            const double planned = taskPlanQuantity() * s.perMachine;
            text = QStringLiteral("%1（用料领齐 %2/%3 组，未领 %4 种）").arg(m_task.stagePath(s.key))
                .arg(issuedKits(demands, s.perMachine, planned), 0, 'g', 12).arg(planned, 0, 'g', 12).arg(pending);
        } else {
            text = QStringLiteral("%1（无法带入用料）").arg(m_task.stagePath(s.key));
        }
        const int index = m_stageCombo->findData(s.key);
        if (index < 0) m_stageCombo->addItem(text, s.key);
        else m_stageCombo->setItemText(index, text);
    }
}

double ProductionIssuePage::taskPlanQuantity() const
{
    return m_taskRunId > 0 ? m_savedPlanQuantity : m_issueQuantity->value();
}

void ProductionIssuePage::refreshStageProgress()
{
    const auto key = m_stageCombo->currentData().toString();
    const auto *currentStage = m_task.stage(key);
    const double perMachine = currentStage ? currentStage->perMachine : 1;
    m_componentQuantity->setEnabled(currentStage != nullptr);
    if (m_defaultComponentQuantity) {
        const QSignalBlocker block(m_componentQuantity);
        m_componentQuantity->setValue(m_issueQuantity->value() * perMachine);
    }
    m_lines->setProductionQuantity(currentStage ? m_componentQuantity->value() / perMachine : m_issueQuantity->value());
    m_demandTable->setRowCount(0);
    m_processBomButton->setEnabled(key.isEmpty() && m_productCombo->currentData().toLongLong() > 0 && m_session.canPostProduction());
    m_remainingButton->setEnabled(false);
    if (key.isEmpty() && !m_history.hasUnassignedIssues) {
        const bool missingRecipe = m_task.usesProcessBom() && m_task.issueStages().isEmpty();
        m_stageSummary->setText(missingRecipe
            ? QStringLiteral("该成品尚无工艺 BOM。要分阶段领料，请先在“物料维护 → 工艺BOM”中维护工艺组。")
            : QStringLiteral("手工模式不统计阶段未领数量。"));
        return;
    }
    QList<ProductionDemand> demands;
    QString error;
    const bool loaded = key.isEmpty()
        ? m_task.batchDemand(m_database, m_taskRunId, taskPlanQuantity(), demands, &error)
        : m_task.demand(m_history, key, taskPlanQuantity(), demands, &error);
    if (!loaded) {
        m_stageSummary->setText(error); return;
    }
    const auto unassignedQuantities = m_history.issuedByStage.value(QString());
    bool pending = false;
    for (const auto &d : demands) {
        const int row = m_demandTable->rowCount(); m_demandTable->insertRow(row);
        const double unassigned = key.isEmpty() ? 0 : unassignedQuantities.value(d.materialId);
        const double confirmed = qMax(0.0, d.remaining() - unassigned);
        if (confirmed > 0.0000001) pending = true;
        QString remaining = QString::number(d.remaining(),'g',12);
        if (unassigned > 0.0000001 && d.remaining() > 0.0000001)
            remaining = QStringLiteral("%1～%2（待核对）").arg(confirmed, 0, 'g', 12).arg(remaining);
        const QStringList values{d.code, d.name, QString::number(d.required,'g',12),
            QString::number(d.issued,'g',12), remaining};
        for (int col = 0; col < values.size(); ++col) m_demandTable->setItem(row,col,new QTableWidgetItem(values.at(col)));
    }
    const auto *stage = m_task.stage(key);
    m_remainingButton->setEnabled(pending && m_session.canPostProduction());
    if (key.isEmpty()) {
        m_stageSummary->setText(QStringLiteral("部分旧领料明细的备注无法确定组件。此处汇总整批领料，可选择上方组件查看已归属的明细。"));
        return;
    }
    const QString unassigned = m_history.hasUnassignedIssues
        ? QStringLiteral(" 有未分阶段明细的物料显示未领范围，自动带入取下限。") : QString();
    if (m_task.usesProcessBom() && key != QStringLiteral("0")) {
        const double planned = taskPlanQuantity() * perMachine;
        const double complete = issuedKits(demands, perMachine, planned);
        m_stageSummary->setText(QStringLiteral("%1，每台 %2 组，整批计划 %3 组。用料已领齐 %4 组，待领齐 %5 组。%6")
            .arg(stage->name).arg(perMachine, 0, 'g', 12).arg(planned, 0, 'g', 12)
            .arg(complete, 0, 'g', 12).arg(planned - complete, 0, 'g', 12).arg(unassigned));
        return;
    }
    const double received = m_task.stageReceived(m_database, m_taskRunId, key, &error);
    if (received < 0) { m_stageSummary->setText(error); return; }
    m_stageSummary->setText(QStringLiteral("%1：计划 %2，已完工入库 %3。仅带出本阶段用料，遇到下级半成品直接领其库存；可使用其他任务生产的库存批号。")
        .arg(stage->name).arg(taskPlanQuantity() * perMachine,0,'g',12).arg(received,0,'g',12) + unassigned);
}

void ProductionIssuePage::prefillComponent()
{
    if (m_batchEdit->text().trimmed().isEmpty() || !m_session.canPostProduction()
        || m_issueTypeCombo->currentData() != QStringLiteral("SCLL")
        || !m_task.stage(m_stageCombo->currentData().toString())) return;
    if (!importStageBom(true, false)) m_lines->clearLines();
}

bool ProductionIssuePage::importStageBom(bool useRemaining, bool interactive)
{
    if (m_batchEdit->text().trimmed().isEmpty()) {
        QMessageBox::information(this, QStringLiteral("填写生产批次"), QStringLiteral("请先填写整机生产批次，后续分次领料会关联此任务。"));
        return false;
    }
    const auto key = m_stageCombo->currentData().toString();
    const auto *stage = m_task.stage(key);
    QList<ProductionDemand> demand;
    QString error;
    const double equivalentMachines = stage ? m_componentQuantity->value() / stage->perMachine
                                           : m_issueQuantity->value();
    const double count = useRemaining ? taskPlanQuantity() : equivalentMachines;
    if (m_taskRunId > 0) {
        ProductionIssueHistory latest;
        if (!m_task.issueHistory(m_database, m_taskRunId, latest, &error)) {
            if (interactive) QMessageBox::warning(this, QStringLiteral("读取领料记录失败"), error);
            else m_stageSummary->setText(error);
            return false;
        }
        m_history = std::move(latest);
        updateStageChoices();
        refreshStageProgress();
    }
    const bool loaded = key.isEmpty() && m_history.hasUnassignedIssues
        ? m_task.batchDemand(m_database, m_taskRunId, count, demand, &error)
        : m_task.demand(m_history, key, count, demand, &error);
    if (!loaded) {
        if (interactive) QMessageBox::warning(this, QStringLiteral("读取阶段用料失败"), error);
        else m_stageSummary->setText(error);
        return false;
    }
    QList<QPair<qlonglong, double>> materials;
    const auto unassigned = m_history.issuedByStage.value(QString());
    double targetMachines = count;
    if (useRemaining && stage) {
        const double planned = count * stage->perMachine;
        const double complete = issuedKits(demand, stage->perMachine, planned);
        targetMachines = qMin(planned, complete + m_componentQuantity->value()) / stage->perMachine;
    }
    for (auto &d : demand) {
        if (useRemaining && stage) {
            // Start at the first incomplete kit so parts issued ahead of others carry forward.
            d.required = qMin(d.required, d.unitUsage * targetMachines);
            d.issued += unassigned.value(d.materialId);
        }
        if ((useRemaining && d.remaining() > 0.0000001) || (!useRemaining && d.unitUsage > 0))
            materials.append({d.materialId, d.unitUsage});
    }
    if (materials.isEmpty()) {
        refreshStageProgress();
        if (interactive) QMessageBox::information(this, QStringLiteral("阶段用料"), QStringLiteral("当前没有符合条件的阶段用料。"));
        return false;
    }
    if (interactive) {
        const auto prompt = useRemaining ? QStringLiteral("按本次需求、未领数量和所选库存批次的可用量替换当前明细？")
            : stage ? QStringLiteral("按本次 %1 组的完整 BOM 用量替换当前明细？").arg(m_componentQuantity->value(), 0, 'g', 12)
                    : QStringLiteral("按本次 %1 台的完整 BOM 用量替换当前明细？").arg(count, 0, 'g', 12);
        if (QMessageBox::question(this, QStringLiteral("带入本阶段用料"), prompt) != QMessageBox::Yes) return false;
    }
    const bool ok = useRemaining ? m_lines->setProductionRemaining(demand, &error)
                                 : m_lines->setProductionMaterials(materials, &error);
    if (ok && stage) m_defaultComponentQuantity = false;
    if (!ok) {
        if (interactive) QMessageBox::warning(this, QStringLiteral("带入失败"), error);
        else m_stageSummary->setText(m_stageSummary->text() + QStringLiteral(" ") + error);
    }
    return ok;
}

void ProductionIssuePage::importProductBom()
{
    if (m_history.hasUnassignedIssues || !m_stageCombo->currentData().toString().isEmpty()) {
        importStageBom(false);
        return;
    }
    importProcessBom();
}

void ProductionIssuePage::refreshRecentDocuments()
{
    m_recentTable->setRowCount(0);
    QSqlQuery query(m_database);
    const bool batchSelected = m_taskRunId > 0 && m_issueTypeCombo->currentData() == QStringLiteral("SCLL");
    QStringList headers;
    if (batchSelected) {
        m_recentHeading->setText(QStringLiteral("生产批次 %1 的领料明细").arg(m_batchEdit->text().trimmed()));
        headers = {tr("单据号"), tr("日期"), tr("领料阶段"), tr("物料编码"), tr("物料名称"),
                   tr("库存批次"), tr("领料数量"), tr("退料数量"), tr("撤销数量"), tr("净领数量")};
        query.prepare(QStringLiteral(
            "SELECT d.id,d.document_no,d.document_date,i.id,m.code,m.name,i.batch_no,"
            "i.quantity,i.returned_quantity,i.reversed_quantity,i.quantity-i.returned_quantity-i.reversed_quantity "
            "FROM business_documents d JOIN business_document_items i ON i.document_id=d.id "
            "JOIN materials m ON m.id=i.material_id "
            "WHERE d.production_run_id=? AND d.document_type='SCLL' "
            "AND d.status IN ('POSTED','PARTIALLY_REVERSED','REVERSED') "
            "AND EXISTS(SELECT 1 FROM inventory_ledger l WHERE l.document_item_id=i.id AND l.business_type='SCLL') "
            "ORDER BY d.id DESC,i.line_number"));
        query.addBindValue(m_taskRunId);
    } else {
        m_recentHeading->setText(QStringLiteral("近期领料单"));
        headers = {tr("单据号"), tr("领料类型"), tr("日期"), tr("生产批次"), tr("成品"), tr("明细数")};
        query.prepare(QStringLiteral(
        "SELECT d.id,d.document_no,CASE d.document_type "
        "WHEN 'SCLL' THEN '生产领料' WHEN 'SHLL' THEN '售后领料' "
        "WHEN 'YFLL' THEN '研发领料' WHEN 'QTLL' THEN '其他领料' "
        "WHEN 'WXLY' THEN '售后领料（历史）' WHEN 'YPLY' THEN '研发领料（历史）' "
        "ELSE '其他领料（历史）' END,d.document_date,"
        "COALESCE(p.batch_no,''),COALESCE(p.product_name,''),COUNT(i.id) "
        "FROM business_documents d LEFT JOIN production_runs p ON p.id=d.production_run_id "
        "LEFT JOIN business_document_items i ON i.document_id=d.id "
        "WHERE d.status<>'REVERSED' AND ("
        "d.document_type IN ('SCLL','SHLL','YFLL','QTLL') OR "
        "(d.document_type IN ('WXLY','YPLY','QTCK') AND (d.purpose LIKE '%领料%' OR EXISTS("
        "SELECT 1 FROM document_forms f WHERE f.document_id=d.id AND f.form_kind='productionIssue')))) "
        "GROUP BY d.id,p.id ORDER BY d.id DESC")
            + (m_recentTable->property("tableFullScreenActive").toBool() ? QString() : QStringLiteral(" LIMIT 20")));
    }
    m_recentTable->setColumnCount(headers.size());
    m_recentTable->setHorizontalHeaderLabels(headers);
    if (!query.exec()) {
        m_recentHeading->setText(QStringLiteral("读取领料记录失败：%1").arg(query.lastError().text()));
        return;
    }
    while (query.next()) {
        const int row = m_recentTable->rowCount();
        m_recentTable->insertRow(row);
        for (int column = 0; column < headers.size(); ++column) {
            QString value = query.value(column + 1).toString();
            if (batchSelected && column == 2) {
                const auto *stage = m_task.stage(m_history.stageByItem.value(query.value(3).toLongLong()));
                value = stage ? stage->name : QStringLiteral("未分阶段");
            }
            auto *item = new QTableWidgetItem(value);
            item->setData(Qt::UserRole, query.value(0));
            m_recentTable->setItem(row, column, item);
        }
    }
}

void ProductionIssuePage::submit()
{
    const QString issueType = m_issueTypeCombo->currentData().toString();
    const bool production = issueType == QStringLiteral("SCLL");
    const QString issueName = m_issueTypeCombo->currentText().section(QStringLiteral("（"), 0, 0);
    const qlonglong productId = m_productCombo->currentData().toLongLong();
    const bool hasProduct = productId > 0;
    const bool hasBatch = !m_batchEdit->text().trimmed().isEmpty();
    const bool hasProductionContext = production && hasProduct && hasBatch;
    if (production && hasProduct != hasBatch) {
        QMessageBox::warning(this, QStringLiteral("资料不完整"),
                             QStringLiteral("生产信息可以全部不填；如需填写，请同时选择成品并填写生产批次。"));
        return;
    }
    QString error;
    QList<StockMovementRequest> movementLines = m_lines->lines(&error);
    if (movementLines.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("领料明细有误"), error);
        return;
    }

    OfficeTemplateDocument issueForm;
    issueForm.kind = OfficeFormKind::ProductionIssue;
    issueForm.documentNumber = QStringLiteral("提交后自动生成");
    issueForm.documentDate = m_dateEdit->date();
    issueForm.fields.insert(QStringLiteral("handler"), m_handlerEdit->text().trimmed());
    issueForm.fields.insert(QStringLiteral("notes"), m_notesEdit->toPlainText().trimmed());
    issueForm.fields.insert(QStringLiteral("issueType"), issueType);
    issueForm.fields.insert(QStringLiteral("hasProductionContext"),
                            hasProductionContext ? QStringLiteral("1") : QStringLiteral("0"));
    issueForm.fields.insert(QStringLiteral("receivingDepartment"),
                            receivingDepartment(issueType));
    if (hasProduct) {
        issueForm.fields.insert(QStringLiteral("productName"),
                                m_productCombo->currentData(ProductNameRole).toString());
        issueForm.fields.insert(QStringLiteral("productModel"),
                                m_productModelEdit->text().trimmed());
    }
    if (hasProductionContext) {
        issueForm.fields.insert(QStringLiteral("productionBatch"), m_batchEdit->text().trimmed());
        issueForm.fields.insert(QStringLiteral("plannedQuantity"),
                                QString::number(m_issueQuantity->value(), 'g', 12));
        const auto *stage = m_task.stage(m_stageCombo->currentData().toString());
        if (stage) {
            issueForm.fields.insert(QStringLiteral("productName"), stage->name);
            issueForm.fields.insert(QStringLiteral("productModel"), stage->model);
            const QString count = QString::number(m_componentQuantity->value(), 'g', 12);
            issueForm.fields.insert(QStringLiteral("componentQuantity"), count);
            QString notes = issueForm.fields.value(QStringLiteral("notes"));
            if (!notes.isEmpty()) notes += QLatin1Char('\n');
            notes += QStringLiteral("领料组件：%1，本次组件数量：%2").arg(stage->name, count);
            issueForm.fields.insert(QStringLiteral("notes"), notes);
        }
    }
    issueForm.lines = OfficeTemplateService::materialLines(m_database, movementLines, &error);
    if (issueForm.lines.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("无法填写领料单模板"), error);
        return;
    }
    DocumentTemplateDialog issueDialog(issueForm, this);
    if (issueDialog.exec() != QDialog::Accepted) return;
    issueForm = issueDialog.document();
    const int synchronizedLineCount = qMin(static_cast<int>(movementLines.size()),
                                           static_cast<int>(issueForm.lines.size()));
    for (int index = 0; index < synchronizedLineCount; ++index) {
        const OfficeTemplateLine &formLine = issueForm.lines.at(index);
        StockMovementRequest &movement = movementLines[index];
        // 领料明细、确认表单和最终 Excel 始终使用同一份逐行单台用量。
        movement.unitUsage = formLine.unitUsage;
        movement.externalDispatch = formLine.externalQuantity > 0.0;
        movement.secondaryDispatch = formLine.reworkQuantity > 0.0;
        movement.lossMarked = formLine.lossQuantity > 0.0;
        movement.returnToStock = formLine.returnQuantity > 0.0;
        movement.notes = formLine.notes;
    }

    const QString confirmation = hasProductionContext
        ? QStringLiteral("确认向生产批次 %1 提交 %2 条领料明细？库存将按各行实领数量扣减。")
              .arg(m_batchEdit->text().trimmed()).arg(movementLines.size())
        : QStringLiteral("确认提交 %1 条%2明细？库存将整单扣减并生成库存流水。")
              .arg(movementLines.size()).arg(issueName);
    if (QMessageBox::question(this, QStringLiteral("确认%1").arg(issueName), confirmation)
        != QMessageBox::Yes) {
        return;
    }

    StockDocumentRequest document;
    document.documentType = issueType;
    document.documentDate = m_dateEdit->date();
    document.handlerName = m_handlerEdit->text().trimmed();
    document.purpose = issueName;
    document.notes = issueForm.fields.value(QStringLiteral("notes"));
    document.submissionToken = m_submissionToken;
    if (hasProductionContext) {
        document.productionStageKey = m_stageCombo->currentData().toString();
        document.productionBomFingerprint = m_bomFingerprint;
    }
    document.lines = movementLines;

    m_submitButton->setEnabled(false);
    InventoryService service(m_database, m_session.userId);
    PostedDocument posted;
    qlonglong runId = 0;
    bool ok = false;
    if (hasProductionContext) {
        ProductionRunRequest run;
        run.batchNo = m_batchEdit->text().trimmed();
        run.productMaterialId = productId;
        run.plannedQuantity = m_issueQuantity->value();
        ok = service.postProductionIssue(run, document, &posted, &runId, &error);
    } else {
        ok = service.postStockDocument(document, false, &posted, &error);
    }
    m_submitButton->setEnabled(m_session.canPostProduction());
    if (!ok) {
        QMessageBox::warning(this, QStringLiteral("%1失败").arg(issueName), error);
        return;
    }
    m_numberLabel->setText(posted.documentNumber);
    issueForm.documentNumber = posted.documentNumber;
    QString formError;
    if (OfficeTemplateService::attachToDocument(issueForm, m_database, m_session.userId,
                                                posted.documentId, &formError)) {
        QMessageBox::information(
            this, QStringLiteral("%1完成").arg(issueName),
            QStringLiteral("领料单 %1 已生效，模板表单已保存。\n\n文件：%2")
                .arg(posted.documentNumber,
                     QDir::toNativeSeparators(OfficeTemplateService::archiveFilePath(issueForm))));
    } else {
        QMessageBox::warning(
            this, QStringLiteral("领料已完成，但模板处理未全部完成"),
            QStringLiteral("领料单 %1 已生效，但以下保存步骤未完成：\n\n%2")
                .arg(posted.documentNumber, formError));
    }
    resetSubmissionToken();
    m_notesEdit->clear();
    m_lines->clearLines();
    emit stockChanged();
    refreshReferenceData();
}
