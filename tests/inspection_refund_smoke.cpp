#include "database/SchemaMigrator.h"
#include "network/BusinessWire.h"
#include "services/InspectionService.h"
#include "services/InventoryService.h"
#include "ui/pages/InspectionPage.h"

#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QPushButton>
#include <QSqlError>
#include <QSqlQuery>
#include <QTableWidget>
#include <QTextStream>
#include <QTimer>
#include <stdexcept>

namespace {
void check(bool ok, const QString &message)
{
    if (!ok) throw std::runtime_error(message.toStdString());
}
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    try {
        auto db = QSqlDatabase::addDatabase("QSQLITE");
        db.setDatabaseName(":memory:");
        QString error;
        check(db.open() && SchemaMigrator::migrate(db, &error), error);
        const auto sql = [&](const QString &statement) {
            QSqlQuery q(db);
            check(q.exec(statement), q.lastError().text() + statement);
        };
        sql("INSERT INTO warehouses(id,code,name) VALUES(50,'W','Warehouse')");
        sql("INSERT INTO locations(id,warehouse_id,code) VALUES(51,50,'L')");
        sql("INSERT INTO materials(id,code,name,unit) VALUES(52,'M','Material','pcs')");
        InspectionService service(db, 1);
        InventoryService inventory(db, 1);
        const QDate date(2026, 1, 5);
        const auto read = [&](qlonglong id) {
            InspectionNotice notice;
            check(service.readNotice(id, &notice, &error), error);
            return notice;
        };
        const auto create = [&](const QList<int> &quantities) {
            InspectionNoticeDraft draft;
            draft.arrivalDate = draft.notificationDate = date;
            draft.entrustedBy = "Buyer";
            draft.notificationDepartment = "QC";
            for (int qty : quantities) {
                InspectionNoticeLine line;
                line.materialId = 52;
                line.quantity = qty;
                line.batchNumber = QString("BATCH-%1").arg(draft.lines.size());
                draft.lines.append(line);
            }
            qlonglong id = 0;
            check(service.createNotice(draft, &id, nullptr, &error), error);
            return read(id);
        };
        const auto pending = [&](qlonglong id) {
            QList<InspectionNotice> notices;
            check(service.listNotices({"PENDING"}, {}, &notices, &error), error);
            for (const auto &notice : notices) if (notice.id == id) return true;
            return false;
        };
        const auto history = [&](const InspectionNotice &notice) {
            QList<InspectionResultRecord> records;
            check(service.listResults(notice.inspectionNumber, &records, &error), error);
            return records;
        };
        auto notice = create({10, 4});
        const auto first = notice.lines[0].id;
        const auto second = notice.lines[1].id;
        InspectionNoticeResult result;
        result.inspectionDate = date;
        result.inspectorName = "QC";
        result.attachmentFileName = "report.txt";
        result.attachmentMimeType = "text/plain";
        result.attachmentData = "test inspection";
        result.lines = {{first, 7, 3, 1}, {second, 0, 4, 4}};
        auto invalid = result;
        invalid.lines[0].refundQuantity = 4;
        check(!service.recordResult(notice.id, invalid, &error) && history(notice).isEmpty(),
              "Refund beyond the failed quantity was accepted");
        auto wire = BusinessWire::Codec<InspectionNoticeResult>::put(result);
        check(BusinessWire::Codec<InspectionNoticeResult>::get(wire).lines[0].refundQuantity == 1,
              "LAN transport lost the refund split");
        check(service.recordResult(notice.id, result, &error), error);
        notice = read(notice.id);
        check(pending(notice.id) && notice.qualifiedQuantity == 7 && notice.refundQuantity == 5
              && notice.unqualifiedQuantity - notice.refundQuantity == 2, "Mixed notice totals");
        const auto initialRecord = history(notice).first();
        check(initialRecord.refundQuantity == 5, "History totals lost the refund");
        InspectionNoticeDraft reordered;
        reordered.arrivalDate = reordered.notificationDate = date;
        reordered.entrustedBy = "Buyer";
        reordered.notificationDepartment = "QC";
        reordered.lines = {notice.lines[1], notice.lines[0]};
        check(service.updateNotice(notice.id, reordered, nullptr, &error), error);
        check(read(notice.id).lines[1].id == first && read(notice.id).refundQuantity == 5,
              "Editing the notice detached a refund from its original material");
        StockMovementRequest movement;
        movement.materialId = 52;
        movement.warehouseId = 50;
        movement.locationId = 51;
        movement.batchNo = notice.lines[0].batchNumber;
        movement.quantity = 7;
        StockDocumentRequest receipt;
        receipt.documentType = "CGRK";
        receipt.documentDate = date;
        receipt.handlerName = "Warehouse";
        receipt.submissionToken = "initial-receipt";
        receipt.inspectionNoticeId = notice.id;
        receipt.lines = {movement};
        PostedDocument posted;
        check(inventory.postStockDocument(receipt, true, &posted, &error), error);
        check(read(notice.id).inboundQuantity == 7 && pending(notice.id), "Receipt hid pending repair");
        InspectionNoticeResult recheck = result;
        recheck.lines = {{first, 3, 0, 0}};
        check(!service.recordResult(notice.id, recheck, &error), "Refund entered the reinspection");
        recheck.lines = {{first, 2, 0, 0}};
        check(service.recordResult(notice.id, recheck, &error), error);
        notice = read(notice.id);
        check(!pending(notice.id) && notice.status == "QUALIFIED" && notice.qualifiedQuantity == 9
              && notice.refundQuantity == 5 && notice.inboundQuantity == 7, "Repair completion totals");
        auto conflicting = result;
        conflicting.lines[0].refundQuantity = 2;
        check(!service.updateResult(initialRecord.id, conflicting, &error), "History edit invalidated a later round");
        InspectionResultRecord detail;
        check(service.readResult(initialRecord.id, &detail, &error), error);
        check(detail.lines[0].refundQuantity == 1 && history(notice).size() == 2, "Invalid edit changed history");

        receipt.lines[0].quantity = 2;
        receipt.submissionToken = "reinspection-receipt";
        check(inventory.postStockDocument(receipt, true, &posted, &error), error);
        check(read(notice.id).status == "USED" && !pending(notice.id), "Receipt reopened refunded quantity");
        check(inventory.reversePostedDocument(posted.documentId, "Warehouse", "Correction", nullptr, &error), error);
        check(read(notice.id).status == "QUALIFIED" && !pending(notice.id), "Reversal reopened refunded quantity");

        auto legacy = create({10});
        result.lines = {{legacy.lines[0].id, 0, 10, 0}};
        check(service.recordResult(legacy.id, result, &error), error);
        const auto legacyId = history(legacy).first().id;
        sql(QString("UPDATE inspection_result_items SET refund_quantity=NULL WHERE result_id=%1").arg(legacyId));
        check(pending(legacy.id) && history(legacy).first().undisposedQuantity == 10, "Legacy items disappeared");
        Session admin;
        admin.userId = 1;
        admin.roleCode = "ADMIN";
        InspectionPage page(db, admin);
        QTableWidget *pendingTable = nullptr;
        for (auto *table : page.findChildren<QTableWidget *>()) {
            if (table->property("excelExportTitle").toString() == QStringLiteral("在检列表")) pendingTable = table;
        }
        check(pendingTable && pendingTable->rowCount() == 1
              && pendingTable->item(0, 1)->text() == legacy.inspectionNumber, "Wrong notices in pending table");
        pendingTable->selectRow(0);
        bool splitSaved = false;
        QTimer::singleShot(0, [&] {
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!dialog) return;
            auto *table = dialog->findChild<QTableWidget *>();
            auto *buttons = dialog->findChild<QDialogButtonBox *>();
            auto *refund = table && table->rowCount() == 1
                ? qobject_cast<QDoubleSpinBox *>(table->cellWidget(0, 7)) : nullptr;
            if (!refund || !buttons) { dialog->reject(); return; }
            refund->setValue(10);
            buttons->button(QDialogButtonBox::Save)->click();
            splitSaved = dialog->result() == QDialog::Accepted;
        });
        check(QMetaObject::invokeMethod(&page, "editPendingDisposition") && splitSaved
              && pendingTable->rowCount() == 0, "Disposition action failed to clear the pending table");
        check(!pending(legacy.id) && read(legacy.id).status == "UNQUALIFIED" && history(legacy).size() == 1
              && history(legacy).first().refundQuantity == 10, "Legacy refund created an extra round or stayed open");
        QList<InspectionNotice> inboundChoices;
        check(service.listQualifiedUnused(&inboundChoices, &error), error);
        for (const auto &choice : inboundChoices) check(choice.id != legacy.id, "Refund eligible for inbound");
        QTextStream(stdout) << "PASS mixed dispositions, receipts, reversal, reinspection, history and legacy refund\n";
        return 0;
    } catch (const std::exception &e) {
        QTextStream(stderr) << e.what() << '\n';
        return 1;
    }
}
