#include "database/SchemaMigrator.h"
#include "import/LegacyInventoryImporter.h"
#include "services/ProcessBom.h"
#include "services/InventoryService.h"
#include "ui/pages/MaterialPage.h"
#include "ui/pages/ProductionIssuePage.h"
#include "ui/widgets/StockLineTable.h"

#include <QApplication>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QGroupBox>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QSqlQuery>
#include <QSqlError>
#include <QTableWidget>
#include <QTableView>
#include <QTabBar>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>
#include <QXmlStreamReader>

namespace {
void check(bool ok, const QString &message)
{
    if (!ok) qFatal("%s", qPrintable(message));
}

QPushButton *button(QWidget &page, const QString &text)
{
    for (auto *b : page.findChildren<QPushButton *>())
        if (b->text() == text) return b;
    qFatal("Missing button: %s", qPrintable(text));
}

void checkHierarchyActions(QWidget &page)
{
    for (const QString &name : {"导入BOM", "查看物料详情", "添加下级", "调整选中节点",
                                "删除选中节点", "清空整棵BOM", "全部展开", "全部折叠", "导出 JSON"}) {
        const auto *action = button(page, name);
        check(action->isVisible() && !action->visibleRegion().isEmpty(),
              QStringLiteral("页签未显示操作按钮：%1").arg(name));
    }
}

void checkMixedIssueGroups(QSqlDatabase db, qlonglong productId)
{
    QString error;
    check(db.transaction(), db.lastError().text());
    QSqlQuery sql(db);
    check(sql.exec("INSERT INTO materials(code,name,category_id,unit) "
                   "SELECT 'W2','Insert',category_id,unit FROM materials WHERE code='W1'"),
          sql.lastError().text());
    check(sql.exec("INSERT INTO materials(code,name,category_id,unit) "
                   "SELECT 'M2','Carrier',category_id,unit FROM materials WHERE code='M1'"),
          sql.lastError().text());
    ProcessBom mixed;
    check(ProcessBom::parse(R"({"productCode":"P1","nodes":[
        {"name":"Bench","quantity":2,"items":[
            {"code":"W1","name":"Frame","quantity":3,"items":[
                {"code":"W2","name":"Insert","quantity":4,"items":[{"code":"M1","quantity":5}]},
                {"code":"M1","quantity":1}]}]},
        {"code":"W1","name":"Frame","quantity":1,"items":[{"code":"M1","quantity":2}]},
        {"code":"M2","name":"Carrier","quantity":2,"items":[{"code":"M1","quantity":0.5}]},
        {"code":"M1","quantity":7}]})", mixed, error), error);
    check(mixed.store(db, productId, nullptr, error), error);
    ProductionTask task;
    check(ProductionTask::load(db, 0, productId, task, &error), error);
    const auto groups = task.issueStages();
    check(groups.size() == 6, "Missing mixed or nested component stage");
    const auto verify = [&](const QString &name, double perMachine, const QMap<QString,double> &perUnit) {
        for (const auto &stage : groups) {
            if (stage.name != name) continue;
            check(stage.perMachine == perMachine, "Wrong number of components per machine: " + name);
            QList<ProductionDemand> demand;
            check(task.demand(db, 0, stage.key, 2, demand, &error), error);
            QMap<QString,double> required;
            for (const auto &line : demand) required.insert(line.code, line.required);
            auto expected = perUnit;
            for (auto &quantity : expected) quantity *= 2 * perMachine;
            check(required == expected, "Stage double-counted descendants or lost its quantity: " + name);
            return;
        }
        check(false, "Missing component " + name);
    };
    verify("Bench / Frame / Insert", 24, {{"M1", 5}});
    verify("Bench / Frame", 6, {{"W2", 4}, {"M1", 1}});
    verify("Bench", 2, {{"W1", 3}});
    verify("Frame", 1, {{"M1", 2}});
    verify("Carrier", 2, {{"M1", 0.5}});
    verify("整机装配", 1, {{"W1", 1}, {"M1", 7}});
    check(task.receiptStages().size() == 6 && !task.isReceiptStage(groups.last().key),
          "The generated final assembly appeared twice on the receipt form");
    qlonglong stockMaterial = 0;
    check(task.receiptMaterial(db, 0, groups.first().key, stockMaterial, &error)
          && stockMaterial == groups.first().materialId && stockMaterial > 0,
          "The nested process stage lost its explicit semi-finished material");
    auto alternate = mixed.groups.at(2);
    alternate.items.first().quantity = 7;
    mixed.groups.prepend(alternate);
    check(mixed.store(db, productId, nullptr, error) && ProductionTask::load(db, 0, productId, task, &error), error);
    auto carrierCodes = [](const ProductionTask &current) {
        QMap<double, QString> result;
        for (const auto &stage : current.receiptStages())
            if (stage.name == "Carrier") result.insert(stage.processMaterials.first().quantity,
                                                       current.receiptMaterialCode(stage.key));
        return result;
    };
    const auto beforeReorder = carrierCodes(task);
    check(beforeReorder.size() == 2 && beforeReorder.first() != beforeReorder.last(),
          "Two distinct recipe occurrences received the same suggested archive code");
    mixed.groups.move(0, mixed.groups.size() - 1);
    check(mixed.store(db, productId, nullptr, error) && ProductionTask::load(db, 0, productId, task, &error), error);
    check(carrierCodes(task) == beforeReorder, "Reordering process groups changed their component archive codes");
    check(db.rollback(), db.lastError().text());
}

void checkNamedReceiptStages(QSqlDatabase db, qlonglong productId)
{
    QString error;
    check(db.transaction(), db.lastError().text());
    ProcessBom recipe;
    check(ProcessBom::parse(R"({"productCode":"P1","groups":[
        {"name":"Frame","items":[{"code":"M1","quantity":1}]},
        {"name":"手具总装","items":[{"code":"M1","quantity":1}]},
        {"name":"P1总装","items":[{"code":"M1","quantity":1}]}]})", recipe, error)
          && recipe.store(db, productId, nullptr, error), error);
    QSqlQuery sql(db);
    check(sql.exec("SELECT b.id,m.id FROM material_bom_items b JOIN materials m ON m.id=b.component_material_id "
                   "WHERE m.code='W1'") && sql.next(), sql.lastError().text());
    const auto oldKey = sql.value(0).toString();
    const auto frameId = sql.value(1).toLongLong();
    ProductionTask task;
    check(ProductionTask::load(db, 0, productId, task, &error), error);
    const auto fingerprint = task.fingerprint();
    const auto groups = task.issueStages();
    check(task.receiptStages().size() == 3 && task.isReceiptStage("0")
          && task.isReceiptStage(groups[0].key) && task.isReceiptStage(groups[1].key)
          && !task.isReceiptStage(groups[2].key) && task.isLegacyReceiptStage(oldKey)
          && !task.isReceiptStage(oldKey), "Wrong process and legacy receipt stage choices");
    qlonglong resolved = 0;
    check(task.receiptMaterial(db, 0, groups[0].key, resolved, &error) && resolved == frameId,
          "A unique exact-name semi-finished material was not resolved");
    check(task.receiptMaterial(db, 0, groups[1].key, resolved, &error) && resolved == 0,
          "A component assembly was mistaken for the finished product");
    sql.prepare("INSERT INTO production_runs(batch_no,product_material_id,product_name,planned_quantity,created_by) "
                "VALUES('RECEIPT-FIXTURE',?,'Product',10,1)");
    sql.addBindValue(productId);
    check(sql.exec(), sql.lastError().text());
    const auto runId = sql.lastInsertId().toLongLong();
    auto addReceipt = [&](const QString &number, const QString &key, double quantity) {
        sql.prepare("INSERT INTO business_documents(document_no,document_type,stock_direction,document_date,status,"
                    "created_by,production_run_id) VALUES(?,'CPRK','IN','2026-01-01','POSTED',1,?)");
        sql.addBindValue(number);
        sql.addBindValue(runId);
        check(sql.exec(), sql.lastError().text());
        const auto docId = sql.lastInsertId().toLongLong();
        sql.prepare("INSERT INTO business_document_items(document_id,line_number,material_id,quantity) VALUES(?,1,?,?)");
        sql.addBindValue(docId);
        sql.addBindValue(frameId);
        sql.addBindValue(quantity);
        check(sql.exec(), sql.lastError().text());
        sql.prepare("INSERT INTO production_document_stages(document_id,production_run_id,stage_key) VALUES(?,?,?)");
        sql.addBindValue(docId);
        sql.addBindValue(runId);
        sql.addBindValue(key);
        check(sql.exec(), sql.lastError().text());
    };
    addReceipt("OLD-RECEIPT", oldKey, 2);
    check(task.stageReceived(db, runId, groups[0].key, &error) == 2, "Lost legacy receipts for the same material");
    addReceipt("NEW-RECEIPT", groups[0].key, 3);
    check(sql.exec("INSERT INTO materials(code,name,category_id,unit) "
                   "SELECT 'W3',name,category_id,unit FROM materials WHERE code='W1'"), sql.lastError().text());
    check(task.receiptMaterial(db, 0, groups[0].key, resolved, &error) && resolved == 0
          && task.receiptMaterial(db, runId, groups[0].key, resolved, &error) && resolved == frameId,
          "Duplicate names must use an independent archive on new plans and preserve a posted plan's mapping");
    check(task.stageReceived(db, runId, groups[0].key, &error) == 5
          && task.stageReceived(db, runId, "0", &error) == 0, "Component and machine receipts were mixed");
    addReceipt("OTHER-GROUP", groups[1].key, 1);
    check(task.stageReceived(db, runId, groups[0].key, &error) == 3
          && task.stageReceived(db, runId, groups[1].key, &error) == 1
          && task.stageReceived(db, runId, oldKey, &error) == 2,
          "Ambiguous legacy receipts must remain under the original stage without being credited twice");
    check(task.fingerprint() == fingerprint, "Looking up an inventory material changed the snapshot");
    check(db.rollback(), db.lastError().text());
}

void checkProcessMaterialList(QSqlDatabase db, qlonglong productId, const Session &session)
{
    QString error;
    check(db.transaction(), db.lastError().text());
    ProcessBom bom;
    check(ProcessBom::parse(R"({"productCode":"P1","groups":[
        {"name":"工艺板组件","items":[{"code":"M1","quantity":2}]},
        {"name":"P1总装","items":[{"code":"M1","quantity":1}]}]})", bom, error)
        && bom.store(db, productId, nullptr, error), error);
    MaterialPage page(db, session);
    page.findChild<QTabBar *>()->setCurrentIndex(2);
    auto *list = page.findChild<QTableView *>();
    QComboBox *category = nullptr;
    for (auto *combo : page.findChildren<QComboBox *>())
        if (combo->findText("全部分类") >= 0) category = combo;
    check(category && list, "Missing material filters or list");
    category->setCurrentIndex(category->findText("半成品"));
    const auto cell = [&](int col) { return list->model()->index(0, col).data(); };
    check(list->model()->rowCount() == 1 && cell(2) == "工艺板组件"
          && cell(0).toLongLong() == 0 && cell(1).toString().startsWith("WMS-SEMI-")
          && cell(12) == "待建档",
          "Show the unstocked process output and exclude material-hierarchy-only Frame and final assembly");
    QSqlQuery q(db);
    check(q.exec("SELECT COUNT(*) FROM materials WHERE name='工艺板组件'") && q.next()
          && q.value(0).toInt() == 0, "Browsing the component list created a material");
    check(q.exec("UPDATE materials SET name='工艺板组件' WHERE code='W1'"), q.lastError().text());
    page.refresh();
    check(list->model()->rowCount() == 1 && cell(1) == "W1" && cell(0).toLongLong() > 0,
          "A matched process component must use the same editable material as production receipts");
    list->selectRow(0);
    check(button(page, "编辑")->isEnabled(), "The resolved component must allow editing its real archive");
    QComboBox *status = nullptr;
    for (auto *combo : page.findChildren<QComboBox *>())
        if (combo->findText("全部状态") >= 0) status = combo;
    check(status, "Missing material status filter");
    status->setCurrentIndex(status->findText("停用"));
    check(list->model()->rowCount() == 0, "Status filter included an active component");
    status->setCurrentIndex(0);
    check(q.exec("INSERT INTO materials(code,name,category_id,unit) "
                 "SELECT 'P2','Second',category_id,unit FROM materials WHERE code='P1'"), q.lastError().text());
    bom.productCode = "P2";
    check(bom.store(db, q.lastInsertId().toLongLong(), nullptr, error), error);
    page.refresh();
    int sharedRows = 0;
    for (int row = 0; row < list->model()->rowCount(); ++row) {
        if (list->model()->index(row, 1).data() != "W1") continue;
        ++sharedRows;
        const QString products = list->model()->index(row, 18).data().toString();
        check(products.contains("P1") && products.contains("P2"), "Missing product for the shared archive");
    }
    check(sharedRows == 1, "A shared process material must show its stock only once");
    category->setCurrentIndex(0);
    check(list->model()->rowCount() >= 4, "Switching back to all categories must restore the material archive");
    bool foundNamedOutput = false;
    for (int row = 0; row < list->model()->rowCount(); ++row) {
        if (list->model()->index(row, 1).data() != "W1") continue;
        foundNamedOutput = list->model()->index(row, 8).data().toString().contains("P1 - Product：1")
            && list->model()->index(row, 8).data().toString().contains("P2 - Second：1");
    }
    check(foundNamedOutput, "Named stage output lost its recipe quantity in all categories");
    check(db.rollback(), db.lastError().text());
}

void checkProcessIssue(QSqlDatabase db, const Session &session, qlonglong productId)
{
    QString error;
    ProductionTask task;
    check(ProductionTask::load(db, 0, productId, task, &error), error);
    const auto groups = task.issueStages();
    check(groups.size() == 2 && groups.first().name == "装配组" && groups.last().name == "P1总装",
          "Both component and final assembly must use the process recipe");
    const QString key = groups.first().key;
    QSqlQuery legacyStage(db);
    check(legacyStage.exec("SELECT b.id FROM material_bom_items b JOIN materials m ON m.id=b.component_material_id "
                           "WHERE m.code='W1'") && legacyStage.next(), legacyStage.lastError().text());
    const auto semi = *task.stage(legacyStage.value(0).toString());
    QList<ProductionDemand> demand;
    check(!task.demand(db, 0, "0", 3, demand, &error)
          && task.demand(db, 0, groups.last().key, 3, demand, &error)
          && demand.size() == 1 && demand.first().code == "M1" && demand.first().required == 21,
          "Final assembly used the finished product's material hierarchy");
    check(task.isReceiptStage(key) && task.receiptStages().size() == 2 && !task.isReceiptStage(groups.last().key)
          && task.isLegacyReceiptStage(semi.key) && !task.isReceiptStage(semi.key)
          && !task.demand(db, 0, semi.key, 3, demand, &error), "Wrong component receipt choices");
    check(task.demand(db, 0, key, 3, demand, &error) && demand.size() == 1
          && demand.first().required == 84 && demand.first().unitUsage == 28,
          "Expected two groups per machine and three machines");

    ProductionIssuePage page(db, session);
    QComboBox *products = nullptr;
    QComboBox *tasks = nullptr;
    QComboBox *stages = nullptr;
    for (auto *combo : page.findChildren<QComboBox *>()) {
        if (combo->findText("不选择产品") >= 0) products = combo;
        if (combo->findText("新生产批次 / 手工填写") >= 0) tasks = combo;
        if (combo->findText("手工领料（不统计阶段进度）") >= 0) stages = combo;
    }
    check(products && tasks && stages, "Missing production selectors");
    products->setCurrentIndex(products->findData(productId));
    check(stages->currentData().toString() == key && stages->currentText().contains("装配组")
          && stages->findData(semi.key) < 0, "Issue page used the material hierarchy");
    QTableWidget *progress = nullptr;
    for (auto *table : page.findChildren<QTableWidget *>()) {
        if (table->columnCount() == 5 && table->horizontalHeaderItem(4)
            && table->horizontalHeaderItem(4)->text() == "未领数量") progress = table;
    }
    check(progress && progress->rowCount() == 1 && progress->item(0, 0)->text() == "M1"
          && progress->item(0, 4)->text().toDouble() == 28, "Wrong process materials in the issue page");

    QSqlQuery sql(db);
    check(sql.exec("INSERT INTO warehouses(code,name) VALUES('TEST-WH','Test warehouse')"), sql.lastError().text());
    StockMovementRequest line;
    line.materialId = demand.first().materialId;
    line.warehouseId = sql.lastInsertId().toLongLong();
    sql.prepare("INSERT INTO locations(warehouse_id,code) VALUES(?,'TEST-LOC')");
    sql.addBindValue(line.warehouseId);
    check(sql.exec(), sql.lastError().text());
    line.locationId = sql.lastInsertId().toLongLong();
    line.quantity = 12;
    line.batchNo = "TEST-BATCH";
    sql.prepare("INSERT INTO stock_balances(material_id,warehouse_id,location_id,batch_no,quantity) VALUES(?,?,?,?,100)");
    for (const auto value : {line.materialId,line.warehouseId,line.locationId}) sql.addBindValue(value);
    sql.addBindValue(line.batchNo);
    check(sql.exec(), sql.lastError().text());
    auto *stockLines = page.findChild<StockLineTable *>();
    auto *lineTable = stockLines->findChild<QTableWidget *>();
    auto *count = page.findChild<QDoubleSpinBox *>("productionPlanQuantity");
    auto *componentCount = page.findChild<QDoubleSpinBox *>("productionComponentQuantity");
    check(count && componentCount, "Missing separate machine and component quantities");
    check(stockLines->setProductionMaterials({{line.materialId, 14}, {line.materialId, 2}}, &error), error);
    auto actual = [&](int row) {
        return qobject_cast<QDoubleSpinBox *>(lineTable->cellWidget(row, 7));
    };
    actual(0)->setValue(9);
    count->setValue(2);
    check(lineTable->rowCount() == 2 && !actual(0)->isReadOnly()
          && actual(0)->value() == 9 && actual(1)->value() == 4,
          "Changing the slip count discarded manual quantities or failed to scale BOM quantities");
    page.refreshReferenceData();
    count->setValue(3);
    check(lineTable->rowCount() == 2 && actual(0)->value() == 9 && actual(1)->value() == 6,
          "A reference refresh lost the entered quantities or BOM usage");
    const auto split = stockLines->lines(&error);
    check(split.size() == 2 && split.first().batchNo == split.last().batchNo,
          "Cannot split the same inventory across issue lines: " + error);
    auto *usage = qobject_cast<QDoubleSpinBox *>(lineTable->cellWidget(0, 5));
    usage->setValue(0);
    actual(0)->setValue(1);
    check(stockLines->lines(&error).size() == 2, "Manual issue unexpectedly requires a unit usage");
    StockLineTable outbound(db, StockLineTable::Mode::Outbound);
    outbound.addLine();
    auto *outboundTable = outbound.findChild<QTableWidget *>();
    for (int row = 0; row < 2; ++row) {
        auto *material = qobject_cast<QComboBox *>(outboundTable->cellWidget(row, 0));
        material->setCurrentIndex(material->findData(line.materialId));
        qobject_cast<QDoubleSpinBox *>(outboundTable->cellWidget(row, 7))->setValue(1);
    }
    check(outbound.lines(&error).isEmpty() && error.contains("重复"), "Non-issue duplicate was accepted");
    StockDocumentRequest issue;
    issue.documentDate = QDate::currentDate();
    issue.submissionToken = "issue-1";
    issue.productionStageKey = key;
    issue.productionBomFingerprint = task.fingerprint();
    issue.lines = {line};
    ProductionRunRequest run{"TASK-1", productId, 3};
    InventoryService inventory(db, session.userId);
    qlonglong runId = 0;
    check(inventory.postProductionIssue(run, issue, nullptr, &runId, &error), error);
    check(ProductionTask::load(db, runId, productId, task, &error) && task.fingerprint() == issue.productionBomFingerprint
          && task.demand(db, runId, key, 3, demand, &error) && demand.first().remaining() == 72,
          "Partial issue did not keep the original process demand");
    page.refreshReferenceData();
    QLineEdit *batch = nullptr;
    for (auto *editor : page.findChildren<QLineEdit *>())
        if (editor->placeholderText().contains("PROD-")) batch = editor;
    check(batch, "Missing batch editor");
    batch->setText(run.batchNo);
    QMetaObject::invokeMethod(batch, "editingFinished");
    count->setValue(2);
    QFile style(":/resources/styles.qss");
    check(style.open(QIODevice::ReadOnly), style.errorString());
    page.setStyleSheet(QString::fromUtf8(style.readAll()));
    page.show();
    int previousWidth = 0;
    for (int width : {920, 1240}) {
        page.resize(width, 680);
        QApplication::processEvents();
        check(tasks->width() == batch->width() && stages->width() == batch->width()
              && stages->width() > previousWidth, "Task and stage selectors must fill the available field width");
        check(tasks->lineEdit()->width() > tasks->fontMetrics().horizontalAdvance("A03260101 - 冰美肌 MJ6 金色头端组件")
              && stages->width() > stages->fontMetrics().horizontalAdvance(stages->currentText()) + 40,
              "Production batch and stage descriptions must fit in the selectors");
        previousWidth = stages->width();
    }
    page.hide();
    check(count->isEnabled() && progress->item(0, 2)->text().toDouble() == 84
          && progress->item(0, 4)->text().toDouble() == 72,
          "Changing this slip's count changed the original stage plan");
    QTableWidget *history = nullptr;
    for (auto *table : page.findChildren<QTableWidget *>())
        if (table->columnCount() == 10 && table->horizontalHeaderItem(9)->text() == "净领数量") history = table;
    check(history && history->rowCount() == 1 && history->item(0, 2)->text() == "装配组"
          && history->item(0, 9)->text().toDouble() == 12, "Missing batch issue history");
    componentCount->setValue(1);
    check(lineTable->rowCount() == 1 && actual(0)->value() == 2,
          "The next component needs two more units after twelve of its fourteen parts were issued");
    componentCount->setValue(2);
    check(actual(0)->value() == 16 && progress->item(0, 4)->text().toDouble() == 72,
          "Two components need 28 units in total including the 12 previously issued");
    QTimer::singleShot(0, [] {
        auto *form = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        auto *table = form ? form->findChild<QTableWidget *>() : nullptr;
        check(table && table->rowCount() == 1 && table->item(0, 10)
              && table->item(0, 10)->text().contains("领料组件：装配组，本次组件数量：2"),
              "Printed slip is missing the selected component or requested count");
        form->reject();
    });
    button(page, "确认并领料")->click();
    componentCount->setValue(6);
    check(actual(0)->value() == 72, "Component request must stop at the outstanding balance");
    auto scarce = demand.first();
    scarce.required = 1000;
    auto unavailable = scarce;
    unavailable.materialId = semi.materialId;
    check(stockLines->setProductionRemaining({scarce, unavailable}, &error) && lineTable->rowCount() == 1
          && actual(0)->value() == 88, "Pending quantities must respect selected lot stock");
    check(!stockLines->setProductionRemaining({unavailable}, &error) && lineTable->rowCount() == 1
          && actual(0)->value() == 88, "No stock must preserve the current draft");
    const auto confirmImport = [] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        check(box && box->button(QMessageBox::Yes), "Expected stage BOM import confirmation");
        box->button(QMessageBox::Yes)->click();
    };
    auto *remaining = button(page, "带入本阶段未领物料");
    QTimer::singleShot(0, confirmImport);
    remaining->click();
    check(lineTable->rowCount() == 1 && actual(0)->value() == 72
          && stockLines->lines(&error).value(0).unitUsage == 28, "Stage balance quick-fill lost");
    issue.submissionToken = "issue-2";
    issue.lines.first().quantity = 73;
    check(inventory.postProductionIssue(run, issue, nullptr, nullptr, &error), error);
    page.refreshReferenceData();
    check(progress->item(0, 3)->text().toDouble() == 85 && progress->item(0, 4)->text().toDouble() == 0
          && !remaining->isEnabled(), "Over-issue did not update stage progress");
    check(history->rowCount() == 2 && history->item(0, 9)->text().toDouble() == 73,
          "Second issue is missing from the batch detail");
    componentCount->setValue(4);
    check(lineTable->rowCount() == 0, "A completed stage must not retain stale issue lines");
    QTimer::singleShot(0, confirmImport);
    button(page, "一键导入BOM用料")->click();
    check(lineTable->rowCount() == 1 && actual(0)->value() == 56
          && qobject_cast<QDoubleSpinBox *>(lineTable->cellWidget(0, 5))->value() == 28,
          "Cannot import stage members by slip count after reaching the plan");
    ProductionReturnRequest returned;
    returned.sourceDocumentId = history->item(0, 0)->data(Qt::UserRole).toLongLong();
    returned.documentDate = issue.documentDate;
    returned.submissionToken = "test-return";
    sql.prepare("SELECT id FROM business_document_items WHERE document_id=?");
    sql.addBindValue(returned.sourceDocumentId);
    check(sql.exec() && sql.next(), sql.lastError().text());
    returned.lines = {{sql.value(0).toLongLong(), 4, line.warehouseId, line.locationId, {}, {}}};
    check(inventory.postProductionReturn(returned, nullptr, &error), error);
    page.refreshReferenceData();
    check(history->item(0, 7)->text().toDouble() == 4 && history->item(0, 9)->text().toDouble() == 69
          && progress->item(0, 4)->text().toDouble() == 3, "Returned stock must reopen the stage's demand");

    ProductionRunRequest manual{"MANUAL-TASK", productId, 2};
    issue.submissionToken = "manual-1";
    issue.productionStageKey.clear();
    issue.lines.first().quantity = 1;
    check(inventory.postProductionIssue(manual, issue, nullptr, nullptr, &error), error);
    batch->setText(manual.batchNo);
    QMetaObject::invokeMethod(batch, "editingFinished");
    check(stages->currentData().toString().isEmpty() && stages->findData(key) > 0 && history->rowCount() == 1
          && history->item(0, 2)->text() == "未分阶段" && history->item(0, 9)->text().toDouble() == 1
          && progress->item(0, 2)->text().toDouble() == 70 && progress->item(0, 4)->text().toDouble() == 69,
          "An old manual batch must keep its own history and count shared material once at batch level");
    stages->setCurrentIndex(stages->findData(key));
    check(progress->item(0, 3)->text().toDouble() == 0 && componentCount->isEnabled()
          && progress->item(0, 4)->text().startsWith("55～56"),
          "Unassigned shared material must not block selecting a component or count twice");

    // A partially supplied kit needs only its missing part, even when the batch needs both.
    check(db.transaction(), db.lastError().text());
    check(sql.exec("SELECT id FROM materials WHERE code='M2'") && sql.next(), sql.lastError().text());
    const auto secondPart = sql.value(0).toLongLong();
    sql.prepare("INSERT INTO stock_balances(material_id,warehouse_id,location_id,batch_no,quantity) VALUES(?,?,?,'PART2',10)");
    for (auto id : {secondPart, line.warehouseId, line.locationId}) sql.addBindValue(id);
    check(sql.exec(), sql.lastError().text());
    ProcessBom revisedBom;
    check(ProcessBom::load(db, productId, revisedBom, error), error);
    ProcessBomItem extra;
    extra.code = "M2";
    extra.name = "Second part";
    extra.quantity = 2 / revisedBom.groups.first().quantity;
    revisedBom.groups.first().items.append(extra);
    check(revisedBom.store(db, productId, &revisedBom.originalPayload, error), error);
    batch->setText(run.batchNo);
    QMetaObject::invokeMethod(batch, "editingFinished");
    componentCount->setValue(1);
    const auto nextKit = stockLines->lines(&error);
    check(nextKit.size() == 1 && nextKit.first().materialId == secondPart && nextKit.first().quantity == 1,
          "A material supplied ahead of the rest was requested again for the same kit");
    check(db.rollback(), db.lastError().text());

    // A pre-process snapshot keeps the original material hierarchy and its stage IDs.
    QJsonArray legacy;
    for (const auto &value : QJsonDocument::fromJson(task.payload().toUtf8()).array()) {
        auto node = value.toObject();
        if (node.contains("kind")) continue;
        node.remove("processBom");
        node.remove("processIssuesOnly");
        legacy.append(node);
    }
    sql.prepare("INSERT INTO production_runs(batch_no,product_material_id,product_name,planned_quantity,created_by) "
                "VALUES('OLD-TASK',?,'Product',3,1)");
    sql.addBindValue(productId);
    check(sql.exec(), sql.lastError().text());
    const auto oldId = sql.lastInsertId().toLongLong();
    sql.prepare("INSERT INTO production_task_boms(production_run_id,payload) VALUES(?,?)");
    sql.addBindValue(oldId);
    sql.addBindValue(QString::fromUtf8(QJsonDocument(legacy).toJson(QJsonDocument::Compact)));
    check(sql.exec(), sql.lastError().text());
    check(ProductionTask::load(db, oldId, productId, task, &error) && !task.usesProcessBom()
          && task.demand(db, oldId, semi.key, 3, demand, &error) && demand.first().required == 27
          && demand.first().unitUsage == 9,
          "Legacy task switched to the process BOM");
}

void editNode(QWidget &page, QString action, QString code, double quantity)
{
    QTimer::singleShot(0, [=] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        check(dialog, "Expected editor");
        auto *box = dialog->findChild<QComboBox *>();
        const int index = box->findText(code + " - ", Qt::MatchStartsWith);
        check(index >= 0, "Missing material option");
        box->setCurrentIndex(index);
        dialog->findChild<QDoubleSpinBox *>()->setValue(quantity);
        dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok)->click();
    });
    button(page, action)->click();
}

void confirm()
{
    auto box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
    check(box && box->button(QMessageBox::Yes), "Expected confirmation");
    box->button(QMessageBox::Yes)->click();
}
QString chooseJsonFile(QPushButton *button, const QString &path, bool accept = true)
{
    QString message;
    QTimer dialogs;
    QObject::connect(&dialogs, &QTimer::timeout, [&] {
        auto *modal = QApplication::activeModalWidget();
        if (auto *file = qobject_cast<QFileDialog *>(modal)) {
            if (path.isEmpty()) { file->reject(); return; }
            file->selectFile(path);
            QMetaObject::invokeMethod(file, "accept");
        } else if (auto *box = qobject_cast<QMessageBox *>(modal)) {
            message = box->text();
            if (box->button(QMessageBox::Yes))
                box->button(accept ? QMessageBox::Yes : QMessageBox::No)->click();
            else box->accept();
        }
    });
    dialogs.start(10);
    button->click();
    return message;
}

QJsonObject readJson(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) qFatal("Cannot open %s: %s", qPrintable(path), qPrintable(file.errorString()));
    const auto json = QJsonDocument::fromJson(file.readAll());
    check(json.isObject(), "Expected an exported JSON object");
    return json.object();
}

void writeJson(const QString &path, const QJsonObject &json)
{
    QFile file(path);
    check(file.open(QIODevice::WriteOnly | QIODevice::Truncate), file.errorString());
    const auto bytes = QJsonDocument(json).toJson();
    check(file.write(bytes) == bytes.size(), file.errorString());
}

}

void checkCatalogExport(MaterialPage &page, const QVariant &expected)
{
    QTemporaryDir folder;
    const auto path = folder.filePath("materials.xlsx");
    const auto result = chooseJsonFile(button(page,"导出Excel"),path);
    check(QFile::exists(path), "No material export: " + result);
    QProcess tar;
    tar.start("tar", {"-xOf",path,"xl/worksheets/sheet1.xml"});
    check(tar.waitForFinished() && tar.exitCode()==0, "Cannot read exported worksheet");
    QXmlStreamReader xml(tar.readAllStandardOutput());
    QString code;
    QVariant displayed;
    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement() || xml.name()!=QStringLiteral("c")) continue;
        const auto address = xml.attributes().value("r").toString();
        const bool numeric = xml.attributes().value("t").isEmpty();
        const auto value = xml.readElementText(QXmlStreamReader::IncludeChildElements);
        if (address.startsWith('A')) code=value;
        if (address.startsWith('G') && code=="M1") displayed=numeric ? QVariant(value.toDouble()) : QVariant(value);
    }
    check(!xml.hasError() && displayed.metaType()==expected.metaType() && displayed==expected,
          "Exported M1 usage: expected " + expected.toString() + ", got " + displayed.toString());
    QList<MaterialImportRow> rows;
    QString error;
    check(MaterialExcelImporter::parseFile(path,&rows,&error),error);
    for (const auto &row : rows) {
        if (row.materialCode=="M1") {
            check(row.status!=MaterialImportStatus::Error && row.unitUsage==47, "Export changed archive usage on reimport");
            return;
        }
    }
    check(false, "Round trip lost M1");
}

void checkCatalogProcessUsage(QSqlDatabase db, qlonglong productId)
{
    check(db.transaction(), db.lastError().text());
    QSqlQuery sql(db);
    check(sql.exec("UPDATE materials SET unit_usage=47 WHERE code='M1'"), sql.lastError().text());
    Session session;
    session.userId = 1;
    session.roleCode = "ADMIN";
    MaterialPage page(db, session);
    page.findChild<QTabBar *>()->setCurrentIndex(2);
    auto *view = page.findChild<QTableView *>();
    const auto usage = [&](const QString &code) -> QVariant {
        auto *model = view->model();
        for (int row = 0; row < model->rowCount(); ++row)
            if (model->index(row, 1).data() == code) return model->index(row, 8).data();
        return {};
    };
    check(usage("M1").toDouble() == 10 && usage("W1").toDouble() == 2 && usage("P1").toDouble() == 1,
          "All materials should show the imported process BOM cumulative usages (10, 2 and 1)");
    checkCatalogExport(page,10.0);
    QComboBox *category = nullptr;
    for (auto *combo : page.findChildren<QComboBox *>())
        if (combo->findText("全部分类") >= 0) category = combo;
    check(category && category->findText("原材料") >= 0, "Missing raw material filter");
    category->setCurrentIndex(category->findText("原材料"));
    check(usage("M1").toDouble() == 10, "Filtering to raw materials lost the recipe quantity");
    check(sql.exec("INSERT INTO materials(code,name,category_id,unit) "
                   "SELECT 'P2','Second',category_id,unit FROM materials WHERE code='P1'"), sql.lastError().text());
    const auto secondId = sql.lastInsertId().toLongLong();
    ProcessBom second;
    QString error;
    check(ProcessBom::parse(R"({"productCode":"P2","groups":[
          {"name":"Phase A","quantity":2,"items":[{"code":"M1","quantity":0.005}]},
          {"name":"Phase B","items":[{"code":"M1","quantity":0.25}]}]})", second, error)
          && second.store(db, secondId, nullptr, error), error);
    page.refresh();
    const auto shared = usage("M1").toString();
    check(shared.contains("P1 - Product：10") && shared.contains("P2 - Second：0.26"),
          "A repeated part should be summed per finished product: " + shared);
    checkCatalogExport(page,shared);
    check(sql.exec("DELETE FROM process_boms WHERE product_material_id=" + QString::number(productId)), sql.lastError().text());
    page.refresh();
    check(usage("M1").toDouble() == 0.26, "Removed recipe still contributes its quantity");
    second.groups.first().quantity = 4;
    check(second.store(db, secondId, nullptr, error), error);
    page.refresh();
    check(usage("M1").toDouble() == 0.27, "The catalog did not pick up the revised group quantity");
    check(sql.exec("DELETE FROM process_boms WHERE product_material_id=" + QString::number(secondId)), sql.lastError().text());
    page.refresh();
    check(usage("M1").toDouble() == 47, "An archive without a current recipe lost its maintained unit usage");
    checkCatalogExport(page,47.0);
    check(db.rollback(), db.lastError().text());
}

int main(int argc, char **argv)
{
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    auto db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QString error;
    check(db.open() && SchemaMigrator::migrate(db, &error), error);
    BomImportResult excel;
    excel.productCode = "P1";
    excel.sourceSheet = "BOM";
    excel.rows = {{1,0,-1,"P1","Product","","FINISHED","台",1,{}},
                  {2,1,0,"W1","Frame","","SEMI","套",2,{}},
                  {3,2,1,"M1","Bolt","","RAW","个",3,{}}};
    check(BomExcelImporter::importRows(db, 1, excel, nullptr, nullptr, &error), error);
    excel.rows[2].quantity = 5;
    check(BomExcelImporter::importRows(db, 1, excel, nullptr, nullptr, &error, true), error);
    QSqlQuery structuredProduct(db);
    check(structuredProduct.exec("SELECT id FROM materials WHERE code='P1'") && structuredProduct.next(),
          "Missing structured process BOM product");
    checkCatalogProcessUsage(db, structuredProduct.value(0).toLongLong());
    if (app.arguments().contains("--catalog-usage")) {
        qInfo("PASS all materials process BOM usage");
        return 0;
    }
    checkMixedIssueGroups(db, structuredProduct.value(0).toLongLong());
    checkNamedReceiptStages(db, structuredProduct.value(0).toLongLong());
    ProductionTask structured;
    check(ProductionTask::load(db, 0, structuredProduct.value(0).toLongLong(), structured, &error), error);
    const auto structuredStages = structured.issueStages();
    QList<ProductionDemand> structuredDemand;
    check(structuredStages.size() == 2 && structuredStages.first().code == "W1"
          && structuredStages.last().name == "整机装配"
          && structured.demand(db, 0, structuredStages.first().key, 3, structuredDemand, &error)
          && structuredDemand.size() == 1 && structuredDemand.first().code == "M1" && structuredDemand.first().required == 30
          && structured.demand(db, 0, structuredStages.last().key, 3, structuredDemand, &error)
          && structuredDemand.size() == 1 && structuredDemand.first().code == "W1" && structuredDemand.first().required == 6,
          "Structured process BOM must consume the subassembly on the final assembly stage");

    Session session;
    session.userId = 1;
    session.roleCode = "ADMIN";
    checkProcessMaterialList(db, structuredProduct.value(0).toLongLong(), session);
    MaterialPage page(db, session);
    page.show();
    auto *tabs = page.findChild<QTabBar *>();
    auto *tree = page.findChild<QTreeWidget *>();
    auto root = [&] { return tree->topLevelItem(0); };
    check(root()->child(0)->child(0)->text(5) == "6", "Ordinary BOM was overwritten");
    auto *materialJson = button(page, "导入成品 BOM JSON");
    auto *processJson = button(page, "导入工艺 BOM JSON");
    checkHierarchyActions(page);
    check(materialJson->isVisible() && !processJson->isVisible(), "Wrong ordinary BOM action");
    QTemporaryDir temp;
    check(temp.isValid(), temp.errorString());
    auto *exportButton = button(page, "导出 JSON");
    chooseJsonFile(exportButton, {});
    check(QDir(temp.path()).isEmpty(), "Cancelled export created a file");
    const QString hierarchy = temp.filePath("成品配方.json");
    const auto exported = chooseJsonFile(exportButton, temp.filePath("成品配方"));
    check(exported.contains(QDir::toNativeSeparators(hierarchy)), "Unexpected export result: " + exported);
    auto material = readJson(hierarchy);
    auto frame = material["nodes"].toArray().first().toObject();
    auto bolt = frame["items"].toArray().first().toObject();
    check(material["bomType"] == "material" && material["productCode"] == "P1" && frame["code"] == "W1"
          && frame["quantity"] == 2 && bolt["name"] == "Bolt" && bolt["quantity"] == 3, "Incorrect material export");
    frame["quantity"] = 1234567.890123;
    material["nodes"] = QJsonArray{frame};
    writeJson(hierarchy, material);
    chooseJsonFile(materialJson, hierarchy);
    const QString exact = temp.filePath("precision.json");
    chooseJsonFile(exportButton, exact);
    check(readJson(exact) == material, "Round trip lost node quantity precision");
    frame["quantity"] = 3;
    material["nodes"] = QJsonArray{frame};
    writeJson(hierarchy, material);
    check(chooseJsonFile(materialJson, hierarchy, false).contains("成品 BOM"), "Wrong confirmation");
    check(root()->child(0)->text(4).toDouble() > 1000000, "Cancel changed ordinary BOM");
    chooseJsonFile(materialJson, hierarchy);
    check(root()->child(0)->child(0)->text(5) == "9", "Ordinary JSON did not replace hierarchy");
    tabs->setCurrentIndex(1);
    check(root()->child(0)->child(0)->text(5) == "10", "Ordinary import changed process BOM");
    check(processJson->isVisible() && !materialJson->isVisible(), "Wrong process BOM action");
    checkHierarchyActions(page);
    check(chooseJsonFile(processJson, hierarchy).contains("bomType"), "Allowed wrong JSON type");
    QFile recipe(temp.filePath("recipe.json"));
    check(recipe.open(QIODevice::WriteOnly), recipe.errorString());
    recipe.write(R"({"productCode":"P1","groups":[{"name":"Assembly","items":[{"code":"M1","name":"Bolt","quantity":2},{"code":"UNKNOWN","name":"Pending","quantity":1}]}]})");
    recipe.close();
    chooseJsonFile(processJson, recipe.fileName());
    check(root()->child(0)->text(0) == "Assembly", "Legacy JSON was not imported");
    const QString processPath = temp.filePath("工艺配方.json");
    chooseJsonFile(exportButton, processPath);
    auto process = readJson(processPath);
    auto group = process["groups"].toArray().first().toObject();
    check(process["bomType"] == "process" && process["productCode"] == "P1" && group["name"] == "Assembly"
          && group["items"].toArray().last().toObject()["code"] == "UNKNOWN", "Lost process group or pending material");
    group["name"] = "装配组";
    process["groups"] = QJsonArray{group};
    writeJson(processPath, process);
    chooseJsonFile(processJson, processPath);
    check(root()->child(0)->text(0) == "装配组", "Edited process export failed to import");
    tree->setCurrentItem(root()->child(0)->child(1));
    check(!button(page, "查看物料详情")->isEnabled(), "Missing archive resolved incorrectly");
    QSqlQuery raw(db);
    check(raw.exec("INSERT INTO materials(code,name,category_id,unit) "
                   "SELECT 'M2','Raw carrier',category_id,unit FROM materials WHERE code='M1'"),
          raw.lastError().text());
    editNode(page, "调整选中节点", "M2", 3);
    tree->setCurrentItem(root()->child(0)->child(1));
    editNode(page, "添加下级", "M1", 4);
    check(root()->child(0)->child(1)->child(0)->text(5) == "12", "Added subtree quantity");
    const QString nestedPath = temp.filePath("嵌套工艺.json");
    tree->setCurrentItem(root()->child(0)->child(1)->child(0));
    chooseJsonFile(exportButton, nestedPath);
    const auto nested = readJson(nestedPath);
    const auto assembly = nested["nodes"].toArray().first().toObject();
    const auto assemblyItems = assembly["items"].toArray();
    check(assembly["name"] == "装配组" && assemblyItems.size() == 2 &&
          assemblyItems.last().toObject()["items"].toArray().first().toObject()["quantity"] == 4,
          "Selecting a leaf lost the rest of the process tree");
    auto twoGroups = assembly;
    twoGroups["quantity"] = 2;
    auto nestedProcess = nested;
    nestedProcess["nodes"] = QJsonArray{twoGroups, QJsonObject{{"name","P1总装"}, {"items",
        QJsonArray{QJsonObject{{"code","M1"},{"name","Bolt"},{"quantity",7}}}}}};
    writeJson(nestedPath, nestedProcess);
    chooseJsonFile(processJson, nestedPath);
    QSqlQuery product(db);
    check(product.exec("SELECT id FROM materials WHERE code='P1'") && product.next(), "Product archive");
    const auto id = product.value(0).toLongLong();
    ProcessBom saved;
    check(ProcessBom::load(db, id, saved, error), error);
    QList<ProcessBomUsage> lines;
    check(saved.groups.first().issueMaterials(3, lines, error) && lines.size()==1
              && lines.first().quantity == 28, "Expected per-machine issue quantity 2 x (2 + 3 x 4)");
    checkProcessIssue(db, session, id);
    tree->setCurrentItem(root()->child(0)->child(1));
    QTimer::singleShot(0, confirm);
    button(page, "删除选中节点")->click();
    check(root()->child(0)->childCount() == 1, "Remove subtree");
    check(!saved.store(db, id, &saved.originalPayload, error), "Overwrote concurrent edit");
    QTimer::singleShot(0, confirm);
    button(page, "清空整棵BOM")->click();
    check(root()->childCount() == 0, "Clear process tree");
    ProductionTask batch;
    QSqlQuery run(db);
    check(run.exec("SELECT id FROM production_runs WHERE batch_no='TASK-1'") && run.next(), "Missing test run");
    check(ProductionTask::load(db, run.value(0).toLongLong(), id, batch, &error)
          && batch.issueStages().first().name == "装配组", "Clearing the master BOM changed a posted task");
    check(ProductionTask::load(db, 0, id, batch, &error) && batch.issueStages().isEmpty(),
          "Exposed material assembly stages without a process BOM");
    check(!exportButton->isEnabled(), "Empty tree offered an unusable export");
    editNode(page, "添加下级", "W1", 2);
    check(root()->child(0)->text(5) == "2", "Create from empty root");
    tabs->setCurrentIndex(0);
    check(materialJson->isVisible() && root()->child(0)->child(0)->text(5) == "9", "Ordinary BOM isolation");
    check(chooseJsonFile(materialJson, processPath).contains("bomType"), "Accepted process export in material tab");
    check(chooseJsonFile(materialJson, recipe.fileName()).contains("UNKNOWN"), "Missing archive not reported");
    check(root()->child(0)->child(0)->text(5) == "9", "Invalid JSON changed ordinary tree");
    session.roleCode = "VIEWER";
    MaterialPage viewer(db, session);
    viewer.findChild<QTabBar *>()->setCurrentIndex(1);
    check(button(viewer, "导出 JSON")->isEnabled(), "Viewer cannot export the displayed BOM");
    for (const QString &name : {"导入成品 BOM JSON","导入工艺 BOM JSON","导入BOM","添加下级","调整选中节点","删除选中节点","清空整棵BOM"})
        check(!button(viewer, name)->isEnabled(), "Read-only user can edit");
    qInfo("PASS material and process BOM maintenance, process issue stages, partial issues and snapshot compatibility");
}
