#include "network/RemoteBackend.h"
#include "network/BusinessWire.h"
#include "services/InventoryService.h"

#include <QScopeGuard>
#include <QSqlError>
#include <QSqlQuery>

namespace {
const QString LoanOut = QStringLiteral("MATERIAL_LOAN_OUT");
const QString LoanReturn = QStringLiteral("MATERIAL_LOAN_RETURN");

bool loanError(QString *target, const QString &detail)
{
    if (target) *target = detail;
    return false;
}
}

bool InventoryService::isLoanType(const QString &type)
{
    const QString normalized = type.trimmed().toUpper();
    return normalized == LoanOut || normalized == LoanReturn;
}

bool InventoryService::beginLoanTransaction(QString *errorMessage)
{
    if (!beginImmediate(errorMessage)) return false;
    QSqlQuery access(m_database);
    access.prepare(QStringLiteral(
        "SELECT 1 FROM users u JOIN roles r ON r.id=u.role_id WHERE u.id=? AND u.is_active=1 "
        "AND (r.code='ADMIN' OR EXISTS(SELECT 1 FROM role_permissions p WHERE p.role_id=r.id "
        "AND p.permission_code='POST_INVENTORY' AND p.is_allowed=1))"));
    access.addBindValue(m_operatorId);
    if (access.exec() && access.next()) return true;
    rollback();
    return loanError(errorMessage, access.lastError().isValid() ? access.lastError().text()
                                    : QStringLiteral("当前用户没有借料操作权限。"));
}

// The caller holds the inventory write transaction, including the corresponding loan record.
bool InventoryService::recordLoanMovement(const StockMovementRequest &movement, qlonglong sourceLoanId,
                                          PostedDocument *posted, QString *errorMessage)
{
    const bool inbound = sourceLoanId > 0;
    const QString number = nextDocumentNumber(inbound ? QStringLiteral("JLGH") : QStringLiteral("JL"),
                                              movement.documentDate, errorMessage);
    if (number.isEmpty()) return false;
    const qlonglong id = createDocument(number, movement.documentType, inbound ? "IN" : "OUT",
        movement.documentDate, movement.handlerName, movement.purpose, movement.notes,
        inbound ? QVariant(sourceLoanId) : QVariant(), errorMessage);
    if (!id) return false;
    const qlonglong item = createItem(id, movement, 0, 0, errorMessage);
    double before = 0.0, after = 0.0;
    if (!item || !changeBalance(movement.materialId, movement.warehouseId, movement.locationId,
            movement.batchNo, inbound ? movement.quantity : -movement.quantity, &before, &after, errorMessage))
        return false;
    const qlonglong ledger = createLedger(id, item, movement.documentType, movement.materialId,
        movement.batchNo, inbound ? movement.quantity : 0, inbound ? 0 : movement.quantity,
        before, after, movement.warehouseId, movement.locationId, movement.notes, errorMessage);
    if (!ledger) return false;
    if (inbound) {
        // Restore precisely the original serial IDs, preserving their production batch and trace.
        QSqlQuery serials(m_database);
        serials.prepare(QStringLiteral(
            "SELECT x.serial_id FROM inventory_ledger_serials x JOIN inventory_ledger l ON l.id=x.ledger_id "
            "WHERE l.document_id=?"));
        serials.addBindValue(sourceLoanId);
        if (!serials.exec()) return loanError(errorMessage, serials.lastError().text());
        while (serials.next()) {
            const qlonglong serialId = serials.value(0).toLongLong();
            QSqlQuery restore(m_database);
            restore.prepare(QStringLiteral(
                "UPDATE serial_numbers SET status='IN_STOCK',warehouse_id=?,location_id=?,outbound_at=NULL,"
                "last_document_id=? WHERE id=? AND status='OUTBOUND' AND last_document_id=?"));
            restore.addBindValue(movement.warehouseId);
            restore.addBindValue(movement.locationId);
            restore.addBindValue(id);
            restore.addBindValue(serialId);
            restore.addBindValue(sourceLoanId);
            if (!restore.exec()) return loanError(errorMessage, restore.lastError().text());
            if (restore.numRowsAffected() != 1)
                return loanError(errorMessage, QStringLiteral("借出SN的当前状态与借料记录不一致。"));
            if (!linkLedgerSerial(ledger, serialId, errorMessage)) return false;
        }
        if (serials.lastError().isValid()) return loanError(errorMessage, serials.lastError().text());
    } else if (!attachSerialsToOutbound(movement, id, ledger, errorMessage)) {
        return false;
    }
    if (!finalizeDocument(id, errorMessage) ||
        !writeAudit(inbound ? "RETURN_LOAN" : "POST_LOAN", "business_document", id, number, errorMessage))
        return false;
    *posted = {id, number};
    return true;
}

bool InventoryService::postMaterialLoan(const MaterialLoanRequest &request, PostedDocument *postedDocument,
                                        QString *errorMessage)
{
    // RPC InventoryService.postMaterialLoan
    if (RemoteBackend::isRemote(m_database)) {
        QJsonObject arguments;
        arguments.insert("request",BusinessWire::Codec<MaterialLoanRequest>::put(request));
        const auto reply=RemoteBackend::rpc(m_database,"InventoryService.postMaterialLoan",arguments,errorMessage);
        if(reply.contains("error")) return {};
        if(postedDocument) *postedDocument=BusinessWire::Codec<PostedDocument>::get(reply.value("postedDocument"));
        return BusinessWire::Codec<bool>::get(reply.value("result"));
    }

    if (request.department.trimmed().isEmpty() || request.borrower.trimmed().isEmpty()
        || request.reason.trimmed().isEmpty() || request.submissionToken.trimmed().isEmpty()
        || !request.dueDate.isValid() || !request.documentDate.isValid() || request.dueDate < request.documentDate)
        return loanError(errorMessage, QStringLiteral("请填写借料部门、借料人、原因及有效的借料和预计归还日期。"));
    if (request.documentDate > QDate::currentDate())
        return loanError(errorMessage, QStringLiteral("借料日期不能晚于今天。"));
    if (!beginLoanTransaction(errorMessage)) return false;
    auto transaction = qScopeGuard([this] { rollback(); });
    StockMovementRequest movement;
    movement.documentType = LoanOut;
    movement.documentDate = request.documentDate;
    movement.handlerName = request.borrower.trimmed();
    movement.purpose = request.reason.trimmed();
    movement.notes = request.notes;
    movement.materialId = request.materialId;
    movement.quantity = request.quantity;
    movement.batchNo = request.batchNo.trimmed();
    movement.warehouseId = request.warehouseId;
    movement.locationId = request.locationId;
    movement.serialNumbers = request.serialNumbers;
    const auto rules = materialRules(movement.materialId, errorMessage);
    if (!rules.valid || !validateMovement(movement, rules, errorMessage)
        || !validateLocation(movement.warehouseId, movement.locationId, errorMessage)) return false;
    PostedDocument posted;
    if (!recordLoanMovement(movement, 0, &posted, errorMessage)
        || !setDocumentSubmissionToken(posted.documentId, request.submissionToken.trimmed(), errorMessage)) return false;
    QSqlQuery loan(m_database);
    loan.prepare(QStringLiteral(
        "INSERT INTO material_loans(id,department,borrower,reason,initial_due_date,due_date) VALUES(?,?,?,?,?,?)"));
    loan.addBindValue(posted.documentId);
    loan.addBindValue(request.department.trimmed());
    loan.addBindValue(movement.handlerName);
    loan.addBindValue(movement.purpose);
    loan.addBindValue(request.dueDate.toString(Qt::ISODate));
    loan.addBindValue(request.dueDate.toString(Qt::ISODate));
    if (!loan.exec()) return loanError(errorMessage, loan.lastError().text());
    if (!commit(errorMessage)) return false;
    transaction.dismiss();
    if (postedDocument) *postedDocument = posted;
    return true;
}

bool InventoryService::renewMaterialLoan(qlonglong loanId, int days, const QString &submissionToken,
                                         QString *errorMessage)
{
    // RPC InventoryService.renewMaterialLoan
    if (RemoteBackend::isRemote(m_database)) {
        QJsonObject arguments;
        arguments.insert("loanId",BusinessWire::Codec<qlonglong>::put(loanId));
        arguments.insert("days",BusinessWire::Codec<int>::put(days));
        arguments.insert("submissionToken",BusinessWire::Codec<QString>::put(submissionToken));
        const auto reply=RemoteBackend::rpc(m_database,"InventoryService.renewMaterialLoan",arguments,errorMessage);
        if(reply.contains("error")) return {};
        return BusinessWire::Codec<bool>::get(reply.value("result"));
    }

    if (loanId <= 0 || days <= 0 || submissionToken.trimmed().isEmpty())
        return loanError(errorMessage, QStringLiteral("请选择借料单并填写正整数续借天数。"));
    if (!beginLoanTransaction(errorMessage)) return false;
    auto transaction = qScopeGuard([this] { rollback(); });
    QSqlQuery loan(m_database);
    loan.prepare(QStringLiteral("SELECT due_date FROM material_loans WHERE id=? AND return_document_id IS NULL"));
    loan.addBindValue(loanId);
    if (!loan.exec()) return loanError(errorMessage, loan.lastError().text());
    if (!loan.next()) return loanError(errorMessage, QStringLiteral("该借料单不存在或已归还。"));
    const QDate previous = QDate::fromString(loan.value(0).toString(), Qt::ISODate);
    const QString next = previous.addDays(days).toString(Qt::ISODate);
    if (next.isEmpty()) return loanError(errorMessage, QStringLiteral("续借后的日期超出有效范围。"));
    QSqlQuery renewal(m_database);
    renewal.prepare(QStringLiteral(
        "INSERT INTO material_loan_renewals(loan_id,days,previous_due_date,new_due_date,created_at,operator_id,"
        "submission_token) VALUES(?,?,?,?,?,?,?)"));
    renewal.addBindValue(loanId);
    renewal.addBindValue(days);
    renewal.addBindValue(previous.toString(Qt::ISODate));
    renewal.addBindValue(next);
    renewal.addBindValue(QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
    renewal.addBindValue(m_operatorId);
    renewal.addBindValue(submissionToken.trimmed());
    if (!renewal.exec()) return loanError(errorMessage, QStringLiteral("续借记录保存失败：%1").arg(renewal.lastError().text()));
    QSqlQuery update(m_database);
    update.prepare(QStringLiteral("UPDATE material_loans SET due_date=? WHERE id=? AND return_document_id IS NULL"));
    update.addBindValue(next);
    update.addBindValue(loanId);
    if (!update.exec()) return loanError(errorMessage, update.lastError().text());
    if (!writeAudit("RENEW_LOAN", "business_document", loanId, QStringLiteral("续借 %1 天，预计 %2 归还").arg(days).arg(next),
                    errorMessage) || !commit(errorMessage)) return false;
    transaction.dismiss();
    return true;
}

bool InventoryService::returnMaterialLoan(qlonglong loanId, const QString &returner, const QDateTime &returnedAt,
                                          PostedDocument *postedDocument, QString *errorMessage)
{
    // RPC InventoryService.returnMaterialLoan
    if (RemoteBackend::isRemote(m_database)) {
        QJsonObject arguments;
        arguments.insert("loanId",BusinessWire::Codec<qlonglong>::put(loanId));
        arguments.insert("returner",BusinessWire::Codec<QString>::put(returner));
        arguments.insert("returnedAt",BusinessWire::Codec<QDateTime>::put(returnedAt));
        const auto reply=RemoteBackend::rpc(m_database,"InventoryService.returnMaterialLoan",arguments,errorMessage);
        if(reply.contains("error")) return {};
        if(postedDocument) *postedDocument=BusinessWire::Codec<PostedDocument>::get(reply.value("postedDocument"));
        return BusinessWire::Codec<bool>::get(reply.value("result"));
    }

    if (loanId <= 0 || !returnedAt.isValid() || returner.trimmed().isEmpty())
        return loanError(errorMessage, QStringLiteral("请选择借料单并填写归还人和归还时间。"));
    if (returnedAt > QDateTime::currentDateTime())
        return loanError(errorMessage, QStringLiteral("实际归还时间不能晚于当前时间。"));
    if (!beginLoanTransaction(errorMessage)) return false;
    auto transaction = qScopeGuard([this] { rollback(); });
    QSqlQuery loan(m_database);
    loan.prepare(QStringLiteral(
        "SELECT d.document_date,i.material_id,i.quantity,i.warehouse_id,i.location_id,i.batch_no "
        "FROM material_loans l JOIN business_documents d ON d.id=l.id JOIN business_document_items i ON i.document_id=d.id "
        "WHERE l.id=? AND l.return_document_id IS NULL"));
    loan.addBindValue(loanId);
    if (!loan.exec()) return loanError(errorMessage, loan.lastError().text());
    if (!loan.next()) return loanError(errorMessage, QStringLiteral("该借料单不存在或已归还。"));
    if (returnedAt.date() < QDate::fromString(loan.value(0).toString(), Qt::ISODate))
        return loanError(errorMessage, QStringLiteral("归还时间不能早于借料日期。"));
    StockMovementRequest movement;
    movement.documentType = LoanReturn;
    movement.documentDate = returnedAt.date();
    movement.handlerName = returner.trimmed();
    movement.materialId = loan.value(1).toLongLong();
    movement.quantity = loan.value(2).toDouble();
    movement.warehouseId = loan.value(3).toLongLong();
    movement.locationId = loan.value(4).toLongLong();
    movement.batchNo = loan.value(5).toString();
    PostedDocument posted;
    if (!recordLoanMovement(movement, loanId, &posted, errorMessage)) return false;
    QSqlQuery close(m_database);
    close.prepare(QStringLiteral("UPDATE material_loans SET return_document_id=?,returner=?,returned_at=? "
                                 "WHERE id=? AND return_document_id IS NULL"));
    close.addBindValue(posted.documentId);
    close.addBindValue(movement.handlerName);
    close.addBindValue(returnedAt.toString(Qt::ISODateWithMs));
    close.addBindValue(loanId);
    if (!close.exec()) return loanError(errorMessage, close.lastError().text());
    if (close.numRowsAffected() != 1) return loanError(errorMessage, QStringLiteral("借料记录已变更，请刷新。"));
    if (!commit(errorMessage)) return false;
    transaction.dismiss();
    if (postedDocument) *postedDocument = posted;
    return true;
}
