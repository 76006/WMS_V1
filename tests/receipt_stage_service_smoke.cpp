#include "database/SchemaMigrator.h"
#include "services/InventoryService.h"
#include "services/OfficeTemplateService.h"
#include "services/ProductionTask.h"

#include <QCoreApplication>
#include <QFile>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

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
        return q.value(0);
    };
    sql("INSERT INTO warehouses(id,code,name) VALUES(50,'W','Warehouse')");
    sql("INSERT INTO locations(id,warehouse_id,code) VALUES(51,50,'L')");
    sql("INSERT INTO materials(id,code,name,unit,category_id) SELECT 52,'P','Product','台',id "
        "FROM material_categories WHERE code='FINISHED'");
    sql("INSERT INTO materials(id,code,name,unit) VALUES(53,'PART','Shared part','个')");
    sql("INSERT INTO materials(id,code,name,unit,category_id) SELECT 54,'S1','Board A','套',id "
        "FROM material_categories WHERE code='SEMI'");
    sql("INSERT INTO materials(id,code,name,unit,category_id) SELECT 55,'S2','Board B','套',id "
        "FROM material_categories WHERE code='SEMI'");
    sql("INSERT INTO materials(id,code,name,unit,category_id) SELECT 56,'Q','Product Q','台',id "
        "FROM material_categories WHERE code='FINISHED'");
    sql(R"(INSERT INTO process_boms(product_material_id,payload) VALUES(52,'{"productCode":"P","nodes":[
        {"name":"主控板组件","items":[{"code":"PART","quantity":1}]},
        {"name":"Board A","items":[{"code":"PART","quantity":1}]}
    ]}'))");
    sql("INSERT INTO process_boms(product_material_id,payload) SELECT 56,replace(payload,'\"P\"','\"Q\"') "
        "FROM process_boms WHERE product_material_id=52");
    sql("INSERT INTO production_runs(id,batch_no,product_material_id,product_name,planned_quantity,created_by) "
        "VALUES(60,'Z1',52,'Product',3,1),(61,'Z1',56,'Product Q',3,1),(62,'Z2',52,'Product',3,1)");

    InventoryService inventory(db, 1);
    const QString testPrefix = QStringLiteral("FORMTEST") + QUuid::createUuid().toString(QUuid::Id128);
    sql(QString("UPDATE number_rules SET prefix='%1' WHERE document_type='CPRK'").arg(testPrefix));
    ProductionTask task;
    check(ProductionTask::load(db, 60, 52, task, &error), error);
    StockDocumentRequest receipt;
    receipt.documentDate = QDate(2026, 11, 25);
    receipt.productionRunId = 60;
    receipt.productionBomFingerprint = task.fingerprint();
    receipt.productionStageKey = "process:1";
    receipt.submissionToken = "first";
    StockMovementRequest line;
    line.warehouseId = 50;
    line.locationId = 51;
    line.quantity = 2;
    line.batchNo = "BOARD-1";
    receipt.lines = {line, line};
    receipt.lines[1].batchNo = "BOARD-2";
    auto invalid = receipt;
    invalid.lines[0].materialId = 54;
    check(!inventory.postFinishedGoodsInbound(invalid, nullptr, &error), "Unrelated SEMI accepted");
    invalid = receipt;
    invalid.lines[1].locationId = -1;
    check(!inventory.postFinishedGoodsInbound(invalid, nullptr, &error), "Invalid second line accepted");
    check(scalar("SELECT COUNT(*) FROM materials WHERE name='主控板组件'").toInt() == 0
          && scalar("SELECT COUNT(*) FROM business_documents").toInt() == 0
          && scalar("SELECT COUNT(*) FROM production_task_boms").toInt() == 0
          && scalar("SELECT COUNT(*) FROM stock_balances").toInt() == 0,
          "Failed first receipt left archive, document, snapshot or stock");
    PostedDocument first;
    if (!inventory.postFinishedGoodsInbound(receipt, &first, &error))
        qFatal("First component receipt on a run without a snapshot failed: %s", qPrintable(error));
    const auto componentId = scalar("SELECT m.id FROM materials m JOIN material_categories c ON c.id=m.category_id "
                                    "WHERE m.name='主控板组件' AND c.code='SEMI' AND m.require_batch=1 AND m.unit='组'").toLongLong();
    check(scalar("SELECT COUNT(*) FROM production_task_boms WHERE production_run_id=60").toInt() == 1,
          "First receipt did not freeze its BOM");
    check(scalar(QString("SELECT COUNT(*) FROM stock_balances WHERE material_id=%1 AND quantity=2").arg(componentId)).toInt() == 2,
          "Two independent component lots were not stocked");
    check(scalar("SELECT status FROM production_runs WHERE id=60") == "OPEN"
          && inventory.productionRunReceivedQuantity(60, &error) == 0,
          "Component units counted toward finished production");

    PostedDocumentEdit edit;
    check(inventory.loadPostedDocument(first.documentId, &edit, &error), error);
    auto wrong = edit;
    for (auto &item : wrong.lines) item.materialId = 55;
    check(!inventory.revisePostedDocument(wrong, &error), "Revising the only receipt changed its stock identity");
    edit.lines[0].batchNo = "BOARD-A";
    edit.lines[0].quantity = 3;
    check(inventory.revisePostedDocument(edit, &error), error);
    // An older client recorded this component under the finished-product form kind.
    check(first.documentNumber.startsWith(testPrefix), "Unsafe test archive number");
    OfficeTemplateDocument oldForm;
    oldForm.kind = OfficeFormKind::FinishedGoodsInbound;
    oldForm.documentNumber = first.documentNumber;
    oldForm.documentDate = receipt.documentDate;
    StockMovementRequest archivedLine = line;
    archivedLine.materialId = componentId;
    oldForm.lines = OfficeTemplateService::materialLines(db, {archivedLine}, &error);
    check(OfficeTemplateService::attachToDocument(oldForm, db, 1, first.documentId, &error), error);
    const QString oldPath = OfficeTemplateService::archiveFilePath(oldForm);
    const auto attachment = scalar("SELECT attachment_id FROM document_forms");
    sql("UPDATE document_forms SET status='FAILED'");
    QStringList paths, errors;
    check(OfficeTemplateService::retryIncompleteDocumentForms(db, 1, first.documentId, &paths, &errors),
          errors.join('\n'));
    OfficeTemplateDocument semiForm = oldForm;
    semiForm.kind = OfficeFormKind::SemiFinishedInbound;
    const QString newPath = OfficeTemplateService::archiveFilePath(semiForm);
    check(oldPath != newPath && QFile::exists(newPath)
          && scalar("SELECT form_kind FROM document_forms") == "semiFinishedInbound"
          && scalar("SELECT attachment_id FROM document_forms") == attachment,
          "Legacy retry must correct the form, keep its attachment and archive as semi-finished");
    check(OfficeTemplateService::synchronizeDocumentForms(db, 1, first.documentId, &errors), errors.join('\n'));
    check(scalar("SELECT COUNT(*) FROM document_forms").toInt() == 1
          && scalar("SELECT payload FROM document_forms").toString().contains("BOARD-A")
          && scalar("SELECT original_file_name FROM attachments WHERE is_deleted=0").toString()
              == QStringLiteral("半成品入库单_%1.xlsx").arg(first.documentNumber),
          "Rebuilding the revised receipt must refresh the semi-finished attachment");
    check(QFile::remove(oldPath) && QFile::remove(newPath), "Could not clean up test archives");
    check(scalar("SELECT quantity FROM stock_balances WHERE batch_no='BOARD-A'").toInt() == 3
          && ProductionTask::received(db, 60, "process:1", &error) == 5,
          "Revision did not update component lot stock and quantity");
    ReversalRequest reversal;
    reversal.sourceItemId = edit.lines[0].itemId;
    reversal.quantity = 1;
    reversal.documentDate = receipt.documentDate;
    check(inventory.reverseItem(reversal, nullptr, &error), error);
    check(scalar("SELECT quantity FROM stock_balances WHERE batch_no='BOARD-A'").toInt() == 2
          && ProductionTask::received(db, 60, "process:1", &error) == 4,
          "Partial reversal did not reduce the specific lot and stage");

    StockDocumentRequest another = receipt;
    another.lines = {line};
    another.productionRunId = 62;
    another.submissionToken = "same-product-new-run";
    check(inventory.postFinishedGoodsInbound(another, nullptr, &error), error);
    check(scalar("SELECT i.material_id FROM business_document_items i JOIN business_documents d ON d.id=i.document_id "
                 "WHERE d.production_run_id=62").toLongLong() == componentId
          && scalar("SELECT COUNT(*) FROM materials WHERE name='主控板组件'").toInt() == 1,
          "Another plan of the same product recreated its component archive");
    another.productionRunId = 61;
    another.submissionToken = "different-product-same-batch";
    ProductionTask otherTask;
    check(ProductionTask::load(db, 61, 56, otherTask, &error), error);
    another.productionBomFingerprint = otherTask.fingerprint();
    PostedDocument secondProduct;
    check(inventory.postFinishedGoodsInbound(another, &secondProduct, &error), error);
    const auto otherId = scalar(QString("SELECT material_id FROM business_document_items WHERE document_id=%1")
                                    .arg(secondProduct.documentId)).toLongLong();
    check(otherId != componentId && ProductionTask::received(db, 61, "process:1", &error) == 2
          && ProductionTask::received(db, 60, "process:1", &error) == 4,
          "Same lot and plan number on a different product mixed components");
    check(inventory.reversePostedDocument(secondProduct.documentId, "Tester", "Correction", nullptr, &error), error);
    check(ProductionTask::received(db, 61, "process:1", &error) == 0
          && ProductionTask::received(db, 60, "process:1", &error) == 4,
          "Reversing the other product affected this run");

    StockDocumentRequest matched = receipt;
    matched.productionStageKey = "process:2";
    matched.submissionToken = "existing-stage";
    matched.lines = {line};
    matched.lines[0].materialId = 54;
    matched.lines[0].batchNo.clear();
    check(!inventory.postFinishedGoodsInbound(matched, nullptr, &error),
          "Component without a lot was accepted for an existing non-batch-required archive");
    matched.lines[0].batchNo = "Z1";
    PostedDocument named;
    check(inventory.postFinishedGoodsInbound(matched, &named, &error), error);
    check(inventory.loadPostedDocument(named.documentId, &edit, &error) && edit.lines[0].materialId == 54,
          "Exact-name matching failed to reuse a SEMI archive");
    edit.lines[0].batchNo.clear();
    check(!inventory.revisePostedDocument(edit, &error), "Revision erased the component lot");

    StockDocumentRequest finished = receipt;
    finished.productionStageKey = "0";
    finished.submissionToken = "finish";
    finished.lines = {line};
    finished.lines[0].materialId = 52;
    finished.lines[0].quantity = 3;
    finished.lines[0].batchNo = "FG";
    PostedDocument product;
    check(inventory.postFinishedGoodsInbound(finished, &product, &error), error);
    check(scalar("SELECT status FROM production_runs WHERE id=60") == "COMPLETED"
          && inventory.productionRunReceivedQuantity(60, &error) == 3, "Finished receipt did not complete the plan");
    check(inventory.reversePostedDocument(product.documentId, "Tester", "Correction", nullptr, &error), error);
    check(scalar("SELECT status FROM production_runs WHERE id=60") == "OPEN"
          && inventory.productionRunReceivedQuantity(60, &error) == 0, "Finished reversal did not reopen the plan");

    // A return restores the material lot on its issue. It is not component production.
    StockMovementRequest raw = line;
    raw.documentType = "QTRK";
    raw.documentDate = receipt.documentDate;
    raw.materialId = 53;
    raw.batchNo = "RAW-LOT";
    check(inventory.postInbound(raw, nullptr, &error), error);
    StockDocumentRequest issue = receipt;
    issue.submissionToken = "raw-issue";
    issue.lines = {raw};
    PostedDocument rawIssue;
    check(inventory.postProductionIssue({"Z1",52,3}, issue, &rawIssue, nullptr, &error), error);
    ProductionReturnRequest returned;
    returned.sourceDocumentId = rawIssue.documentId;
    returned.documentDate = receipt.documentDate;
    returned.submissionToken = "raw-return";
    const auto rawItem = scalar(QString("SELECT id FROM business_document_items WHERE document_id=%1").arg(rawIssue.documentId));
    returned.lines = {{rawItem.toLongLong(),1,50,51,{}, {}}};
    check(inventory.postProductionReturn(returned, nullptr, &error), error);
    check(scalar("SELECT quantity FROM stock_balances WHERE material_id=53 AND batch_no='RAW-LOT'").toInt() == 1
          && ProductionTask::received(db, 60, "process:1", &error) == 4,
          "Production return altered component receipts or the wrong lot");
    // An import applies to the next slip on an open batch, even if the batch posted
    // its first receipts with a client that only saved a single BOM snapshot.
    sql(R"(UPDATE process_boms SET payload='{"productCode":"P","groups":[
        {"name":"新工序","items":[{"code":"S2","quantity":1}]},
        {"name":"主控组件","items":[{"code":"PART","quantity":3}]}
    ]}' WHERE product_material_id=52)");
    ProductionTask revised;
    check(ProductionTask::loadForPosting(db, 60, 52, revised, &error), error);
    auto current = revised.issueStages();
    check(current.size() == 2 && current.first().name == "新工序" && current.last().name == "主控组件"
          && current.last().key != "process:1" && revised.receiptStages().size() == 3,
          "Active issue and receipt choices must reflect the imported recipe and ordering");
    const auto key = current.last().key;
    QList<ProductionDemand> remaining;
    check(revised.demand(db, 60, key, 3, remaining, &error) && remaining.size() == 1
          && remaining.first().required == 9 && remaining.first().issued == raw.quantity-1,
          "The revised requirement lost previously issued or returned materials");
    qlonglong stockId = 0;
    check(revised.receiptMaterial(db, 60, key, stockId, &error) && stockId == componentId
          && revised.stageReceived(db,60,key,&error) == 4 && revised.stageReceived(db,60,current.first().key,&error) == 0,
          "Renaming or reordering a process moved or duplicated its receipt progress");
    auto next = receipt;
    next.lines = {line};
    next.lines[0].quantity = 1;
    next.submissionToken = "after-import";
    check(!inventory.postFinishedGoodsInbound(next, nullptr, &error), "A stale receipt was allowed to post");
    next.productionBomFingerprint = revised.fingerprint();
    next.productionStageKey = "process:2";
    check(!inventory.postFinishedGoodsInbound(next, nullptr, &error), "Removed stage was allowed to post");
    next.productionStageKey = key;
    check(inventory.postFinishedGoodsInbound(next, nullptr, &error), error);
    check(ProductionTask::loadForPosting(db,60,52,task,&error) && task.fingerprint() == revised.fingerprint()
          && task.stageReceived(db,60,key,&error) == 5, "The revised BOM failed to survive reopening the batch");
    check(ProductionTask::load(db,60,52,task,&error) && task.stage("process:1")->name == "主控板组件"
          && task.stage(key)->name == "主控组件" && task.receiptMaterialName(key,"主控板组件") == "主控组件",
          "Old and new receipts must retain their respective stage names");
    check(inventory.loadPostedDocument(first.documentId,&edit,&error) && edit.lines.first().materialId == componentId, error);
    sql(R"(UPDATE process_boms SET payload='{"productCode":"P","groups":[
        {"name":"新工序","items":[{"code":"PART","quantity":2}]},
        {"name":"主控组件","items":[{"code":"S2","quantity":1}]}
    ]}' WHERE product_material_id=52)");
    check(ProductionTask::loadForPosting(db,60,52,task,&error), error);
    const auto moved = task.issueStages().first().key;
    check(task.demand(db,60,moved,3,remaining,&error) && remaining.size() == 1
          && remaining.first().issued == raw.quantity-1 && remaining.first().required == 6,
          "Moving a part within a batch must credit the one remaining stage that requires it");
    return 0;
}
