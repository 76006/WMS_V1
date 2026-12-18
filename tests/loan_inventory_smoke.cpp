#include "database/SchemaMigrator.h"
#include "ui/MainWindow.h"
#include "ui/pages/InventoryPage.h"
#include "ui/pages/LoanPage.h"

#include <QApplication>
#include <QComboBox>
#include <QDateTimeEdit>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSqlError>
#include <QSqlQuery>
#include <QTableView>
#include <QTimer>

namespace {
void check(bool ok, const QString &message)
{
    if (!ok) qFatal("%s", qPrintable(message));
}

QPushButton *button(QWidget &widget, const QString &caption)
{
    for (auto *b : widget.findChildren<QPushButton *>())
        if (b->text() == caption) return b;
    qFatal("Missing action: %s", qPrintable(caption));
}

void borrow(LoanPage &loans, int index, double quantity)
{
    QTimer::singleShot(0, [=] {
        auto *dialog = QApplication::activeModalWidget();
        auto *stock = dialog->findChild<QComboBox *>();
        check(stock && index < stock->count(), "Missing stock batch");
        stock->setCurrentIndex(index);
        dialog->findChild<QDoubleSpinBox *>()->setValue(quantity);
        auto *form = dialog->findChild<QFormLayout *>();
        for (int row = 0; row < form->rowCount(); ++row) {
            if (auto *edit = qobject_cast<QLineEdit *>(form->itemAt(row, QFormLayout::FieldRole)->widget()))
                edit->setText("UI test");
        }
        button(*dialog, "确认借出")->click();
    });
    button(loans, "登记借料")->click();
}
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QTimer errors;
    QObject::connect(&errors, &QTimer::timeout, [] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            qFatal("Unexpected dialog: %s", qPrintable(box->text()));
    });
    errors.start(50);
    auto db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QString error;
    check(db.open() && SchemaMigrator::migrate(db, &error), error);
    QSqlQuery query(db);
    for (const auto &sql : {
        "INSERT INTO materials(id,code,name,unit) VALUES(71,'M1','Part','pcs')",
        "INSERT INTO warehouses(id,code,name) VALUES(51,'W','Warehouse')",
        "INSERT INTO locations(id,warehouse_id,code) VALUES(61,51,'L')",
        "INSERT INTO stock_balances(material_id,warehouse_id,location_id,batch_no,quantity) "
        "VALUES(71,51,61,'A',10),(71,51,61,'B',4),(71,51,61,'C',0)"})
        check(query.exec(sql), query.lastError().text());
    Session session;
    session.userId = 1;
    session.roleCode = "ADMIN";
    session.displayName = "Test";
    MainWindow window(db, session, ":memory:");
    window.show();
    button(window, "借料管理")->click();
    auto *loans = window.findChild<LoanPage *>();
    borrow(*loans, 1, 3);
    borrow(*loans, 2, 4);
    auto *reminder = button(window, "借料到期待还（2）");
    check(reminder->isVisible(), "Expected due date reminder");
    reminder->click();
    auto *ledger = loans->findChild<QTableView *>();
    check(ledger->model()->rowCount() == 2, "Expected two due loans");
    auto *inventory = window.findChild<InventoryPage *>()->findChild<QTableView *>()->model();
    check(inventory->rowCount() == 2, "Fully lent batch must remain visible, empty batch must be hidden");
    const QStringList labels = {"在库可用","借出未还","库存合计"};
    const QList<QList<int>> values = {{7,0},{3,4},{10,4}};
    for (int n = 0; n < labels.size(); ++n) {
        int column = 0;
        while (column < inventory->columnCount() && inventory->headerData(column, Qt::Horizontal).toString() != labels[n]) ++column;
        check(column < inventory->columnCount(), labels[n]);
        for (int row = 0; row < 2; ++row)
            check(inventory->index(row,column).data().toInt() == values[n][row], labels[n]);
    }
    ledger->selectRow(0);
    QTimer::singleShot(0, [] {
        auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget());
        dialog->setIntValue(2);
        dialog->accept();
    });
    button(*loans, "续借")->click();
    check(ledger->model()->rowCount() == 1 && reminder->text().contains("1"), "Renewal must update the due list and reminder");
    ledger->selectRow(0);
    QTimer::singleShot(0, [] {
        auto *dialog = QApplication::activeModalWidget();
        button(*dialog, "确认全部归还")->click();
    });
    button(*loans, "登记归还")->click();
    check(ledger->model()->rowCount() == 0 && !reminder->isVisible(), "Return must clear final due reminder");
    check(query.exec("SELECT quantity,loaned_quantity,total_quantity FROM stock_with_loans WHERE batch_no='A'")
          && query.next() && query.value(0).toInt() == 10 && query.value(1).toInt() == 0
          && query.value(2).toInt() == 10, "Returned stock must be available again");
    return 0;
}
