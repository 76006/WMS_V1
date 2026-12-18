#include "database/SchemaMigrator.h"
#include "services/InventoryService.h"

#include <QCoreApplication>
#include <QSqlError>
#include <QSqlQuery>
#include <QTextStream>
#include <stdexcept>

namespace {
void require(bool ok, const QString &message)
{
    if (!ok) throw std::runtime_error(message.toStdString());
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    try {
        auto db = QSqlDatabase::addDatabase("QSQLITE");
        db.setDatabaseName(":memory:");
        QString error;
        require(db.open(), db.lastError().text());
        require(SchemaMigrator::migrate(db, &error), error);
        QSqlQuery q(db);
        const auto sql = [&](const QString &statement) {
            require(q.exec(statement), q.lastError().text() + " " + statement);
        };
        const auto value = [&](const QString &statement) {
            sql(statement);
            require(q.next(), "Missing row for " + statement);
            return q.value(0);
        };
        sql("INSERT INTO warehouses(id,code,name) VALUES(50,'W','Test')");
        sql("INSERT INTO locations(id,warehouse_id,code) VALUES(51,50,'L')");
        sql("INSERT INTO materials(id,code,name,unit,require_serial,require_batch) "
            "VALUES(52,'M','Test','pcs',1,1)");
        sql("INSERT INTO users(id,role_id,username,display_name,password_hash) "
            "SELECT 53,id,'readonly','Readonly','x' FROM roles WHERE code='PRODUCTION'");
        InventoryService service(db, 1), viewer(db, 53);
        StockMovementRequest receipt;
        receipt.documentDate = QDate(2026, 1, 2);
        receipt.materialId = 52;
        receipt.warehouseId = 50;
        receipt.locationId = 51;
        receipt.batchNo = "B";
        receipt.quantity = 10;
        receipt.documentType = "QTRK";
        for (int i = 0; i < 10; ++i) receipt.serialNumbers << QString("SN%1").arg(i);
        PostedDocument source, loan, returned;
        require(service.postInbound(receipt, &source, &error), error);
        MaterialLoanRequest request;
        static_cast<StockMovementRequest &>(request) = receipt;
        request.quantity = 3;
        request.serialNumbers = {"SN0", "SN1", "SN2"};
        request.department = "Lab";
        request.borrower = "A";
        request.reason = "Research";
        request.dueDate = receipt.documentDate.addDays(2);
        request.submissionToken = "loan-token";
        auto future = request;
        future.documentDate = QDate::currentDate().addDays(1);
        future.dueDate = future.documentDate;
        require(!service.postMaterialLoan(future, nullptr, &error), "Future loan accepted");
        require(!viewer.postMaterialLoan(request, nullptr, &error), "Viewer posted loan");
        require(service.postMaterialLoan(request, &loan, &error), error);
        require(!service.postMaterialLoan(request, nullptr, &error), "Duplicate loan accepted");
        auto bad = request;
        bad.submissionToken = "bad-token";
        bad.serialNumbers = {"SN3", "SN4", "absent"};
        require(!service.postMaterialLoan(bad, nullptr, &error), "Invalid SN accepted");
        require(value("SELECT COUNT(*) FROM business_documents").toInt() == 2, "Rollback leaked documents");
        require(value("SELECT COUNT(*) FROM serial_numbers WHERE status='OUTBOUND'").toInt() == 3, "SN count");
        require(value("SELECT COUNT(*) FROM stock_with_loans WHERE quantity=7 AND loaned_quantity=3 AND total_quantity=10").toInt() == 1,
                "Incorrect available/loaned balance");
        InventoryCountRequest count;
        count.documentDate = receipt.documentDate;
        count.submissionToken = "count-token";
        InventoryCountLine counted;
        counted.materialId = 52;
        counted.warehouseId = 50;
        counted.locationId = 51;
        counted.batchNo = "B";
        counted.systemQuantity = 7;
        counted.actualQuantity = 10;
        counted.differenceReason = "found serials";
        counted.serialNumbersSpecified = true;
        counted.serialNumbers = receipt.serialNumbers;
        count.lines = {counted};
        require(!service.postInventoryCount(count, nullptr, &error), "Inventory count reclaimed loaned serials");
        PostedDocumentEdit edit;
        require(service.loadPostedDocument(loan.documentId, &edit, &error), error);
        ReversalRequest reverse;
        reverse.sourceItemId = edit.lines.first().itemId;
        reverse.documentDate = receipt.documentDate;
        reverse.quantity = 1;
        reverse.serialNumbers = {"SN0"};
        require(!service.reverseItem(reverse, nullptr, &error), "Loan partly reversed");
        edit.documentType = "QTCK";
        require(!service.revisePostedDocument(edit, &error), "Loan revised to ordinary outbound");
        require(!service.reversePostedDocument(loan.documentId, "A", "Test", nullptr, &error), "Loan reversed");
        require(!service.renewMaterialLoan(loan.documentId, 0, "x", &error), "Zero days");
        require(service.renewMaterialLoan(loan.documentId, 4, "renew-token", &error), error);
        require(!service.renewMaterialLoan(loan.documentId, 4, "renew-token", &error), "Duplicate renewal");
        require(value("SELECT due_date FROM material_loans").toString() == "2026-01-08", "Renewal date");
        const auto time = QDateTime(QDate(2026,1,7), QTime(9,10));
        require(!service.returnMaterialLoan(loan.documentId, "B", time.addDays(-7), nullptr, &error), "Return predates loan");
        require(!service.returnMaterialLoan(loan.documentId, "B", QDateTime::currentDateTime().addDays(1), nullptr, &error),
                "Future return accepted");
        require(!viewer.returnMaterialLoan(loan.documentId, "B", time, nullptr, &error), "Unauthorized return");
        require(service.returnMaterialLoan(loan.documentId, "B", time, &returned, &error), error);
        require(!service.returnMaterialLoan(loan.documentId, "B", time, nullptr, &error), "Duplicate return");
        require(!service.renewMaterialLoan(loan.documentId, 1, "renew2", &error), "Renewed closed loan");
        require(!service.reversePostedDocument(returned.documentId, "A", "Test", nullptr, &error), "Return reversed");
        require(value("SELECT COUNT(*) FROM stock_with_loans WHERE quantity=10 AND loaned_quantity=0 AND total_quantity=10").toInt() == 1,
                "Return balance");
        require(value("SELECT COUNT(*) FROM serial_numbers WHERE status='IN_STOCK' AND location_id=51").toInt() == 10,
                "Returned SN state");
        require(value("SELECT returner FROM material_loans").toString() == "B", "Return handler");
        require(value("SELECT COUNT(*) FROM inventory_ledger").toInt() == 3, "Unexpected ledger count");
        sql("PRAGMA foreign_key_check");
        require(!q.next(), "Invalid foreign key");
        QTextStream(stdout) << "PASS: SQLite loan posting, rollback, renewal, full return, permissions, serials and stock\n";
        return 0;
    } catch (const std::exception &e) {
        QTextStream(stderr) << e.what() << '\n';
        return 1;
    }
}
