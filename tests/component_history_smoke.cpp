#include "database/SchemaMigrator.h"
#include "services/InventoryService.h"
#include "services/ProductionTask.h"

#include <QCoreApplication>
#include <QSqlError>
#include <QSqlQuery>

namespace {
void check(bool ok, const QString &message)
{
    if (!ok) qFatal("%s", qPrintable(message));
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    auto db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QString error;
    check(db.open() && SchemaMigrator::migrate(db, &error), error);
    const auto sql = [&](const QString &statement) {
        QSqlQuery q(db);
        if (!q.exec(statement)) qFatal("%s: %s", qPrintable(statement), qPrintable(q.lastError().text()));
        return q;
    };
    const auto scalar = [&](const QString &statement) {
        auto q = sql(statement);
        check(q.next(), statement);
        return q.value(0).toLongLong();
    };
    sql("INSERT INTO warehouses(id,code,name) VALUES(50,'W','Warehouse')");
    sql("INSERT INTO locations(id,warehouse_id,code) VALUES(51,50,'L')");
    sql("INSERT INTO materials(id,code,name,unit,category_id) SELECT 52,'P','Product','台',id "
        "FROM material_categories WHERE code='FINISHED'");
    sql("INSERT INTO materials(id,code,name,unit) VALUES(53,'PART','Shared part','个')");
    sql("INSERT INTO materials(id,code,name,unit,category_id) SELECT 54,'W01','手具组件','套',id "
        "FROM material_categories WHERE code='SEMI'");
    sql(R"(INSERT INTO process_boms(product_material_id,payload) VALUES(52,'{"productCode":"P","nodes":[
        {"name":"主控板组件","items":[{"code":"PART","quantity":1}]},
        {"name":"检测板组件","items":[{"code":"PART","quantity":1}]},
        {"name":"外观组件","items":[{"code":"W01","name":"手具组件","quantity":1,"items":[{"code":"PART","quantity":1}]}]}
    ]}'))");

    InventoryService inventory(db, 1);
    const ProductionRunRequest run{"MIXED-1", 52, 10};
    qlonglong runId = 0;
    StockMovementRequest line;
    line.documentDate = QDate(2026, 1, 2);
    line.documentType = "QTRK";
    line.materialId = 53;
    line.warehouseId = 50;
    line.locationId = 51;
    line.quantity = 100;
    line.batchNo = "B1";
    check(inventory.postInbound(line, nullptr, &error), error);
    line.quantity = 2;
    StockDocumentRequest issue;
    issue.documentDate = line.documentDate;
    issue.notes = "检测板组件补料";
    issue.submissionToken = "legacy-mixed";
    for (const QString &note : QStringList{"主控板组件", "本次用于检测板组件补料", "主控板组件；检测板组件",
                                          "试制", "", "", "阶段：ｗ０１", "W010", "外观组件 ／ 手具组件"}) {
        line.notes = note;
        issue.lines.append(line);
    }
    PostedDocument mixed;
    check(inventory.postProductionIssue(run, issue, &mixed, &runId, &error), error);
    sql(QString(R"(INSERT INTO document_forms(document_id,form_kind,payload) VALUES(%1,'productionIssue',
        '{"fields":{"notes":""},"lines":[{},{},{},{},{"code":"PART","notes":"主控板组件"},
        {"code":"WRONG","notes":"主控板组件"}]}'))").arg(mixed.documentId));
    auto ordered = sql(QString("SELECT id FROM business_document_items WHERE document_id=%1 ORDER BY line_number")
                           .arg(mixed.documentId));
    QList<qlonglong> ids;
    while (ordered.next()) ids.append(ordered.value(0).toLongLong());
    check(ids.size() == 9, "Missing fixture lines");

    ProductionReturnRequest returned;
    returned.sourceDocumentId = mixed.documentId;
    returned.documentDate = issue.documentDate;
    returned.submissionToken = "return-1";
    returned.lines = {{ids.first(), 1, 50, 51, {}, {}}};
    check(inventory.postProductionReturn(returned, nullptr, &error), error);
    ReversalRequest reversal;
    reversal.documentDate = issue.documentDate;
    reversal.sourceItemId = ids.at(1);
    reversal.quantity = 1;
    check(inventory.reverseItem(reversal, nullptr, &error), error);

    StockDocumentRequest receipt;
    receipt.documentDate = issue.documentDate;
    receipt.submissionToken = "old-receipt";
    receipt.productionRunId = runId;
    auto product = line;
    product.materialId = 52;
    product.quantity = 1;
    receipt.lines = {product};
    check(inventory.postFinishedGoodsInbound(receipt, nullptr, &error), error);

    ProductionTask task;
    check(ProductionTask::load(db, runId, 52, task, &error), error);
    QMap<QString, QString> stages;
    for (const auto &s : task.issueStages()) stages.insert(s.name, s.key);
    const QString control = stages.value("主控板组件"), detector = stages.value("检测板组件"),
                  handpiece = stages.value("外观组件 / 手具组件");
    check(!control.isEmpty() && !detector.isEmpty() && !handpiece.isEmpty(), "Missing fixture stages");
    ProductionIssueHistory history;
    check(task.issueHistory(db, runId, history, &error), error);
    const QList<QString> expected{control, detector, {}, {}, control, detector, handpiece, {}, handpiece};
    check(history.stageByItem.size() == ids.size() && history.hasUnassignedIssues, "Wrong history count");
    for (int i = 0; i < ids.size(); ++i)
        check(history.stageByItem.value(ids.at(i)) == expected.at(i), QString("Wrong stage for line %1").arg(i + 1));
    check(history.issuedByStage.value(control).value(53) == 3 && history.issuedByStage.value(detector).value(53) == 3
          && history.issuedByStage.value(handpiece).value(53) == 4 && history.issuedByStage.value({}).value(53) == 6,
          "Incorrect net attribution of mixed issues, returns and reversals");
    check(ProductionTask::received(db, runId, "0", &error) == 1, "Missing historical finished receipt");

    issue.productionStageKey = control;
    issue.productionBomFingerprint = task.fingerprint();
    issue.submissionToken = "new-component";
    line.notes = "检测板组件";
    issue.lines = {line};
    check(inventory.postProductionIssue(run, issue, nullptr, nullptr, &error), error);
    receipt.productionStageKey = "0";
    receipt.productionBomFingerprint = task.fingerprint();
    receipt.submissionToken = "new-receipt";
    check(inventory.postFinishedGoodsInbound(receipt, nullptr, &error), error);
    check(ProductionTask::received(db, runId, "0", &error) == 2, "Old receipt lost after stage activation");
    sql("UPDATE process_boms SET payload='{}' WHERE product_material_id=52");
    check(ProductionTask::load(db, runId, 52, task, &error) && task.fingerprint() == issue.productionBomFingerprint,
          "Snapshot changed after the master recipe changed");
    QList<ProductionDemand> demand;
    check(task.demand(db, runId, control, 10, demand, &error) && demand.size() == 1
          && demand.first().issued == 5 && demand.first().remaining() == 5, "Explicit stage did not override notes");
    check(task.batchDemand(db, runId, 10, demand, &error), error);
    double totalIssued = 0;
    for (const auto &d : demand) totalIssued += d.issued;
    check(totalIssued == 18, "Batch total omitted or double-counted unassigned material");
    check(!scalar(QString("SELECT COUNT(*) FROM production_document_stages WHERE document_id=%1").arg(mixed.documentId)),
          "Posting a component rewrote a historical slip");
    for (int i : {2, 3, 7}) {
        reversal.sourceItemId = ids.at(i);
        reversal.quantity = 2;
        check(inventory.reverseItem(reversal, nullptr, &error), error);
    }
    check(task.issueHistory(db, runId, history, &error) && !history.hasUnassignedIssues,
          "Fully reversed unresolved lines still affect progress");
    return 0;
}
