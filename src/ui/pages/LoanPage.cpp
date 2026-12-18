#include "ui/pages/LoanPage.h"
#include "services/InventoryService.h"
#include "ui/widgets/ComboBoxSearch.h"

#include <QComboBox>
#include <QDateTimeEdit>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlQueryModel>
#include <QTableView>
#include <QUuid>
#include <QVBoxLayout>
#include <utility>

namespace {
enum Filter { All, Outstanding, Due, Returned };
enum Column { Id, Number, Status, Code, Name, Spec, Unit, Quantity, Department, Borrower,
              LoanDate, DueDate, Returner, ReturnedAt, Reason, Notes, Warehouse, Location, Batch, RenewalDays };

QDateEdit *dateField(QDate date, QWidget *parent)
{
    auto *edit = new QDateEdit(date, parent);
    edit->setCalendarPopup(true);
    edit->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
    return edit;
}

QDialogButtonBox *formButtons(QDialog *dialog, const QString &action)
{
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(action);
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    return buttons;
}
}

LoanPage::LoanPage(QSqlDatabase database, Session session, QWidget *parent)
    : QWidget(parent), m_database(std::move(database)), m_session(std::move(session))
{
    setObjectName(QStringLiteral("pageRoot"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(20, 20, 20, 20);
    auto *toolbar = new QHBoxLayout;
    auto *create = new QPushButton(QStringLiteral("登记借料"), this);
    create->setProperty("primary", true);
    create->setEnabled(m_session.canManageWarehouse());
    m_renew = new QPushButton(QStringLiteral("续借"), this);
    m_return = new QPushButton(QStringLiteral("登记归还"), this);
    m_search = new QLineEdit(this);
    m_search->setClearButtonEnabled(true);
    m_search->setPlaceholderText(QStringLiteral("单号、料号、名称、借料部门或借料人"));
    m_filter = new QComboBox(this);
    m_filter->addItems({QStringLiteral("全部记录"), QStringLiteral("借出未还"),
                        QStringLiteral("到期待还"), QStringLiteral("已归还")});
    auto *search = new QPushButton(QStringLiteral("查询"), this);
    toolbar->addWidget(m_search, 1);
    toolbar->addWidget(m_filter);
    toolbar->addWidget(search);
    toolbar->addSpacing(16);
    toolbar->addWidget(create);
    toolbar->addWidget(m_renew);
    toolbar->addWidget(m_return);
    layout->addLayout(toolbar);
    m_message = new QLabel(this);
    layout->addWidget(m_message);
    m_model = new QSqlQueryModel(this);
    m_table = new QTableView(this);
    m_table->setModel(m_model);
    m_table->setAlternatingRowColors(true);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->verticalHeader()->hide();
    layout->addWidget(m_table, 1);
    connect(search, &QPushButton::clicked, this, &LoanPage::refresh);
    connect(m_search, &QLineEdit::returnPressed, this, &LoanPage::refresh);
    connect(m_filter, &QComboBox::currentIndexChanged, this, &LoanPage::refresh);
    connect(create, &QPushButton::clicked, this, &LoanPage::createLoan);
    connect(m_renew, &QPushButton::clicked, this, &LoanPage::renewLoan);
    connect(m_return, &QPushButton::clicked, this, &LoanPage::returnLoan);
    connect(m_table->selectionModel(), &QItemSelectionModel::selectionChanged, this, &LoanPage::updateActions);
    updateActions();
}

void LoanPage::refresh()
{
    const auto today = QDate::currentDate().toString(Qt::ISODate);
    QString sql = QStringLiteral(
        "SELECT ml.id,d.document_no,CASE WHEN ml.return_document_id IS NOT NULL THEN '已归还' "
        "WHEN ml.due_date<=? THEN '到期待还' ELSE '借出未还' END,m.code,m.name,m.specification,"
        "m.unit,i.quantity,ml.department,ml.borrower,d.document_date,ml.due_date,ml.returner,"
        "ml.returned_at,ml.reason,d.notes,w.name,l.code,i.batch_no,"
        "(SELECT COALESCE(SUM(r.days),0) FROM material_loan_renewals r WHERE r.loan_id=ml.id) "
        "FROM material_loans ml JOIN business_documents d ON d.id=ml.id "
        "JOIN business_document_items i ON i.document_id=d.id JOIN materials m ON m.id=i.material_id "
        "LEFT JOIN warehouses w ON w.id=i.warehouse_id LEFT JOIN locations l ON l.id=i.location_id "
        "WHERE (m.code LIKE ? OR m.name LIKE ? OR d.document_no LIKE ? OR ml.department LIKE ? OR ml.borrower LIKE ?) ");
    const int filter = m_filter->currentIndex();
    if (filter == Outstanding || filter == Due) sql += "AND ml.return_document_id IS NULL ";
    if (filter == Due) sql += "AND ml.due_date<=? ";
    if (filter == Returned) sql += "AND ml.return_document_id IS NOT NULL ";
    QSqlQuery query(m_database);
    query.prepare(sql + "ORDER BY ml.id DESC");
    query.addBindValue(today);
    const auto keyword = '%' + m_search->text().trimmed() + '%';
    for (int i = 0; i < 5; ++i) query.addBindValue(keyword);
    if (filter == Due) query.addBindValue(today);
    query.exec();
    m_model->setQuery(std::move(query));
    const QStringList headers = {"ID","借料单号","状态","料号","名称","规格","单位","数量","借料部门",
        "借料人","借料日期","预计归还日期","归还人","归还时间","借料原因","备注","仓库","库位","库存批次","累计续借天数"};
    for (int i = 0; i < headers.size(); ++i) m_model->setHeaderData(i, Qt::Horizontal, headers[i]);
    m_table->hideColumn(Id);
    m_table->resizeColumnsToContents();
    const auto error = m_model->lastError();
    m_message->setText(error.isValid() ? QStringLiteral("读取借料记录失败：%1").arg(error.text())
                                       : QStringLiteral("没有符合条件的借料记录"));
    m_message->setVisible(error.isValid() || m_model->rowCount() == 0);
    updateActions();
}

void LoanPage::showDueLoans()
{
    m_search->clear();
    m_filter->setCurrentIndex(Due);
    refresh();
}

QModelIndex LoanPage::selectedLoan() const
{
    const auto rows = m_table->selectionModel()->selectedRows(Id);
    return rows.isEmpty() ? QModelIndex() : rows.first();
}

void LoanPage::updateActions()
{
    const auto row = selectedLoan();
    const bool available = m_session.canManageWarehouse() && row.isValid()
        && row.siblingAtColumn(ReturnedAt).data().toString().isEmpty();
    m_renew->setEnabled(available);
    m_return->setEnabled(available);
}

void LoanPage::createLoan()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("登记借料"));
    dialog.setMinimumWidth(650);
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    layout->addLayout(form);
    auto *stock = new QComboBox(&dialog);
    stock->setMinimumContentsLength(42);
    stock->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    stock->addItem(QStringLiteral("请选择库存批次"));
    struct Balance { StockMovementRequest line; double available; bool serial; };
    QList<Balance> balances;
    QSqlQuery query(m_database);
    if (!query.exec(QStringLiteral(
        "SELECT s.material_id,s.warehouse_id,s.location_id,s.batch_no,s.quantity,m.require_serial,"
        "m.code,m.name,m.specification,m.unit,w.name,l.code FROM stock_balances s "
        "JOIN materials m ON m.id=s.material_id JOIN warehouses w ON w.id=s.warehouse_id "
        "JOIN locations l ON l.id=s.location_id WHERE s.quantity>0 AND m.is_active=1 AND w.is_active=1 "
        "AND l.is_active=1 ORDER BY m.code,w.code,l.code,s.batch_no"))) {
        QMessageBox::warning(this, QStringLiteral("读取库存失败"), query.lastError().text());
        return;
    }
    while (query.next()) {
        StockMovementRequest line;
        line.materialId = query.value(0).toLongLong();
        line.warehouseId = query.value(1).toLongLong();
        line.locationId = query.value(2).toLongLong();
        line.batchNo = query.value(3).toString();
        balances.append({line, query.value(4).toDouble(), query.value(5).toBool()});
        stock->addItem(QStringLiteral("%1 %2 %3 · %4 / %5 · %6 · 可用 %7 %8")
            .arg(query.value(6).toString(), query.value(7).toString(), query.value(8).toString(),
                 query.value(10).toString(), query.value(11).toString(), line.batchNo,
                 query.value(4).toString(), query.value(9).toString()));
    }
    ComboBoxSearch::enableContainsSearch(stock, QStringLiteral("输入料号、名称或批次"));
    auto *quantity = new QDoubleSpinBox(&dialog);
    quantity->setDecimals(6);
    quantity->setRange(0, 0);
    auto *serials = new QListWidget(&dialog);
    serials->setMaximumHeight(120);
    serials->setSelectionMode(QAbstractItemView::MultiSelection);
    auto *department = new QLineEdit(&dialog);
    auto *borrower = new QLineEdit(&dialog);
    auto *loanDate = dateField(QDate::currentDate(), &dialog);
    loanDate->setMaximumDate(QDate::currentDate());
    auto *dueDate = dateField(QDate::currentDate(), &dialog);
    dueDate->setMinimumDate(loanDate->date());
    connect(loanDate, &QDateEdit::dateChanged, dueDate, &QDateEdit::setMinimumDate);
    auto *reason = new QLineEdit(&dialog);
    auto *notes = new QLineEdit(&dialog);
    form->addRow(QStringLiteral("物料及库存批次 *"), stock);
    form->addRow(QStringLiteral("借料数量 *"), quantity);
    form->addRow(QStringLiteral("借出 SN *"), serials);
    form->setRowVisible(serials, false);
    form->addRow(QStringLiteral("借料部门 *"), department);
    form->addRow(QStringLiteral("借料人 *"), borrower);
    form->addRow(QStringLiteral("借料日期 *"), loanDate);
    form->addRow(QStringLiteral("预计归还日期 *"), dueDate);
    form->addRow(QStringLiteral("借料原因 *"), reason);
    form->addRow(QStringLiteral("备注"), notes);
    connect(stock, &QComboBox::currentIndexChanged, &dialog, [&](int index) {
        serials->clear();
        const bool selected = index > 0 && index <= balances.size();
        const bool useSerial = selected && balances[index - 1].serial;
        form->setRowVisible(serials, useSerial);
        quantity->setEnabled(!useSerial);
        quantity->setMaximum(selected ? balances[index - 1].available : 0);
        quantity->setValue(useSerial || !selected ? 0 : qMin(1.0, quantity->maximum()));
        if (!useSerial) return;
        const auto &line = balances[index - 1].line;
        QSqlQuery sns(m_database);
        sns.prepare(QStringLiteral("SELECT serial_no FROM serial_numbers WHERE material_id=? AND warehouse_id=? "
                                   "AND location_id=? AND batch_no=? AND status='IN_STOCK' ORDER BY serial_no"));
        sns.addBindValue(line.materialId);
        sns.addBindValue(line.warehouseId);
        sns.addBindValue(line.locationId);
        sns.addBindValue(line.batchNo);
        if (!sns.exec()) QMessageBox::warning(&dialog, QStringLiteral("读取 SN 失败"), sns.lastError().text());
        while (sns.next()) serials->addItem(sns.value(0).toString());
    });
    connect(serials, &QListWidget::itemSelectionChanged, quantity, [=] {
        quantity->setValue(serials->selectedItems().size());
    });
    auto *buttons = formButtons(&dialog, QStringLiteral("确认借出"));
    layout->addWidget(buttons);
    const QString token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        const int index = stock->currentIndex();
        if (index <= 0 || index > balances.size() || stock->currentText() != stock->itemText(index)) {
            QMessageBox::warning(&dialog, QStringLiteral("请选择物料"), QStringLiteral("请从列表中选择要借出的库存批次。"));
            return;
        }
        MaterialLoanRequest request;
        static_cast<StockMovementRequest &>(request) = balances[index - 1].line;
        request.quantity = quantity->value();
        for (auto *item : serials->selectedItems()) request.serialNumbers.append(item->text());
        request.documentDate = loanDate->date();
        request.dueDate = dueDate->date();
        request.department = department->text().trimmed();
        request.borrower = borrower->text().trimmed();
        request.reason = reason->text().trimmed();
        request.notes = notes->text().trimmed();
        request.submissionToken = token;
        PostedDocument posted;
        QString error;
        if (!InventoryService(m_database, m_session.userId).postMaterialLoan(request, &posted, &error)) {
            QMessageBox::warning(&dialog, QStringLiteral("借出失败"), error);
            return;
        }
        dialog.accept();
    });
    if (dialog.exec() == QDialog::Accepted) {
        m_search->clear();
        m_filter->setCurrentIndex(All);
        refresh();
        emit stockChanged();
    }
}

void LoanPage::renewLoan()
{
    const auto row = selectedLoan();
    if (!row.isValid() || !m_renew->isEnabled()) return;
    const auto loanId = row.data().toLongLong();
    bool ok;
    const int days = QInputDialog::getInt(this, QStringLiteral("续借"),
        QStringLiteral("借料单 %1\n从当前预计归还日 %2 起延长的天数")
            .arg(row.siblingAtColumn(Number).data().toString(), row.siblingAtColumn(DueDate).data().toString()),
        1, 1, 36500, 1, &ok);
    if (!ok) return;
    QString error;
    if (!InventoryService(m_database, m_session.userId).renewMaterialLoan(
            loanId, days, QUuid::createUuid().toString(QUuid::WithoutBraces), &error)) {
        QMessageBox::warning(this, QStringLiteral("续借失败"), error);
        return;
    }
    refresh();
    emit stockChanged();
}

void LoanPage::returnLoan()
{
    const auto row = selectedLoan();
    if (!row.isValid() || !m_return->isEnabled()) return;
    const auto loanId = row.data().toLongLong();
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("登记归还"));
    auto *layout = new QFormLayout(&dialog);
    auto *summary = new QLabel(QStringLiteral("%1 · %2 · %3 %4").arg(row.siblingAtColumn(Number).data().toString(),
        row.siblingAtColumn(Name).data().toString(), row.siblingAtColumn(Quantity).data().toString(),
        row.siblingAtColumn(Unit).data().toString()), &dialog);
    auto *returner = new QLineEdit(row.siblingAtColumn(Borrower).data().toString(), &dialog);
    auto *returnedAt = new QDateTimeEdit(QDateTime::currentDateTime(), &dialog);
    returnedAt->setCalendarPopup(true);
    returnedAt->setDisplayFormat(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    returnedAt->setMaximumDateTime(QDateTime::currentDateTime());
    returnedAt->setMinimumDate(QDate::fromString(row.siblingAtColumn(LoanDate).data().toString(), Qt::ISODate));
    layout->addRow(summary);
    layout->addRow(QStringLiteral("归还人 *"), returner);
    layout->addRow(QStringLiteral("归还时间 *"), returnedAt);
    auto *buttons = formButtons(&dialog, QStringLiteral("确认全部归还"));
    layout->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        QString error;
        PostedDocument posted;
        if (!InventoryService(m_database, m_session.userId).returnMaterialLoan(
                loanId, returner->text().trimmed(), returnedAt->dateTime(), &posted, &error)) {
            QMessageBox::warning(&dialog, QStringLiteral("归还失败"), error);
            return;
        }
        dialog.accept();
    });
    if (dialog.exec() == QDialog::Accepted) {
        refresh();
        emit stockChanged();
    }
}
