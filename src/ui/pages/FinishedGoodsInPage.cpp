#include "ui/pages/FinishedGoodsInPage.h"
#include "services/ProductionTask.h"
#include "services/InspectionService.h"

#include "services/InventoryService.h"
#include "services/OfficeTemplateService.h"
#include "ui/dialogs/DocumentTemplateDialog.h"
#include "ui/widgets/ComboBoxSearch.h"
#include "ui/widgets/TableExcelExport.h"

#include <QAbstractItemView>
#include <QComboBox>
#include <QDateEdit>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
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
constexpr int ProductMaterialRole = Qt::UserRole + 1;
constexpr int ProductCodeRole = Qt::UserRole + 2;
constexpr int ProductNameRole = Qt::UserRole + 3;
constexpr int ProductModelRole = Qt::UserRole + 4;
constexpr int PlannedRole = Qt::UserRole + 5;
constexpr int DefaultWarehouseRole = Qt::UserRole + 6;
constexpr int DefaultLocationRole = Qt::UserRole + 7;
constexpr int RequireSerialRole = Qt::UserRole + 8;
constexpr int RequireBatchRole = Qt::UserRole + 9;
constexpr int ProductionBatchRole = Qt::UserRole + 10;
constexpr int ExternalProductionRole = Qt::UserRole + 11;
}

FinishedGoodsInPage::FinishedGoodsInPage(QSqlDatabase database,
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
    panel->setMaximumWidth(980);
    auto *panelLayout = new QVBoxLayout(panel);
    panelLayout->setContentsMargins(22, 20, 22, 22);
    auto *heading = new QLabel(QStringLiteral("完工入库（成品 / 半成品）"), panel);
    heading->setStyleSheet(QStringLiteral("font-size:17px;font-weight:600;"));
    panelLayout->addWidget(heading);

    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    m_runCombo = new QComboBox(panel);
    ComboBoxSearch::enableContainsSearch(
        m_runCombo, QStringLiteral("输入生产批次、成品编码或名称检索"));
    m_batchEdit = new QLineEdit(panel);
    m_batchEdit->setObjectName(QStringLiteral("receiptInventoryLot"));
    m_batchEdit->setPlaceholderText(
        QStringLiteral("外部生产成品启用批次管理时填写；未启用可留空"));
    m_productLabel = new QLabel(panel);
    m_productLabel->setObjectName(QStringLiteral("mutedText"));
    m_progressLabel = new QLabel(panel);
    m_progressLabel->setObjectName(QStringLiteral("mutedText"));
    m_dateEdit = new QDateEdit(QDate::currentDate(), panel);
    m_dateEdit->setCalendarPopup(true);
    m_dateEdit->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
    m_quantitySpin = new QDoubleSpinBox(panel);
    m_quantitySpin->setDecimals(6);
    m_quantitySpin->setRange(0.000001, 999999999999.0);
    m_quantitySpin->setValue(1.0);
    m_warehouseCombo = new QComboBox(panel);
    m_locationCombo = new QComboBox(panel);
    m_handlerEdit = new QLineEdit(m_session.displayName, panel);
    m_handlerEdit->setProperty("currentUserDefault", true);
    m_handlerEdit->setProperty("lastCurrentUserDefault", m_session.displayName);
    m_serialEdit = new QTextEdit(panel);
    m_serialEdit->setMaximumHeight(115);
    m_serialEdit->setPlaceholderText(QStringLiteral("每行一个成品SN"));
    m_generateButton = new QPushButton(QStringLiteral("按本次数量批量生成SN"), panel);
    auto *serialBlock = new QWidget(panel);
    auto *serialLayout = new QVBoxLayout(serialBlock);
    serialLayout->setContentsMargins(0, 0, 0, 0);
    serialLayout->addWidget(m_serialEdit);
    serialLayout->addWidget(m_generateButton, 0, Qt::AlignLeft);
    m_notesEdit = new QTextEdit(panel);
    m_notesEdit->setMaximumHeight(70);
    m_stageCombo = new QComboBox(panel);
    m_inspectionCombo = new QComboBox(panel);
    form->addRow(QStringLiteral("入库成品/生产批次 *"), m_runCombo);
    form->addRow(QStringLiteral("工艺组件 / 完工阶段"), m_stageCombo);
    form->addRow(QStringLiteral("入库物料"), m_productLabel);
    form->addRow(QStringLiteral("生产进度"), m_progressLabel);
    form->addRow(QStringLiteral("库存批号"), m_batchEdit);
    form->addRow(QStringLiteral("是否送检"), m_inspectionCombo);
    form->addRow(QStringLiteral("生产日期 *"), m_dateEdit);
    form->addRow(QStringLiteral("本次入库数量 *"), m_quantitySpin);
    form->addRow(QStringLiteral("仓库 *"), m_warehouseCombo);
    form->addRow(QStringLiteral("库位 *"), m_locationCombo);
    form->addRow(QStringLiteral("操作人员"), m_handlerEdit);
    form->addRow(QStringLiteral("产品SN"), serialBlock);
    form->addRow(QStringLiteral("备注"), m_notesEdit);
    panelLayout->addLayout(form);
    auto *actions = new QHBoxLayout;
    actions->addStretch();
    m_submitButton = new QPushButton(QStringLiteral("确认完工入库"), panel);
    m_submitButton->setObjectName(QStringLiteral("submitProductionReceipt"));
    m_submitButton->setProperty("primary", true);
    actions->addWidget(m_submitButton);
    panelLayout->addLayout(actions);
    pageLayout->addWidget(panel, 0, Qt::AlignTop);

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
    m_recentTable = new QTableWidget(0, 7, recentPanel);
    m_recentTable->setProperty("businessDocumentTable", true);
    m_recentTable->setHorizontalHeaderLabels({QStringLiteral("单据号"), QStringLiteral("日期"),
                                              QStringLiteral("生产计划批次"), QStringLiteral("完工阶段"),
                                              QStringLiteral("入库物料"), QStringLiteral("库存批号"),
                                              QStringLiteral("净入库数量")});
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
            m_recentTable, this, [this] { refreshRecentDocuments(); });
    });
    connect(fullScreenRecentButton, &QPushButton::clicked, this, [this] {
        TableExcelExport::fullScreenTable(
            m_recentTable, m_recentHeading->text(), this, [this] { refreshRecentDocuments(); });
    });
    connect(m_runCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
        loadRunDetails();
        refreshRecentDocuments();
    });
    connect(m_warehouseCombo, qOverload<int>(&QComboBox::currentIndexChanged),
            this, &FinishedGoodsInPage::loadLocations);
    connect(m_generateButton, &QPushButton::clicked,
            this, &FinishedGoodsInPage::generateSerialNumbers);
    connect(m_stageCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, &FinishedGoodsInPage::loadStageDetails);
    connect(m_inspectionCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] { selectInspection(); });
    connect(m_submitButton, &QPushButton::clicked, this, &FinishedGoodsInPage::submit);
    resetSubmissionToken();
    refreshReferenceData();
}

void FinishedGoodsInPage::resetSubmissionToken()
{
    m_submissionToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
}

void FinishedGoodsInPage::refreshReferenceData()
{
    const QVariant selectedRun = m_runCombo->currentData();
    m_runCombo->blockSignals(true);
    m_runCombo->clear();
    QSqlQuery runs(m_database);
    runs.exec(QStringLiteral(
        "SELECT p.id,p.batch_no,m.id,m.code,p.product_name,p.product_model,p.planned_quantity,"
        "m.default_warehouse_id,m.default_location_id,m.require_serial,m.require_batch,p.status "
        "FROM production_runs p JOIN materials m ON m.id=p.product_material_id ORDER BY p.id DESC"));
    while (runs.next()) {
        const int index = m_runCombo->count();
        m_runCombo->addItem(QStringLiteral("%1 - %2 - %3（%4）")
                                .arg(runs.value(1).toString(), runs.value(3).toString(),
                                     runs.value(4).toString(),
                                     runs.value(11).toString() == QStringLiteral("COMPLETED")
                                         ? QStringLiteral("已完成") : QStringLiteral("进行中")),
                            runs.value(0));
        m_runCombo->setItemData(index, runs.value(2), ProductMaterialRole);
        m_runCombo->setItemData(index, runs.value(3), ProductCodeRole);
        m_runCombo->setItemData(index, runs.value(4), ProductNameRole);
        m_runCombo->setItemData(index, runs.value(5), ProductModelRole);
        m_runCombo->setItemData(index, runs.value(6), PlannedRole);
        m_runCombo->setItemData(index, runs.value(7), DefaultWarehouseRole);
        m_runCombo->setItemData(index, runs.value(8), DefaultLocationRole);
        m_runCombo->setItemData(index, runs.value(9), RequireSerialRole);
        m_runCombo->setItemData(index, runs.value(10), RequireBatchRole);
        m_runCombo->setItemData(index, runs.value(1), ProductionBatchRole);
        m_runCombo->setItemData(index, false, ExternalProductionRole);
    }
    QSqlQuery externalProducts(m_database);
    externalProducts.exec(QStringLiteral(
        "SELECT m.id,m.code,m.name,m.specification,m.default_warehouse_id,"
        "m.default_location_id,m.require_serial,m.require_batch "
        "FROM materials m JOIN material_categories c ON c.id=m.category_id "
        "WHERE m.is_active=1 AND c.code IN ('FINISHED','SEMI') ORDER BY m.code"));
    while (externalProducts.next()) {
        const qlonglong materialId = externalProducts.value(0).toLongLong();
        const int index = m_runCombo->count();
        m_runCombo->addItem(
            QStringLiteral("外部生产（无内部生产批次） - %1 - %2")
                .arg(externalProducts.value(1).toString(), externalProducts.value(2).toString()),
            -materialId);
        m_runCombo->setItemData(index, materialId, ProductMaterialRole);
        m_runCombo->setItemData(index, externalProducts.value(1), ProductCodeRole);
        m_runCombo->setItemData(index, externalProducts.value(2), ProductNameRole);
        m_runCombo->setItemData(index, externalProducts.value(3), ProductModelRole);
        m_runCombo->setItemData(index, 0.0, PlannedRole);
        m_runCombo->setItemData(index, externalProducts.value(4), DefaultWarehouseRole);
        m_runCombo->setItemData(index, externalProducts.value(5), DefaultLocationRole);
        m_runCombo->setItemData(index, externalProducts.value(6), RequireSerialRole);
        m_runCombo->setItemData(index, externalProducts.value(7), RequireBatchRole);
        m_runCombo->setItemData(index, QString(), ProductionBatchRole);
        m_runCombo->setItemData(index, true, ExternalProductionRole);
    }
    const int selectedIndex = m_runCombo->findData(selectedRun);
    if (selectedIndex >= 0) m_runCombo->setCurrentIndex(selectedIndex);
    m_runCombo->blockSignals(false);

    const QVariant selectedWarehouse = m_warehouseCombo->currentData();
    m_warehouseCombo->blockSignals(true);
    m_warehouseCombo->clear();
    QSqlQuery warehouses(m_database);
    warehouses.exec(QStringLiteral(
        "SELECT id,code,name FROM warehouses WHERE is_active=1 ORDER BY code"));
    while (warehouses.next()) {
        m_warehouseCombo->addItem(QStringLiteral("%1 - %2")
                                      .arg(warehouses.value(1).toString(),
                                           warehouses.value(2).toString()),
                                  warehouses.value(0));
    }
    const int warehouseIndex = m_warehouseCombo->findData(selectedWarehouse);
    if (warehouseIndex >= 0) m_warehouseCombo->setCurrentIndex(warehouseIndex);
    m_warehouseCombo->blockSignals(false);
    loadRunDetails();
    refreshRecentDocuments();
}

void FinishedGoodsInPage::loadRunDetails()
{
    const auto run = m_runCombo->currentData().toLongLong();
    const QString previous = run == m_currentSourceKey ? m_currentStageKey : QStringLiteral("0");
    const QSignalBlocker blocker(m_stageCombo);
    m_stageCombo->clear();
    m_task = {};
    m_bomFingerprint.clear();
    m_newComponentMaterial = false;
    m_submitButton->setEnabled(false);
    if (run > 0) {
        QString error;
        const auto product = m_runCombo->currentData(ProductMaterialRole).toLongLong();
        if (!ProductionTask::loadForPosting(m_database, run, product, m_task, &error)) {
            m_productMaterialId = 0;
            m_progressLabel->setText(error);
            return;
        }
        QSqlQuery snapshot(m_database);
        snapshot.prepare(QStringLiteral("SELECT 1 FROM production_task_boms WHERE production_run_id=?"));
        snapshot.addBindValue(run);
        if (!snapshot.exec()) { m_productMaterialId = 0; m_progressLabel->setText(snapshot.lastError().text()); return; }
        if (snapshot.next() || !m_task.issueStages().isEmpty()) {
            m_bomFingerprint = m_task.fingerprint();
            for (const auto &stage : m_task.receiptStages()) {
                const auto label = stage.key == QStringLiteral("0")
                    ? QStringLiteral("整机完工 · %1").arg(stage.name) : m_task.stagePath(stage.key);
                m_stageCombo->addItem(label, stage.key);
            }
        }
    }
    if (m_stageCombo->count() == 0)
        m_stageCombo->addItem(run < 0 ? QStringLiteral("外部生产") : QStringLiteral("整机完工"), QString());
    const int selected = m_stageCombo->findData(previous);
    m_stageCombo->setCurrentIndex(selected >= 0 ? selected : 0);
    loadStageDetails();
}

void FinishedGoodsInPage::loadStageDetails()
{
    const auto run = m_runCombo->currentData().toLongLong();
    const QString key = m_stageCombo->currentData().toString();
    const bool changed = run != m_currentSourceKey || key != m_currentStageKey;
    m_currentSourceKey = run;
    m_currentStageKey = key;
    qlonglong materialId = m_runCombo->currentData(ProductMaterialRole).toLongLong();
    m_plannedQuantity = m_runCombo->currentData(PlannedRole).toDouble();
    m_submitButton->setEnabled(false);
    m_newComponentMaterial = false;
    if (changed) {
        m_serialEdit->clear();
        m_batchEdit->clear();
        m_batchEdit->setReadOnly(false);
        const QSignalBlocker notice(m_inspectionCombo);
        m_inspectionCombo->setCurrentIndex(0);
    }
    m_receivedQuantity = 0;
    QString error;
    if (run > 0) {
        if (!key.isEmpty()) {
            const auto *stage = m_task.stage(key);
            if (!stage || !m_task.receiptMaterial(m_database, run, key, materialId, &error)) {
                m_productMaterialId = 0;
                m_progressLabel->setText(error);
                return;
            }
            m_plannedQuantity *= stage->perMachine;
        }
        m_receivedQuantity = key.isEmpty()
            ? InventoryService(m_database, m_session.userId).productionRunReceivedQuantity(run, &error)
            : m_task.stageReceived(m_database, run, key, &error);
        if (m_receivedQuantity < 0) { m_productMaterialId = 0; m_progressLabel->setText(error); return; }
    }
    m_newComponentMaterial = run > 0 && key.startsWith(QStringLiteral("process:")) && materialId == 0;
    loadReceiptMaterial(materialId);
}

void FinishedGoodsInPage::loadReceiptMaterial(qlonglong material)
{
    const auto run = m_runCombo->currentData().toLongLong();
    const bool externalProduction = run < 0;
    const bool component = run > 0 && !m_currentStageKey.isEmpty() && m_currentStageKey != QStringLiteral("0");
    if (material != m_productMaterialId) {
        m_serialEdit->clear();
        m_batchEdit->setReadOnly(false);
        const QSignalBlocker blocker(m_inspectionCombo);
        m_inspectionCombo->setCurrentIndex(0);
    }
    m_productMaterialId = material;
    if (run > 0) {
        m_progressLabel->setText(QStringLiteral("生产批次 %1　计划 %2 / 已入库 %3 / 剩余 %4")
            .arg(m_runCombo->currentData(ProductionBatchRole).toString())
            .arg(m_plannedQuantity, 0, 'g', 12).arg(m_receivedQuantity, 0, 'g', 12)
            .arg(qMax(0.0, m_plannedQuantity - m_receivedQuantity), 0, 'g', 12));
    } else {
        m_progressLabel->setText(run < 0 ? QStringLiteral("外部生产") : QString());
    }
    // Every active finished or semi-finished material already has an external entry with its stock settings.
    const int index = material > 0 ? m_runCombo->findData(-material) : -1;
    if (index < 0 && !m_newComponentMaterial) {
        m_productLabel->setText(run == 0 ? QStringLiteral("请选择生产批次或外部生产物料。")
            : QStringLiteral("对应入库物料已停用或不存在。"));
        m_submitButton->setEnabled(false);
        m_productMaterialId = 0;
        return;
    }
    m_productCode = m_newComponentMaterial ? m_task.receiptMaterialCode(m_currentStageKey)
                                           : m_runCombo->itemData(index, ProductCodeRole).toString();
    m_requireSerial = m_runCombo->itemData(index, RequireSerialRole).toBool();
    m_requireBatch = component || m_runCombo->itemData(index, RequireBatchRole).toBool();
    if (m_newComponentMaterial) {
        m_productLabel->setText(QStringLiteral("%1（首次入库时新建半成品档案）").arg(m_task.stage(m_currentStageKey)->name));
    } else {
        const QString name = m_task.receiptMaterialName(m_currentStageKey, m_runCombo->itemData(index, ProductNameRole).toString());
        m_productLabel->setText(m_productCode + QStringLiteral(" - ") + name
                                + QStringLiteral("　") + m_runCombo->itemData(index, ProductModelRole).toString());
    }
    m_batchEdit->setEnabled(!externalProduction || m_requireBatch);
    if (run > 0 && m_batchEdit->text().isEmpty() && m_requireBatch)
        m_batchEdit->setText(m_runCombo->currentData(ProductionBatchRole).toString());
    m_batchEdit->setPlaceholderText(component ? QStringLiteral("填写该组件的实际库存批号")
        : m_requireBatch ? QStringLiteral("填写库存批号") : QStringLiteral("可留空"));
    const qlonglong defaultWarehouse = m_runCombo->itemData(index, DefaultWarehouseRole).toLongLong();
    const int warehouseIndex = m_warehouseCombo->findData(defaultWarehouse);
    if (warehouseIndex >= 0) m_warehouseCombo->setCurrentIndex(warehouseIndex);
    m_locationCombo->setProperty("preferredLocation", m_runCombo->itemData(index, DefaultLocationRole));
    loadLocations();
    m_serialEdit->setEnabled(m_requireSerial);
    m_generateButton->setEnabled(m_requireSerial);
    if (!m_requireSerial) m_serialEdit->clear();
    m_submitButton->setEnabled(m_session.canPostProduction()
                               && m_warehouseCombo->count() > 0
                               && m_locationCombo->count() > 0);
    refreshInspectionChoices();
}

void FinishedGoodsInPage::refreshInspectionChoices()
{
    const auto previous = m_inspectionCombo->currentData().toLongLong();
    const QSignalBlocker blocker(m_inspectionCombo);
    m_inspectionCombo->clear();
    m_inspectionCombo->addItem(QStringLiteral("否（无需送检，直接入库）"), qlonglong(0));
    if (m_newComponentMaterial) { selectInspection(); return; }
    InspectionService service(m_database, m_session.userId);
    QList<InspectionNotice> notices; QString error;
    if (!service.listQualifiedUnused(&notices, &error)) {
        m_progressLabel->setText(error); m_submitButton->setEnabled(false); return;
    }
    for (const auto &summary : notices) {
        InspectionNotice notice;
        if (!service.readNotice(summary.id, &notice, &error)) {
            m_progressLabel->setText(error); m_submitButton->setEnabled(false); return;
        }
        bool compatible = true; double count = 0;
        for (const auto &line : notice.lines) {
            const double available = line.qualifiedQuantity - line.inboundQuantity;
            if (available <= 0.0000001) continue;
            if (line.materialId != m_productMaterialId) compatible = false;
            count += available;
        }
        if (compatible && count > 0) m_inspectionCombo->addItem(
            QStringLiteral("是 | %1 | 可入库 %2").arg(notice.inspectionNumber).arg(count,0,'g',12), notice.id);
    }
    const int selected = m_inspectionCombo->findData(previous);
    m_inspectionCombo->setCurrentIndex(selected >= 0 ? selected : 0);
    selectInspection();
}

void FinishedGoodsInPage::selectInspection()
{
    const auto noticeId = m_inspectionCombo->currentData().toLongLong();
    if (noticeId > 0 && !m_batchEdit->isReadOnly())
        m_batchEdit->setProperty("lotBeforeInspection", m_batchEdit->text());
    if (noticeId <= 0 && m_batchEdit->isReadOnly())
        m_batchEdit->setText(m_batchEdit->property("lotBeforeInspection").toString());
    m_quantitySpin->setReadOnly(noticeId > 0);
    m_batchEdit->setReadOnly(noticeId > 0);
    if (noticeId <= 0) return;
    InspectionService service(m_database, m_session.userId); InspectionNotice notice; QString error;
    if (!service.readNotice(noticeId, &notice, &error)) {
        QMessageBox::warning(this, QStringLiteral("读取送检通知失败"), error); return;
    }
    double count = 0; QStringList batches;
    for (const auto &line : notice.lines) if (line.qualifiedQuantity > line.inboundQuantity + 0.0000001) {
        count += line.qualifiedQuantity - line.inboundQuantity;
        if (!batches.contains(line.batchNumber)) batches.append(line.batchNumber);
    }
    m_quantitySpin->setValue(count);
    m_batchEdit->setText(batches.join(QStringLiteral("、")));
}

void FinishedGoodsInPage::loadLocations()
{
    const QVariant preferred = m_locationCombo->property("preferredLocation");
    const QVariant selected = preferred.isValid() ? preferred : m_locationCombo->currentData();
    m_locationCombo->clear();
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT id,code,name FROM locations WHERE warehouse_id=? AND is_active=1 ORDER BY code"));
    query.addBindValue(m_warehouseCombo->currentData());
    query.exec();
    while (query.next()) {
        QString text = query.value(1).toString();
        if (!query.value(2).toString().isEmpty()) text += QStringLiteral(" - ") + query.value(2).toString();
        m_locationCombo->addItem(text, query.value(0));
    }
    const int index = m_locationCombo->findData(selected);
    if (index >= 0) m_locationCombo->setCurrentIndex(index);
    m_locationCombo->setProperty("preferredLocation", QVariant());
}

QStringList FinishedGoodsInPage::enteredSerialNumbers() const
{
    QStringList values = m_serialEdit->toPlainText().split(
        QRegularExpression(QStringLiteral("[,;\\r\\n]+")), Qt::SkipEmptyParts);
    for (QString &value : values) value = value.trimmed();
    return values;
}

void FinishedGoodsInPage::generateSerialNumbers()
{
    if (!m_requireSerial || m_productMaterialId <= 0) return;
    const double quantity = m_quantitySpin->value();
    if (std::abs(quantity - std::round(quantity)) > 0.0000001) {
        QMessageBox::warning(this, QStringLiteral("数量不正确"),
                             QStringLiteral("SN管理成品的入库数量必须是整数。"));
        return;
    }
    bool ok = false;
    const QString prefix = QInputDialog::getText(this, QStringLiteral("批量生成成品SN"),
                                                 QStringLiteral("SN前缀"), QLineEdit::Normal,
                                                 m_productCode, &ok);
    if (!ok) return;
    InventoryService service(m_database, m_session.userId);
    QString error;
    const QStringList serials = service.previewSerialNumbers(
        m_productMaterialId, prefix, static_cast<int>(std::round(quantity)), &error);
    if (serials.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("无法生成SN"), error);
        return;
    }
    m_serialEdit->setPlainText(serials.join(QLatin1Char('\n')));
}

void FinishedGoodsInPage::refreshRecentDocuments()
{
    m_recentTable->setRowCount(0);
    const auto run = m_runCombo->currentData().toLongLong();
    const bool selected = run > 0;
    m_recentHeading->setText(selected
        ? QStringLiteral("生产批次 %1 的入库记录").arg(m_runCombo->currentData(ProductionBatchRole).toString())
        : QStringLiteral("近期成品 / 半成品入库记录"));
    QSqlQuery query(m_database);
    QString sql = QStringLiteral(
        "SELECT d.id,d.document_no,d.document_date,COALESCE(p.batch_no,''),s.stage_key,"
        "m.code||' - '||m.name,i.batch_no,i.quantity-i.reversed_quantity,m.name "
        "FROM business_documents d "
        "JOIN business_document_items i ON i.document_id=d.id "
        "JOIN materials m ON m.id=i.material_id "
        "LEFT JOIN production_runs p ON p.id=d.production_run_id "
        "LEFT JOIN production_document_stages s ON s.document_id=d.id "
        "WHERE d.document_type='CPRK' ");
    if (selected) sql += QStringLiteral("AND d.production_run_id=? ");
    else sql += QStringLiteral("AND d.status<>'REVERSED' ");
    sql += QStringLiteral("ORDER BY d.id DESC,i.line_number");
    if (!selected && !m_recentTable->property("tableFullScreenActive").toBool()) sql += QStringLiteral(" LIMIT 20");
    query.prepare(sql);
    if (selected) query.addBindValue(run);
    if (!query.exec()) { m_recentHeading->setText(query.lastError().text()); return; }
    while (query.next()) {
        const int row = m_recentTable->rowCount();
        m_recentTable->insertRow(row);
        for (int column = 0; column < m_recentTable->columnCount(); ++column) {
            QString value = query.value(column + 1).toString();
            if (column == 3) {
                const auto *stage = selected ? m_task.stage(value) : nullptr;
                if (stage) value = stage->key == QStringLiteral("0") ? QStringLiteral("整机完工") : stage->name;
                else value = value.isEmpty() ? QStringLiteral("—") : query.value(8).toString();
            }
            auto *item = new QTableWidgetItem(value);
            item->setData(Qt::UserRole, query.value(0));
            m_recentTable->setItem(row, column, item);
        }
    }
}

void FinishedGoodsInPage::submit()
{
    if (m_runCombo->currentIndex() < 0 || (m_productMaterialId <= 0 && !m_newComponentMaterial)
        || m_locationCombo->currentIndex() < 0) {
        QMessageBox::warning(this, QStringLiteral("资料不完整"),
                             QStringLiteral("请选择入库物料、仓库和库位。"));
        return;
    }
    if (m_requireBatch && m_batchEdit->text().trimmed().isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("资料不完整"),
                             QStringLiteral("请填写本次入库物料的库存批号。"));
        m_batchEdit->setFocus();
        return;
    }
    const bool externalProduction =
        m_runCombo->itemData(m_runCombo->currentIndex(), ExternalProductionRole).toBool();
    const QStringList serials = enteredSerialNumbers();
    if (m_requireSerial
        && (std::abs(m_quantitySpin->value() - std::round(m_quantitySpin->value())) > 0.0000001
            || serials.size() != static_cast<int>(std::round(m_quantitySpin->value())))) {
        QMessageBox::warning(this, QStringLiteral("SN数量不一致"),
                             QStringLiteral("SN管理成品的数量必须是整数，且SN数量必须一致。"));
        return;
    }
    StockMovementRequest line;
    line.materialId = m_productMaterialId;
    line.quantity = m_quantitySpin->value();
    line.batchNo = m_batchEdit->text().trimmed();
    line.warehouseId = m_warehouseCombo->currentData().toLongLong();
    line.locationId = m_locationCombo->currentData().toLongLong();
    line.serialNumbers = serials;
    line.notes = m_notesEdit->toPlainText().trimmed();

    QList<StockMovementRequest> receiptLines{line};
    const auto noticeId = m_inspectionCombo->currentData().toLongLong();
    if (noticeId > 0) {
        InspectionService inspections(m_database, m_session.userId); InspectionNotice notice; QString error;
        if (!inspections.readNotice(noticeId, &notice, &error)) {
            QMessageBox::warning(this, QStringLiteral("读取送检通知失败"), error); return;
        }
        QMap<QString, double> batches;
        for (const auto &source : notice.lines) {
            const double available = source.qualifiedQuantity - source.inboundQuantity;
            if (available <= 0.0000001) continue;
            if (source.materialId != m_productMaterialId || (m_requireBatch && source.batchNumber.trimmed().isEmpty())) {
                QMessageBox::warning(this, QStringLiteral("送检信息不一致"), QStringLiteral("请核对通知单合格物料及库存批号后重选。")); return;
            }
            batches[source.batchNumber] += available;
        }
        receiptLines.clear(); int serialOffset = 0; double received = 0;
        for (auto it = batches.cbegin(); it != batches.cend(); ++it) {
            auto part = line; part.batchNo = it.key(); part.quantity = it.value();
            if (m_requireSerial) {
                if (std::abs(part.quantity-std::round(part.quantity)) > 0.0000001) {
                    QMessageBox::warning(this, QStringLiteral("送检数量有误"), QStringLiteral("SN物料每个批号的合格数量必须为整数。")); return;
                }
                part.serialNumbers = serials.mid(serialOffset, static_cast<int>(std::round(part.quantity)));
                serialOffset += part.serialNumbers.size();
            }
            receiptLines.append(part); received += part.quantity;
        }
        if (std::abs(received-line.quantity) > 0.0000001 || receiptLines.isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("合格数量已变化"), QStringLiteral("请重新选择送检单后再入库。")); return;
        }
    }

    OfficeTemplateDocument inboundForm;
    inboundForm.documentNumber = QStringLiteral("提交后自动生成");
    inboundForm.documentDate = m_dateEdit->date();
    inboundForm.fields.insert(QStringLiteral("handler"), m_handlerEdit->text().trimmed());
    QString notes = m_notesEdit->toPlainText().trimmed();
    if (!externalProduction) {
        const QString planBatch = m_runCombo->currentData(ProductionBatchRole).toString();
        const auto *stage = m_task.stage(m_currentStageKey);
        const QString stageName = stage && stage->key != QStringLiteral("0") ? stage->name : QStringLiteral("整机完工");
        inboundForm.fields.insert(QStringLiteral("productionBatch"), planBatch);
        inboundForm.fields.insert(QStringLiteral("productionStage"), stageName);
        if (!notes.isEmpty()) notes += QLatin1Char('\n');
        notes += QStringLiteral("生产批次：%1，完工阶段：%2").arg(planBatch, stageName);
        // The printed template carries the stock lot on each row and the production batch in its notes.
        for (auto &part : receiptLines) part.notes = notes;
    }
    inboundForm.fields.insert(QStringLiteral("notes"), notes);
    QString formError;
    if (m_newComponentMaterial) {
        const auto *stage = m_task.stage(m_currentStageKey);
        OfficeTemplateLine pending;
        pending.materialCode = m_productCode;
        pending.materialName = stage->name;
        pending.unit = QStringLiteral("组");
        pending.batchNo = line.batchNo;
        pending.quantity = line.quantity;
        pending.notes = notes;
        inboundForm.lines.append(pending);
    } else {
        inboundForm.lines = OfficeTemplateService::materialLines(m_database, receiptLines, &formError);
        for (auto &row : inboundForm.lines)
            row.materialName = m_task.receiptMaterialName(m_currentStageKey, row.materialName);
    }
    if (inboundForm.lines.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("无法填写入库单模板"), formError);
        return;
    }
    inboundForm.kind = OfficeTemplateService::productionInboundKind(m_currentStageKey, inboundForm.lines);
    const QString formTitle = OfficeTemplateService::formTitle(inboundForm.kind);
    DocumentTemplateDialog inboundDialog(inboundForm, this);
    if (inboundDialog.exec() != QDialog::Accepted) return;
    inboundForm = inboundDialog.document();

    const double afterReceipt = m_receivedQuantity + m_quantitySpin->value();
    QString confirmation = QStringLiteral("确认入库 %1，数量 %2？")
                               .arg(m_productLabel->text()).arg(m_quantitySpin->value(), 0, 'g', 12);
    if (!externalProduction)
        confirmation += QStringLiteral("\n生产批次 %1，库存批号 %2。")
            .arg(m_runCombo->currentData(ProductionBatchRole).toString(), m_batchEdit->text());
    if (!externalProduction && afterReceipt > m_plannedQuantity + 0.0000001) {
        confirmation += QStringLiteral("\n本次提交后将超过计划数量 %1。")
                            .arg(afterReceipt - m_plannedQuantity, 0, 'g', 12);
    }
    if (QMessageBox::question(this, QStringLiteral("确认提交%1").arg(formTitle), confirmation)
        != QMessageBox::Yes) {
        return;
    }

    StockDocumentRequest document;
    document.documentType = QStringLiteral("CPRK");
    document.documentDate = m_dateEdit->date();
    document.handlerName = m_handlerEdit->text().trimmed();
    document.notes = notes;
    document.submissionToken = m_submissionToken;
    document.productionRunId = qMax<qlonglong>(0, m_runCombo->currentData().toLongLong());
    document.productionStageKey = m_currentStageKey;
    document.productionBomFingerprint = m_bomFingerprint;
    document.inspectionNoticeId = noticeId;
    document.lines = receiptLines;

    m_submitButton->setEnabled(false);
    InventoryService service(m_database, m_session.userId);
    PostedDocument posted;
    QString error;
    const bool ok = service.postFinishedGoodsInbound(document, &posted, &error);
    m_submitButton->setEnabled(m_session.canPostProduction());
    if (!ok) {
        QMessageBox::warning(this, QStringLiteral("%1提交失败").arg(formTitle), error);
        return;
    }
    inboundForm.documentNumber = posted.documentNumber;
    if (m_newComponentMaterial) {
        // Another workstation can post the first receipt while the confirmation form is open.
        QSqlQuery postedMaterial(m_database);
        postedMaterial.prepare(QStringLiteral("SELECT m.code,m.name,m.specification,m.unit "
            "FROM business_document_items i JOIN materials m ON m.id=i.material_id WHERE i.document_id=? ORDER BY i.line_number"));
        postedMaterial.addBindValue(posted.documentId);
        if (postedMaterial.exec() && postedMaterial.next()) {
            auto &actual = inboundForm.lines.first();
            actual.materialCode = postedMaterial.value(0).toString();
            actual.materialName = postedMaterial.value(1).toString();
            actual.specification = postedMaterial.value(2).toString();
            actual.unit = postedMaterial.value(3).toString();
        } else formError = QStringLiteral("无法读取已入库的组件档案。%1").arg(postedMaterial.lastError().text());
    }
    if (formError.isEmpty() && OfficeTemplateService::attachToDocument(inboundForm, m_database, m_session.userId,
                                                posted.documentId, &formError)) {
        QMessageBox::information(
            this, QStringLiteral("完工入库完成"),
            QStringLiteral("%1 %2 已生效，模板表单已保存。\n\n文件：%3")
                .arg(formTitle, posted.documentNumber,
                     QDir::toNativeSeparators(OfficeTemplateService::archiveFilePath(inboundForm))));
    } else {
        QMessageBox::warning(
            this, QStringLiteral("完工入库已完成，但模板处理未全部完成"),
            QStringLiteral("%1 %2 已生效，但以下保存步骤未完成：\n\n%3")
                .arg(formTitle, posted.documentNumber, formError));
    }
    resetSubmissionToken();
    const QSignalBlocker inspectionBlock(m_inspectionCombo);
    m_inspectionCombo->setCurrentIndex(0);
    m_batchEdit->setReadOnly(false);
    m_batchEdit->clear();
    m_serialEdit->clear();
    m_notesEdit->clear();
    emit stockChanged();
    refreshReferenceData();
}
