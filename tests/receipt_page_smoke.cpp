#include "database/SchemaMigrator.h"
#include "core/SystemProfile.h"
#include "network/RemoteBackend.h"
#include "services/InventoryService.h"
#include "services/OfficeTemplateService.h"
#include "ui/dialogs/BusinessDocumentEditDialog.h"
#include "ui/pages/FinishedGoodsInPage.h"
#include "ui/widgets/ComboBoxSearch.h"
#include "ui/widgets/ComboBoxSizing.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QCompleter>
#include <QDialog>
#include <QFile>
#include <QHeaderView>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScreen>
#include <QSqlError>
#include <QSqlQuery>
#include <QTableWidget>
#include <QTimer>
#include <QUuid>

static void check(bool ok, const QString &message)
{
    if (!ok) qFatal("%s", qPrintable(message));
}

static void checkReceiptEdit(QSqlDatabase db, const Session &session, const PostedDocument &posted,
                             const QString &businessType)
{
    const QString semiLabel = businessType + QStringLiteral(" - 半成品入库");
    auto typeSelector = [](BusinessDocumentEditDialog &editor) -> QComboBox * {
        for (auto *combo : editor.findChildren<QComboBox *>())
            if (combo->findData("CPRK") >= 0) return combo;
        return nullptr;
    };
    BusinessDocumentEditDialog editor(db, session, posted.documentId);
    auto *type = typeSelector(editor);
    check(type && type->currentText() == semiLabel,
          "A posted component must reopen with the semi-finished receipt option selected");
    type->setCurrentIndex(type->findData("CPRK"));
    type->setCurrentIndex(type->findText(semiLabel));
    int confirmations = 0;
    QTimer messages;
    QObject::connect(&messages, &QTimer::timeout, [&] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!box) return;
        if (box->icon() == QMessageBox::Question) {
            ++confirmations;
            box->button(QMessageBox::Yes)->click();
        } else {
            check(box->icon() == QMessageBox::Information, box->windowTitle() + " " + box->text());
            box->accept();
        }
    });
    messages.start(20);
    check(QMetaObject::invokeMethod(&editor, "saveDocument", Qt::DirectConnection) && editor.saved()
          && confirmations == 1, "The selected receipt type could not be saved");
    messages.stop();
    BusinessDocumentEditDialog reopened(db, session, posted.documentId);
    check(typeSelector(reopened) && typeSelector(reopened)->currentText() == semiLabel,
          "The saved receipt lost its semi-finished type");
    QSqlQuery form(db);
    form.prepare("SELECT d.document_type,d.document_no,f.form_kind,f.status,a.original_file_name "
                 "FROM business_documents d JOIN document_forms f ON f.document_id=d.id "
                 "JOIN attachments a ON a.id=f.attachment_id WHERE d.id=?");
    form.addBindValue(posted.documentId);
    check(form.exec() && form.next() && form.value(0).toString() == businessType
          && form.value(1).toString() == posted.documentNumber && form.value(2) == "semiFinishedInbound"
          && form.value(3) == "COMPLETED"
          && form.value(4).toString() == QStringLiteral("半成品入库单_") + posted.documentNumber + ".xlsx"
          && !form.next(), "The original receipt number, business type or semi-finished attachment was lost");
    OfficeTemplateDocument archive;
    archive.kind = OfficeFormKind::SemiFinishedInbound;
    archive.documentNumber = posted.documentNumber;
    check(archive.documentNumber.startsWith("FORMTEST") && QFile::remove(OfficeTemplateService::archiveFilePath(archive)),
          "Missing test receipt archive");
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    ComboBoxSizing::install(app);
    QFile styleFile(QStringLiteral(":/resources/styles.qss"));
    check(styleFile.open(QIODevice::ReadOnly), "Missing application stylesheet");
    app.setStyleSheet(QString::fromUtf8(styleFile.readAll()));
    Session session;
    session.userId = 1;
    session.roleCode = "ADMIN";
    if (app.arguments().contains("--lan")) {
        SystemProfile::setNetworkClientMode(true);
        SystemProfile::setServerProfile(qEnvironmentVariable("TEST_PRODUCT"));
        auto remote = RemoteBackend::connect(QUrl(qEnvironmentVariable("TEST_URL")), qgetenv("TEST_TOKEN"));
        const QString number = qEnvironmentVariable("TEST_NUMBER");
        QSqlQuery receipt(remote);
        receipt.prepare("SELECT id,document_type FROM business_documents WHERE document_no=?");
        receipt.addBindValue(number);
        check(number.startsWith("FORMTEST") && receipt.exec() && receipt.next(), "Missing LAN test receipt");
        const PostedDocument posted{receipt.value(0).toLongLong(), number};
        const QString type = receipt.value(1).toString();
        InventoryService inventory(remote, session.userId);
        PostedDocumentEdit revision;
        QString error;
        check(inventory.loadPostedDocument(posted.documentId, &revision, &error) && revision.lines.size() == 1, error);
        auto extra = revision.lines.first();
        extra.itemId = 0;
        extra.batchNo = "ADDED-LOT";
        extra.quantity = 1;
        revision.lines.append(extra);
        check(inventory.revisePostedDocument(revision, &error), error);
        checkReceiptEdit(remote, session, posted, type);
        QSqlQuery balance(remote);
        balance.prepare("SELECT SUM(b.quantity) FROM stock_balances b WHERE b.material_id=? AND b.batch_no=?");
        balance.addBindValue(extra.materialId);
        balance.addBindValue(extra.batchNo);
        check(balance.exec() && balance.next() && balance.value(0).toDouble() == 1.0,
              "Reopening and saving a receipt must preserve the added lot's quantity");
        return 0;
    }
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QString error;
    check(db.open() && SchemaMigrator::migrate(db, &error), error);
    auto sql = [&](const QString &statement) {
        QSqlQuery q(db);
        check(q.exec(statement), q.lastError().text());
    };
    sql("INSERT INTO warehouses(id,code,name) VALUES(30,'W','仓')");
    sql("INSERT INTO locations(id,warehouse_id,code) VALUES(31,30,'L')");
    sql("INSERT INTO materials(id,code,name,unit,category_id) SELECT 40,'MJ6','冰美肌 MJ6','台',id FROM material_categories WHERE code='FINISHED'");
    sql("INSERT INTO materials(id,code,name,unit,category_id) SELECT 41,'S1','冷却组件','个',id FROM material_categories WHERE code='SEMI'");
    sql("INSERT INTO materials(id,code,name,unit,category_id) SELECT 42,'S2','主控组件','个',id FROM material_categories WHERE code='SEMI'");
    sql("INSERT INTO materials(id,code,name,unit) VALUES(43,'R','原料','个')");
    sql(R"(INSERT INTO process_boms(product_material_id,payload) VALUES(40,'{"productCode":"MJ6","groups":[{"name":"冷却组件","items":[{"code":"R","quantity":1}]},{"name":"主控板组件","items":[{"code":"R","quantity":2}]},{"name":"冰美肌MJ6总装","items":[{"code":"R","quantity":1}]}]}'))");
    sql("INSERT INTO production_runs(id,batch_no,product_material_id,product_name,planned_quantity,created_by) VALUES(50,'A0126003',40,'冰美肌 MJ6',10,1),(51,'A0126004',40,'冰美肌 MJ6',8,1)");
    sql(QStringLiteral("UPDATE number_rules SET prefix='FORMTEST%1' WHERE document_type='CPRK'")
        .arg(QUuid::createUuid().toString(QUuid::Id128)));
    FinishedGoodsInPage page(db, session);
    QComboBox *runs = nullptr;
    for (auto *combo : page.findChildren<QComboBox *>()) {
        if (combo->findData(qlonglong(50)) >= 0) runs = combo;
    }
    check(runs, "Missing plan selector");
    runs->setCurrentIndex(runs->findData(qlonglong(50)));
    QComboBox *stages = nullptr;
    for (auto *combo : page.findChildren<QComboBox *>()) {
        if (combo->findText("冷却组件", Qt::MatchContains) >= 0 && combo->findData("process:1") >= 0) stages = combo;
    }
    check(stages && stages->count() == 3, "A run without a previous issue must offer the two process components and one finished product");
    stages->setCurrentIndex(stages->findData("process:1"));
    auto *lot = page.findChild<QLineEdit *>("receiptInventoryLot");
    page.resize(960, 740);
    page.show();
    app.processEvents();
    auto *submit = page.findChild<QPushButton *>("submitProductionReceipt");
    check(submit && submit->isEnabled(), "Missing receipt submission");
    const auto checkForm = [&](const QString &title) {
        check(submit->isEnabled(), "Receipt must be available for preview");
        QTimer::singleShot(0, [title] {
            auto *form = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            check(form && form->windowTitle() == QStringLiteral("在线填写") + title,
                  QStringLiteral("Wrong receipt preview, expected %1").arg(title));
            form->reject();
        });
        submit->click();
    };
    checkForm(QStringLiteral("半成品入库单"));
    stages->setCurrentIndex(stages->findData("process:2"));
    checkForm(QStringLiteral("半成品入库单"));
    stages->setCurrentIndex(stages->findData("0"));
    checkForm(QStringLiteral("成品入库单"));
    runs->setCurrentIndex(runs->findData(qlonglong(-41)));
    checkForm(QStringLiteral("半成品入库单"));
    runs->setCurrentIndex(runs->findData(qlonglong(-40)));
    checkForm(QStringLiteral("成品入库单"));
    runs->setCurrentIndex(runs->findData(qlonglong(50)));
    stages->setCurrentIndex(stages->findData("process:1"));
    for (auto *combo : page.findChildren<QComboBox *>()) {
        check(lot && combo->width() >= lot->width(),
              "Every receipt selector must use the full form field width");
    }
    {
        QTableWidget window(1, 1);
        window.verticalHeader()->hide();
        window.horizontalHeader()->hide();
        window.setColumnWidth(0, 100);
        auto *compact = new QComboBox;
        window.setCellWidget(0, 0, compact);
        ComboBoxSearch::enableContainsSearch(compact, {});
        compact->addItem("短名称");
        window.resize(110, 80);
        const QRect screen = compact->screen()->availableGeometry();
        window.move(screen.right() - window.width() - 6, screen.center().y());
        window.show();
        app.processEvents();
        const QString longName = QStringLiteral("冰美肌 MJ6 - TDSM0101-11 - 温控电源组件");
        for (int i = 0; i < 35; ++i) compact->addItem(QString::number(i));
        compact->addItem(longName);
        auto checkPopup = [&](QAbstractItemView *view) {
            app.processEvents();
            const int textWidth = view->fontMetrics().horizontalAdvance(longName);
            auto matches = view->model()->match(view->model()->index(0, 0), Qt::DisplayRole,
                                                longName, 1, Qt::MatchExactly);
            check(!matches.isEmpty(), "Missing long component name in the list");
            view->scrollTo(matches.first());
            check(view->isVisible() && view->viewport()->width() >= textWidth
                  && view->visualRect(matches.first()).width() >= textWidth,
                  "The full component name must fit in the open list, even in a narrow field");
            check(screen.contains(view->window()->geometry()),
                  "The expanded list must stay on the screen at the right edge");
        };
        compact->showPopup();
        checkPopup(compact->view());
        compact->hidePopup();
        auto *completer = compact->completer();
        completer->setCompletionPrefix("短名称");
        completer->complete();
        app.processEvents();
        completer->setCompletionPrefix("TDSM");
        completer->complete();
        checkPopup(completer->popup());
        completer->popup()->hide();
    }
    check(lot && lot->text() == "A0126003" && !lot->isReadOnly() && submit && submit->isEnabled(),
          "A matched component must default to the editable parent batch");
    auto *table = page.findChild<QTableWidget *>();
    check(table && table->columnCount() >= 7, "Component history needs separate plan, stage, material and stock lot columns");
    stages->setCurrentIndex(stages->findData("process:2"));
    check(submit->isEnabled(), "An unmapped process component must be available for its first receipt");
    lot->setText("CTRL-07");
    QTimer::singleShot(0, [] {
        auto *form = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        auto *rows = form ? form->findChild<QTableWidget *>() : nullptr;
        check(form && form->windowTitle() == QStringLiteral("在线填写半成品入库单"),
              "A component receipt must use the semi-finished inbound form");
        check(rows && rows->rowCount() == 1 && rows->item(0,3)->text() == "CTRL-07"
              && rows->item(0,4)->text() == "主控板组件" && rows->item(0,8)->text().contains("A0126003"),
              "First receipt must preview the correct new component, physical lot and plan");
        form->reject();
    });
    submit->click();
    auto countNew = [&] {
        QSqlQuery q(db);
        check(q.exec("SELECT COUNT(*) FROM materials WHERE name='主控板组件'") && q.next(), q.lastError().text());
        return q.value(0).toInt();
    };
    check(countNew() == 0, "Preview or cancel created an unused component material");
    ProductionTask task;
    check(ProductionTask::load(db, 50, 40, task, &error), error);
    StockDocumentRequest slip;
    slip.documentDate = QDate::currentDate();
    slip.productionRunId = 50;
    slip.productionStageKey = "process:2";
    slip.productionBomFingerprint = task.fingerprint();
    slip.submissionToken = "receipt-ui-test";
    StockMovementRequest part;
    part.warehouseId = 30;
    part.locationId = 31;
    part.batchNo = "CTRL-07";
    part.quantity = 3;
    slip.lines = {part};
    PostedDocument posted;
    check(InventoryService(db, 1).postFinishedGoodsInbound(slip, &posted, &error), error);
    checkReceiptEdit(db, session, posted, "CPRK");
    page.refreshReferenceData();
    check(countNew() == 1 && table->rowCount() == 1 && table->item(0,2)->text() == "A0126003"
          && table->item(0,3)->text() == "主控板组件" && table->item(0,4)->text().contains("主控板组件")
          && table->item(0,5)->text() == "CTRL-07" && table->item(0,6)->text().toDouble() == 3,
          "Posted lot lost its parent plan, component stage, material or quantity");
    runs->setCurrentIndex(runs->findData(qlonglong(51)));
    check(table->rowCount() == 0, "An unrelated plan displayed another run's receipts");
    stages->setCurrentIndex(stages->findData("process:2"));
    check(submit->isEnabled() && lot->text() == "A0126004",
          "Switching plans must use the current parent even when the stock material is shared");
    return 0;
}
