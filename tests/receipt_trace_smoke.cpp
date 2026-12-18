#include "database/SchemaMigrator.h"
#include "network/RemoteBackend.h"
#include "ui/pages/BatchTracePage.h"

#include <QApplication>
#include <QComboBox>
#include <QLineEdit>
#include <QSqlError>
#include <QSqlQuery>
#include <QTableWidget>

static void check(bool ok, const QString &message)
{
    if (!ok) qFatal("%s", qPrintable(message));
}

static void search(QLineEdit *keyword, const QString &value)
{
    keyword->setText(value);
    check(QMetaObject::invokeMethod(keyword, "returnPressed"), "Search unavailable");
}

static int checkLanTrace()
{
    const auto db = RemoteBackend::connect(QUrl(qEnvironmentVariable("WMS_TRACE_URL")), qgetenv("WMS_TRACE_TOKEN"));
    BatchTracePage page(db);
    auto *keyword = page.findChild<QLineEdit *>();
    auto *warehouse = page.findChild<QComboBox *>();
    auto *summary = page.findChild<QTableWidget *>();
    check(keyword && warehouse && summary, "Missing LAN trace controls");
    search(keyword, "shared-batch");
    QStringList producedLots;
    for (int row = 0; row < summary->rowCount(); ++row) {
        if (summary->item(row, 7)->text() == "SHARED-BATCH")
            producedLots.append(summary->item(row, 2)->text());
    }
    check(producedLots.contains("GROUP-LOT-1") && producedLots.contains("GROUP-LOT-2"),
          "Lowercase parent batch search missed component lots on PostgreSQL");
    search(keyword, "a0126003");
    check(summary->rowCount() == 1 && summary->item(0, 2)->text() == "GROUP-LOT-1"
          && summary->item(0, 7)->text() == "SHARED-BATCH" && summary->item(0, 8)->text() == "A0126003",
          "Mixed producing and consuming plans missing on PostgreSQL");
    const int otherWarehouse = warehouse->findText("TEST-B", Qt::MatchStartsWith);
    check(otherWarehouse > 0, "Warehouse fixture missing on PostgreSQL");
    warehouse->setCurrentIndex(otherWarehouse);
    check(summary->rowCount() == 0, "Warehouse filter leaked a PostgreSQL plan association");
    return 0;
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    if (app.arguments().contains("--lan")) return checkLanTrace();
    auto db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QString error;
    check(db.open() && SchemaMigrator::migrate(db, &error), error);
    const auto sql = [&](const QString &statement) {
        QSqlQuery q(db);
        if (!q.exec(statement)) qFatal("%s: %s", qPrintable(statement), qPrintable(q.lastError().text()));
    };
    sql("INSERT INTO warehouses(id,code,name) VALUES(50,'A','A'),(51,'B','B')");
    sql("INSERT INTO locations(id,warehouse_id,code) VALUES(60,50,'A1'),(61,51,'B1')");
    sql("INSERT INTO materials(id,code,name,unit) VALUES(70,'C','Component','pc'),"
        "(71,'P','Product','pc'),(72,'C2','Other component','pc')");
    sql("INSERT INTO production_runs(id,batch_no,product_material_id,product_name,planned_quantity,created_by) "
        "VALUES(80,'PRODUCE-11',71,'Product',10,1),(81,'CONSUME-22',71,'Product',10,1)");
    sql("INSERT INTO business_documents(id,document_no,document_type,stock_direction,document_date,status,"
        "production_run_id,created_by) VALUES "
        "(90,'R1','CPRK','IN','2026-01-10','PARTIALLY_REVERSED',80,1),"
        "(91,'R2','CPRK','IN','2026-01-10','REVERSED',80,1),"
        "(92,'CX2','CX','OUT','2026-01-11','POSTED',NULL,1),"
        "(93,'I1','SCLL','OUT','2026-01-12','POSTED',81,1),"
        "(94,'R3','CPRK','IN','2026-01-13','POSTED',80,1),"
        "(95,'R4','QTRK','IN','2026-01-13','POSTED',NULL,1),"
        "(96,'CX1','CX','OUT','2026-01-11','POSTED',80,1)");
    sql("UPDATE business_documents SET source_document_id=91 WHERE id=92");
    sql("UPDATE business_documents SET source_document_id=90 WHERE id=96");
    sql("INSERT INTO production_document_stages(document_id,production_run_id,stage_key) VALUES"
        "(90,80,'process:1'),(91,80,'process:1'),(94,80,'process:1')");
    sql("INSERT INTO business_document_items(id,document_id,line_number,material_id,batch_no,quantity,"
        "reversed_quantity,warehouse_id,location_id) VALUES "
        "(100,90,1,70,'LOT-1',3,1,50,60),(101,91,1,70,'LOT-2',2,2,50,60),"
        "(102,92,1,70,'LOT-2',2,0,50,60),(103,93,1,70,'LOT-1',1,0,50,60),"
        "(104,94,1,70,'LOT-3',2,0,51,61),(105,95,1,72,'LOT-1',1,0,50,60),"
        "(106,96,1,70,'LOT-1',1,0,50,60)");
    sql("UPDATE business_document_items SET source_item_id=101 WHERE id=102");
    sql("UPDATE business_document_items SET source_item_id=100 WHERE id=106");
    sql("INSERT INTO inventory_ledger(business_type,document_id,document_item_id,material_id,batch_no,"
        "quantity_in,quantity_out,quantity_before,quantity_after,warehouse_id,location_id,operator_id) "
        "SELECT d.document_type,d.id,i.id,i.material_id,i.batch_no,"
        "CASE WHEN d.stock_direction='IN' THEN i.quantity ELSE 0 END,"
        "CASE WHEN d.stock_direction='OUT' THEN i.quantity ELSE 0 END,"
        "CASE WHEN i.id IN (102,103) THEN 2 WHEN i.id=106 THEN 3 ELSE 0 END,"
        "CASE WHEN i.id=102 THEN 0 WHEN i.id=103 THEN 1 WHEN i.id=106 THEN 2 ELSE i.quantity END,"
        "i.warehouse_id,i.location_id,1 "
        "FROM business_document_items i JOIN business_documents d ON i.document_id=d.id");
    sql("INSERT INTO stock_balances(material_id,batch_no,warehouse_id,location_id,quantity) VALUES"
        "(70,'LOT-1',50,60,1),(70,'LOT-2',50,60,0),(70,'LOT-3',51,61,2),(72,'LOT-1',50,60,1)");
    sql("INSERT INTO batches(material_id,batch_no) VALUES(70,'LOT-1'),(70,'LOT-2'),(70,'LOT-3'),(72,'LOT-1')");

    BatchTracePage page(db);
    auto *keyword = page.findChild<QLineEdit *>();
    auto *warehouse = page.findChild<QComboBox *>();
    const auto tables = page.findChildren<QTableWidget *>();
    check(keyword && warehouse && tables.size() == 2, "Missing trace controls");
    auto *summary = tables.at(0);
    auto *history = tables.at(1);
    search(keyword, "PRODUCE-11");
    check(summary->rowCount() == 3, "Producing plan must find three independent lots of the correct material");
    int produced = -1, consumed = -1;
    for (int i = 0; i < summary->columnCount(); ++i) {
        const QString header = summary->horizontalHeaderItem(i)->text();
        if (header == "入库所属生产批次") produced = i;
        if (header == "使用生产批次") consumed = i;
    }
    check(produced >= 0 && consumed >= 0, "Missing separate producing and consuming plan columns");
    check(summary->item(0, 2)->text() == "LOT-1" && summary->item(0, produced)->text() == "PRODUCE-11"
          && summary->item(0, consumed)->text() == "CONSUME-22", "Partially reversed origin or consuming plan lost");
    check(summary->item(1, 2)->text() == "LOT-2" && summary->item(1, produced)->text().contains("已撤销"),
          "Fully reversed receipt needs an explicit historical label");
    summary->selectRow(1);
    check(history->rowCount() == 2 && history->item(0, 2)->text() == "CX"
          && history->item(0, 8)->text() == "PRODUCE-11", "Missing reversal audit row or its plan");
    warehouse->setCurrentIndex(warehouse->findData(51));
    check(summary->rowCount() == 1 && summary->item(0, 2)->text() == "LOT-3", "Warehouse filter leaked another lot");
    warehouse->setCurrentIndex(0);
    search(keyword, "CONSUME-22");
    check(summary->rowCount() == 1 && summary->item(0, 2)->text() == "LOT-1", "Consuming plan search failed");
    search(keyword, "LOT-1");
    check(summary->rowCount() == 2 && summary->item(1, 0)->text() == "C2"
          && summary->item(1, produced)->text().isEmpty(), "Same lot text leaked across materials");
    return 0;
}
