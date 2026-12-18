#include "database/SchemaMigrator.h"
#include "ui/pages/ProductionIssuePage.h"
#include "ui/pages/WarehousePage.h"
#include "ui/widgets/StockLineTable.h"

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QSqlError>
#include <QSqlQuery>
#include <QTableWidget>
#include <QTextStream>
#include <QTimer>

namespace {
void check(bool ok, const QString &message)
{
    if (!ok) qFatal("%s", qPrintable(message));
}

void assignDepartment(WarehousePage &page, const QString &department)
{
    auto *warehouses = page.findChildren<QTableWidget *>().first();
    const auto matches = warehouses->findItems(QStringLiteral("特配库"), Qt::MatchExactly);
    check(matches.size() == 1, "Missing warehouse in maintenance");
    warehouses->selectRow(matches.first()->row());
    QTimer::singleShot(0, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        auto *departments = dialog ? dialog->findChild<QComboBox *>() : nullptr;
        check(departments && departments->findData(department) >= 0, "Missing department selector");
        departments->setCurrentIndex(departments->findData(department));
        dialog->accept();
    });
    check(QMetaObject::invokeMethod(&page, "editWarehouse"), "Cannot edit warehouse");
}
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QTimer::singleShot(30000, [] { qFatal("Unexpected modal dialog during department warehouse test"); });
    auto db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QString error;
    check(db.open() && SchemaMigrator::migrate(db, &error), error);
    QSqlQuery sql(db);
    auto exec = [&](const QString &statement) {
        if (!sql.exec(statement)) qFatal("%s", qPrintable(sql.lastError().text() + statement));
    };
    exec("INSERT INTO warehouses(id,code,name) VALUES "
         "(1,'A','通用库'),(2,'B','原材料仓'),(3,'C','维修仓'),(4,'D','研发仓'),"
         "(5,'E','特配库'),(6,'F','生产仓'),(7,'G','停用库位仓')");
    exec("INSERT INTO locations(id,warehouse_id,code,is_active) "
         "SELECT id,id,'L',CASE WHEN id=7 THEN 0 ELSE 1 END FROM warehouses");
    exec("INSERT INTO materials(id,code,name,unit,default_warehouse_id) VALUES "
         "(1,'M1','物料一','个',1),(2,'M2','物料二','个',1)");
    exec("INSERT INTO stock_balances(material_id,warehouse_id,location_id,batch_no,quantity) "
         "SELECT m.id,w.id,w.id,w.code,CASE WHEN w.id=6 OR (w.id=5 AND m.id=2) THEN 0 ELSE 4 END "
         "FROM materials m CROSS JOIN warehouses w");
    exec("UPDATE warehouses SET issue_department='YFLL' WHERE id=7");
    Session session;
    session.roleCode = "ADMIN";
    session.userId = 1;
    WarehousePage maintenance(db, session);
    assignDepartment(maintenance, "SHLL");

    ProductionIssuePage page(db, session);
    auto *lines = page.findChild<StockLineTable *>();
    auto *table = lines->findChild<QTableWidget *>();
    QComboBox *types = nullptr;
    for (auto *combo : page.findChildren<QComboBox *>()) {
        if (combo->findData(QStringLiteral("SHLL")) >= 0) types = combo;
    }
    check(types, "Missing issue type selector");
    auto combo = [&](int column) { return qobject_cast<QComboBox *>(table->cellWidget(0, column)); };
    auto selectMaterial = [&](int id) {
        combo(0)->setCurrentIndex(combo(0)->findData(id));
    };
    auto startIssue = [&](const QString &type, int expectedWarehouse) {
        types->setCurrentIndex(types->findData(type));
        lines->clearLines();
        lines->addLine();
        selectMaterial(1);
        check(combo(1)->currentData().toInt() == expectedWarehouse, "Wrong default warehouse for " + type);
        check(combo(1)->findData(6) < 0 && combo(1)->findData(7) < 0, "Offered unusable inventory");
    };
    startIssue("SCLL", 2);
    startIssue("YFLL", 4);
    startIssue("QTLL", 1);
    startIssue("SHLL", 5);
    combo(1)->setCurrentIndex(combo(1)->findData(2));
    qobject_cast<QDoubleSpinBox *>(table->cellWidget(0, 7))->setValue(1);
    page.refreshReferenceData();
    const auto selected = lines->lines(&error);
    check(selected.size() == 1 && selected.first().warehouseId == 2 &&
          selected.first().locationId == 2 && selected.first().batchNo == "B",
          "Manual warehouse, location or batch lost: " + error);
    selectMaterial(2);
    check(combo(1)->currentData().toInt() == 3, "New material carried the previous warehouse");
    assignDepartment(maintenance, QStringLiteral(""));
    startIssue("SHLL", 3);
    assignDepartment(maintenance, "SCLL");
    startIssue("SCLL", 5);
    lines->setProductionUsageMode(true);
    check(lines->setProductionMaterials({{1, 1}}, &error), error);
    check(combo(1)->currentData().toInt() == 5, "BOM import did not use production warehouse");
    QTextStream(stdout) << "PASS department assignment, historical names, stock fallback, BOM and manual overrides\n";
}
