#include "network/RemoteBackend.h"
#include "network/BusinessWire.h"
#include "services/InventoryService.h"
#include "services/OpeningInventoryHistory.h"
#include "services/InspectionStatus.h"

#include "core/SystemProfile.h"

#include <QCryptographicHash>
#include <QDate>
#include <QDateTime>
#include <QMap>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QVariant>

#include <cmath>
#include <utility>

namespace {
constexpr double DocumentQuantityTolerance = 0.0000001;
constexpr qint64 MaximumInspectionAttachmentBytes = 50LL * 1024LL * 1024LL;

void setDocumentError(QString *target, const QString &message)
{
    if (target) *target = message;
}

QString normalizedText(const QString &value)
{
    const QString trimmed = value.trimmed();
    return trimmed.isNull() ? QString::fromLatin1("", 0) : trimmed;
}

QString lineError(int lineNumber, const QString &message)
{
    return QStringLiteral("第 %1 行：%2").arg(lineNumber).arg(message);
}

bool isValidInspectionNumber(const QString &number, const QDate &date)
{
    const QString prefix = QStringLiteral("%1-%2-")
                               .arg(SystemProfile::inspectionNumberStem(),
                                    date.toString(QStringLiteral("yyyyMMdd")));
    if (!number.startsWith(prefix) || number.size() != prefix.size() + 3) return false;
    bool ok = false;
    const int sequence = number.right(3).toInt(&ok);
    return ok && sequence >= 1 && sequence <= 999
        && number.right(3) == QStringLiteral("%1").arg(sequence, 3, 10, QLatin1Char('0'));
}

struct InspectionNoticeSnapshot
{
    QString inspectionNumber;
    QDate inspectionDate;
    QString inspectorName;
    QString conclusion;
    qlonglong attachmentId = 0;
};

QString inspectionLineKey(qlonglong materialId, const QString &batchNumber)
{
    return QStringLiteral("%1\x1f%2")
        .arg(materialId)
        .arg(batchNumber.trimmed().toUpper());
}

bool loadAndValidateInspectionNotice(QSqlDatabase database,
                                     qlonglong noticeId,
                                     const QList<StockMovementRequest> &requestLines,
                                     InspectionNoticeSnapshot *snapshot,
                                     QString *errorMessage)
{
    QSqlQuery notice(database);
    notice.prepare(QStringLiteral(
        "SELECT inspection_no,status,inspection_date,inspector_name,inspection_result,"
        "conclusion,inspection_attachment_id,linked_document_id "
        "FROM inspection_notices WHERE id=?"));
    notice.addBindValue(noticeId);
    if (!notice.exec() || !notice.next()) {
        setDocumentError(errorMessage, QStringLiteral("选择的送检通知不存在或读取失败：%1")
                                           .arg(notice.lastError().text()));
        return false;
    }
    if (notice.value(1).toString() == QStringLiteral("CANCELLED")) {
        setDocumentError(errorMessage, QStringLiteral("选择的送检通知已经取消。"));
        return false;
    }
    const qlonglong attachmentId = notice.value(6).toLongLong();
    QSqlQuery attachment(database);
    attachment.prepare(QStringLiteral(
        "SELECT 1 FROM attachments a WHERE a.id=? AND a.is_deleted=0 AND a.file_size>0 AND ("
        "(a.business_type='inspection_notice' AND a.business_id=?) OR "
        "(a.business_type='inspection_result' AND EXISTS("
        "SELECT 1 FROM inspection_results r WHERE r.id=a.business_id AND r.notice_id=?)))"));
    attachment.addBindValue(attachmentId);
    attachment.addBindValue(noticeId);
    attachment.addBindValue(noticeId);
    if (attachmentId <= 0 || !attachment.exec() || !attachment.next()) {
        setDocumentError(errorMessage, QStringLiteral("选择的合格送检通知缺少有效检验附件。"));
        return false;
    }

    QMap<QString, double> noticeQuantities;
    QSqlQuery items(database);
    items.prepare(QStringLiteral(
        "SELECT material_id,batch_no,qualified_quantity-inbound_quantity "
        "FROM inspection_notice_items "
        "WHERE notice_id=? ORDER BY line_number"));
    items.addBindValue(noticeId);
    if (!items.exec()) {
        setDocumentError(errorMessage, QStringLiteral("读取送检通知明细失败：%1")
                                           .arg(items.lastError().text()));
        return false;
    }
    while (items.next()) {
        const double availableQuantity = items.value(2).toDouble();
        if (availableQuantity <= DocumentQuantityTolerance) continue;
        const QString key = inspectionLineKey(items.value(0).toLongLong(),
                                              items.value(1).toString());
        noticeQuantities[key] += availableQuantity;
    }
    if (noticeQuantities.isEmpty()) {
        setDocumentError(errorMessage, QStringLiteral("选择的送检通知没有尚未入库的合格数量。"));
        return false;
    }
    QMap<QString, double> inboundQuantities;
    QMap<QString, double> inboundReconciledQuantities;
    for (const StockMovementRequest &line : requestLines) {
        if (line.materialId <= 0 || !std::isfinite(line.quantity)
            || line.quantity <= DocumentQuantityTolerance) {
            setDocumentError(errorMessage, QStringLiteral("入库明细包含无效物料或数量。"));
            return false;
        }
        const QString key = inspectionLineKey(line.materialId, line.batchNo);
        inboundQuantities[key] += line.quantity;
        // 供应商赠送品进入实物库存，但不参与采购对账。送检通知既可能按实际到货量
        // 填写，也可能按采购对账量填写，因此两种数量都允许与送检明细匹配。
        inboundReconciledQuantities[key] += line.quantity - qMax(0.0, line.giftQuantity);
    }
    if (noticeQuantities.size() != inboundQuantities.size()) {
        setDocumentError(errorMessage, QStringLiteral("入库物料或批号与所选送检通知不一致。"));
        return false;
    }
    for (auto it = noticeQuantities.cbegin(); it != noticeQuantities.cend(); ++it) {
        const auto inbound = inboundQuantities.constFind(it.key());
        const auto reconciled = inboundReconciledQuantities.constFind(it.key());
        const bool matchesPhysical = inbound != inboundQuantities.cend()
            && std::abs(inbound.value() - it.value()) <= DocumentQuantityTolerance;
        const bool matchesReconciled = reconciled != inboundReconciledQuantities.cend()
            && std::abs(reconciled.value() - it.value()) <= DocumentQuantityTolerance;
        if (!matchesPhysical && !matchesReconciled) {
            setDocumentError(
                errorMessage,
                QStringLiteral("入库物料、批号或数量与所选送检通知不一致；存在赠送品时，"
                               "送检数量应等于实际入库数量或扣除赠送后的对账数量。"));
            return false;
        }
    }
    if (snapshot) {
        snapshot->inspectionNumber = notice.value(0).toString();
        snapshot->inspectionDate = QDate::fromString(notice.value(2).toString(), Qt::ISODate);
        snapshot->inspectorName = notice.value(3).toString();
        snapshot->conclusion = notice.value(5).toString();
        snapshot->attachmentId = attachmentId;
    }
    return true;
}
}

bool InventoryService::setDocumentSubmissionToken(qlonglong documentId,
                                                   const QString &submissionToken,
                                                   QString *errorMessage)
{
    const QString token = submissionToken.trimmed();
    if (documentId <= 0 || token.isEmpty()) {
        setDocumentError(errorMessage, QStringLiteral("单据提交标识无效。"));
        return false;
    }
    QSqlQuery duplicate(m_database);
    duplicate.prepare(QStringLiteral("SELECT 1 FROM business_documents WHERE submission_token=?"));
    duplicate.addBindValue(token);
    if (!duplicate.exec()) {
        setDocumentError(errorMessage, duplicate.lastError().text());
        return false;
    }
    if (duplicate.next()) {
        setDocumentError(errorMessage, QStringLiteral("该单据已经提交，请勿重复操作。"));
        return false;
    }
    QSqlQuery update(m_database);
    update.prepare(QStringLiteral("UPDATE business_documents SET submission_token=? WHERE id=?"));
    update.addBindValue(token);
    update.addBindValue(documentId);
    if (!update.exec() || update.numRowsAffected() != 1) {
        const QString detail = update.lastError().text();
        setDocumentError(errorMessage,
                         detail.contains(QStringLiteral("UNIQUE"), Qt::CaseInsensitive)
                             ? QStringLiteral("该单据已经提交，请勿重复操作。")
                             : QStringLiteral("保存提交标识失败：%1").arg(detail));
        return false;
    }
    return true;
}

bool InventoryService::savePurchaseSupplier(qlonglong itemId, qlonglong materialId,
                                            const QString &supplier, QString *errorMessage)
{
    QSqlQuery original(m_database);
    original.prepare(QStringLiteral("INSERT INTO material_supplier_defaults(material_id,original_brand) "
        "SELECT id,brand FROM materials WHERE id=? ON CONFLICT(material_id) DO NOTHING"));
    original.addBindValue(materialId);
    if (!original.exec()) { setDocumentError(errorMessage, original.lastError().text()); return false; }
    QSqlQuery row(m_database);
    row.prepare(QStringLiteral("INSERT INTO purchase_item_suppliers(document_item_id,supplier) VALUES(?,?) "
        "ON CONFLICT(document_item_id) DO UPDATE SET supplier=excluded.supplier"));
    row.addBindValue(itemId); row.addBindValue(normalizedText(supplier));
    if (!row.exec()) { setDocumentError(errorMessage, row.lastError().text()); return false; }
    return true;
}

bool InventoryService::refreshPurchaseSuppliers(QString *errorMessage)
{
    // Business date defines the latest receipt. Editing/backdating an older document
    // must not replace the supplier of a newer batch. Each receipt keeps its own snapshot.
    QSqlQuery materials(m_database);
    if (!materials.exec(QStringLiteral(
        "UPDATE materials SET brand=COALESCE((SELECT s.supplier FROM purchase_item_suppliers s "
        "JOIN business_document_items i ON i.id=s.document_item_id JOIN business_documents d ON d.id=i.document_id "
        "WHERE i.material_id=materials.id AND d.document_type='CGRK' "
        "AND d.status IN ('POSTED','PARTIALLY_REVERSED') AND i.quantity-i.reversed_quantity>0.0000001 "
        "AND s.supplier<>'' ORDER BY d.document_date DESC,d.id DESC,i.id DESC LIMIT 1),"
        "(SELECT original_brand FROM material_supplier_defaults b WHERE b.material_id=materials.id)) "
        "WHERE EXISTS(SELECT 1 FROM material_supplier_defaults b WHERE b.material_id=materials.id)"))) {
        setDocumentError(errorMessage, materials.lastError().text()); return false;
    }
    QSqlQuery batches(m_database);
    if (!batches.exec(QStringLiteral(
        "UPDATE batches SET supplier=COALESCE((SELECT s.supplier FROM purchase_item_suppliers s "
        "JOIN business_document_items i ON i.id=s.document_item_id JOIN business_documents d ON d.id=i.document_id "
        "WHERE i.material_id=batches.material_id AND i.batch_no=batches.batch_no AND d.document_type='CGRK' "
        "AND d.status IN ('POSTED','PARTIALLY_REVERSED') AND i.quantity-i.reversed_quantity>0.0000001 "
        "AND s.supplier<>'' ORDER BY d.document_date DESC,d.id DESC,i.id DESC LIMIT 1),'') "
        "WHERE EXISTS(SELECT 1 FROM purchase_item_suppliers s JOIN business_document_items i ON i.id=s.document_item_id "
        "WHERE i.material_id=batches.material_id AND i.batch_no=batches.batch_no)"))) {
        setDocumentError(errorMessage, batches.lastError().text()); return false;
    }
    return true;
}

bool InventoryService::postStockDocument(const StockDocumentRequest &request,
                                         bool inbound,
                                         PostedDocument *postedDocument,
                                         QString *errorMessage)
{
    // RPC InventoryService.postStockDocument
    if (RemoteBackend::isRemote(m_database)) {
        QJsonObject arguments;
        arguments.insert("request",BusinessWire::Codec<StockDocumentRequest>::put(request));
        arguments.insert("inbound",BusinessWire::Codec<bool>::put(inbound));
        const auto reply=RemoteBackend::rpc(m_database,"InventoryService.postStockDocument",arguments,errorMessage);
        if(reply.contains("error")) return {};
        if(postedDocument) *postedDocument=BusinessWire::Codec<PostedDocument>::get(reply.value("postedDocument"));
        return BusinessWire::Codec<bool>::get(reply.value("result"));
    }

    if (!m_database.isOpen() || m_operatorId <= 0 || !request.documentDate.isValid()
        || request.documentType.trimmed().isEmpty() || request.lines.isEmpty()
        || request.submissionToken.trimmed().isEmpty()) {
        setDocumentError(errorMessage, QStringLiteral("出入库单头、明细或当前用户无效。"));
        return false;
    }
    const QString type = request.documentType.trimmed().toUpper();
    if (isLoanType(type)) {
        setDocumentError(errorMessage, QStringLiteral("借料和归还请在借料管理中办理。"));
        return false;
    }
    if ((!inbound && request.inspectionNoticeId > 0)
        || (request.inspectionNoticeId > 0 && request.inspection.required)) {
        setDocumentError(errorMessage,
                         request.inspectionNoticeId > 0 && request.inspection.required
                             ? QStringLiteral("不能同时使用独立送检通知和旧版内嵌送检资料。")
                             : QStringLiteral("只有入库单可以关联送检通知。"));
        return false;
    }
    if (inbound && request.inspectionNoticeId <= 0 && request.inspection.required) {
        if (request.inspection.inspectionNumber.trimmed().isEmpty()
            || !request.inspection.inspectionDate.isValid()
            || request.inspection.inspectorName.trimmed().isEmpty()) {
            setDocumentError(errorMessage, QStringLiteral("送检单号、送检日期和检验员不能为空。"));
            return false;
        }
        if (!isValidInspectionNumber(request.inspection.inspectionNumber.trimmed(),
                                     request.inspection.inspectionDate)) {
            setDocumentError(errorMessage,
                             QStringLiteral("送检单号必须符合 %1-年月日-三位流水号，并与送检日期一致。")
                                 .arg(SystemProfile::inspectionNumberStem()));
            return false;
        }
        if (request.inspection.result.trimmed().toUpper() != QStringLiteral("QUALIFIED")) {
            setDocumentError(errorMessage, QStringLiteral("只有检验结果为合格的送检单才能入库。"));
            return false;
        }
        if (request.inspection.attachmentFileName.trimmed().isEmpty()
            || request.inspection.attachmentData.isEmpty()) {
            setDocumentError(errorMessage, QStringLiteral("检验合格后必须上传检验附件才能入库。"));
            return false;
        }
        if (request.inspection.attachmentData.size() > MaximumInspectionAttachmentBytes) {
            setDocumentError(errorMessage, QStringLiteral("送检附件不能超过50 MB。"));
            return false;
        }
    }
    if (!beginImmediate(errorMessage)) return false;

    if (!request.productionStageKey.isEmpty() && (!inbound || type != QStringLiteral("CPRK") || request.productionRunId <= 0)) {
        setDocumentError(errorMessage, QStringLiteral("分阶段领料请使用生产领料，完工入库必须关联生产任务。"));
        rollback(); return false;
    }
    const bool issue = QStringList{
        QStringLiteral("SCLL"), QStringLiteral("SHLL"),
        QStringLiteral("YFLL"), QStringLiteral("QTLL")}.contains(type);
    const QString numberRuleType = issue ? QStringLiteral("SCLL") : type;
    const QString number = nextDocumentNumber(numberRuleType, request.documentDate, errorMessage);
    const qlonglong documentId = number.isEmpty()
        ? 0
        : createDocument(number, type, inbound ? QStringLiteral("IN") : QStringLiteral("OUT"),
                         request.documentDate, request.handlerName, request.purpose,
                         request.notes, QVariant(), errorMessage);
    qlonglong receiptMaterialId = 0;
    if (documentId <= 0
        || !(inbound && type == QStringLiteral("CPRK") && request.productionRunId > 0
            ? setDocumentProductionContext(documentId, request.productionRunId, request.submissionToken, errorMessage)
            : setDocumentSubmissionToken(documentId, request.submissionToken, errorMessage))
        || !saveProductionStage(documentId, request.productionRunId, request, inbound, errorMessage, &receiptMaterialId)) {
        rollback();
        return false;
    }
    auto lines = request.lines;
    if (receiptMaterialId > 0) {
        for (auto &line : lines) line.materialId = receiptMaterialId;
    }
    if (type == QStringLiteral("CPRK")) {
        QSqlQuery material(m_database);
        material.prepare(QStringLiteral("SELECT c.code FROM materials m JOIN material_categories c ON c.id=m.category_id WHERE m.id=? AND m.is_active=1"));
        if (!inbound || request.lines.isEmpty()) { rollback(); return false; }
        const bool component = !request.productionStageKey.isEmpty() && request.productionStageKey != QStringLiteral("0");
        for (const auto &line : std::as_const(lines)) {
            material.bindValue(0, line.materialId);
            if (!material.exec() || !material.next() || (material.value(0).toString() != QStringLiteral("SEMI")
                && (component || material.value(0).toString() != QStringLiteral("FINISHED")))) {
                setDocumentError(errorMessage, QStringLiteral("完工入库只能选择启用的成品或半成品。")); rollback(); return false;
            }
        }
        if (request.productionRunId > 0 && request.productionStageKey.isEmpty()) {
            QSqlQuery run(m_database);
            run.prepare(QStringLiteral("SELECT product_material_id FROM production_runs WHERE id=?"));
            run.addBindValue(request.productionRunId);
            if (!run.exec() || !run.next()) { setDocumentError(errorMessage, QStringLiteral("找不到生产批次。")); rollback(); return false; }
            for (const auto &line : request.lines) if (line.materialId != run.value(0).toLongLong()) {
                setDocumentError(errorMessage, QStringLiteral("入库物料与生产批次的成品不一致。")); rollback(); return false;
            }
        }
    }

    InspectionNoticeSnapshot inspectionNotice;
    if (inbound && request.inspectionNoticeId > 0
        && !loadAndValidateInspectionNotice(m_database, request.inspectionNoticeId,
                                            lines, &inspectionNotice, errorMessage)) {
        rollback();
        return false;
    }

    if (inbound) {
        QSqlQuery supplier(m_database);
        supplier.prepare(QStringLiteral("UPDATE business_documents SET supplier=? WHERE id=?"));
        supplier.addBindValue(normalizedText(request.supplier));
        supplier.addBindValue(documentId);
        if (!supplier.exec()) {
            setDocumentError(errorMessage,
                             QStringLiteral("保存供应商失败：%1").arg(supplier.lastError().text()));
            rollback();
            return false;
        }
    }
    if (inbound) {
        QVariant inspectionAttachmentId;
        if (request.inspectionNoticeId > 0) {
            inspectionAttachmentId = inspectionNotice.attachmentId;
        } else if (request.inspection.required) {
            QSqlQuery attachment(m_database);
            attachment.prepare(QStringLiteral(
                "INSERT INTO attachments(business_type,business_id,original_file_name,mime_type,"
                "file_size,sha256,file_data,uploaded_by) "
                "VALUES('business_document',?,?,?,?,?,?,?)"));
            attachment.addBindValue(documentId);
            attachment.addBindValue(normalizedText(request.inspection.attachmentFileName));
            attachment.addBindValue(normalizedText(request.inspection.attachmentMimeType));
            attachment.addBindValue(request.inspection.attachmentData.size());
            attachment.addBindValue(QString::fromLatin1(QCryptographicHash::hash(
                request.inspection.attachmentData, QCryptographicHash::Sha256).toHex()));
            attachment.addBindValue(request.inspection.attachmentData);
            attachment.addBindValue(m_operatorId);
            if (!attachment.exec()) {
                setDocumentError(errorMessage,
                                 QStringLiteral("保存送检附件失败：%1")
                                     .arg(attachment.lastError().text()));
                rollback();
                return false;
            }
            inspectionAttachmentId = attachment.lastInsertId();
        }

        QSqlQuery inspection(m_database);
        inspection.prepare(QStringLiteral(
            "INSERT INTO inbound_inspection_details(document_id,inspection_notice_id,requires_inspection,inspection_no,"
            "inspection_date,inspector_name,inspection_result,conclusion,inspection_attachment_id) "
            "VALUES(?,?,?,?,?,?,?,?,?)"));
        inspection.addBindValue(documentId);
        inspection.addBindValue(request.inspectionNoticeId > 0
                                    ? QVariant(request.inspectionNoticeId) : QVariant());
        const bool inspected = request.inspectionNoticeId > 0 || request.inspection.required;
        inspection.addBindValue(inspected ? 1 : 0);
        inspection.addBindValue(request.inspectionNoticeId > 0
                                    ? normalizedText(inspectionNotice.inspectionNumber)
                                    : (request.inspection.required
                                           ? normalizedText(request.inspection.inspectionNumber)
                                           : QStringLiteral("")));
        inspection.addBindValue(request.inspectionNoticeId > 0
                                    ? inspectionNotice.inspectionDate.toString(Qt::ISODate)
                                    : (request.inspection.required
                                           ? QVariant(request.inspection.inspectionDate.toString(Qt::ISODate))
                                           : QVariant()));
        inspection.addBindValue(request.inspectionNoticeId > 0
                                    ? normalizedText(inspectionNotice.inspectorName)
                                    : (request.inspection.required
                                           ? normalizedText(request.inspection.inspectorName)
                                           : QStringLiteral("")));
        inspection.addBindValue(inspected ? QStringLiteral("QUALIFIED")
                                          : QStringLiteral("NOT_REQUIRED"));
        inspection.addBindValue(request.inspectionNoticeId > 0
                                    ? normalizedText(inspectionNotice.conclusion)
                                    : (request.inspection.required
                                           ? normalizedText(request.inspection.conclusion)
                                           : QStringLiteral("")));
        inspection.addBindValue(inspectionAttachmentId);
        if (!inspection.exec()) {
            const QString detail = inspection.lastError().text();
            setDocumentError(
                errorMessage,
                detail.contains(QStringLiteral("UNIQUE"), Qt::CaseInsensitive)
                    ? QStringLiteral("送检单号已被占用，请重新打开送检单，"
                                     "系统会自动生成新的当日流水号。")
                    : QStringLiteral("保存入库送检资料失败：%1").arg(detail));
            rollback();
            return false;
        }
    }
    if (!inbound && type == QStringLiteral("XSCK")) {
        QSqlQuery sales(m_database);
        sales.prepare(QStringLiteral(
            "INSERT INTO sales_outbound_details(document_id,customer_company,destination,"
            "contact_name,contact_phone,sales_order_no,logistics_company,tracking_no,"
            "delivery_date) VALUES(?,?,?,?,?,?,?,?,?)"));
        sales.addBindValue(documentId);
        sales.addBindValue(normalizedText(request.customerCompany));
        sales.addBindValue(normalizedText(request.destination));
        sales.addBindValue(normalizedText(request.customerContact));
        sales.addBindValue(normalizedText(request.customerPhone));
        sales.addBindValue(normalizedText(request.salesOrderNumber));
        sales.addBindValue(normalizedText(request.logisticsCompany));
        sales.addBindValue(normalizedText(request.trackingNumber));
        sales.addBindValue(request.deliveryDate.toString(Qt::ISODate));
        if (!sales.exec()) {
            setDocumentError(errorMessage,
                             QStringLiteral("保存销售出库信息失败：%1")
                                 .arg(sales.lastError().text()));
            rollback();
            return false;
        }
    }

    QSet<QString> identities;
    for (int index = 0; index < lines.size(); ++index) {
        StockMovementRequest movement = lines.at(index);
        movement.documentType = type;
        movement.documentDate = request.documentDate;
        const QString identity = QStringLiteral("%1|%2|%3|%4")
                                     .arg(movement.materialId)
                                     .arg(movement.warehouseId)
                                     .arg(movement.locationId)
                                     .arg(movement.batchNo.trimmed().toUpper());
        if ((inbound || !issue) && identities.contains(identity)) {
            setDocumentError(errorMessage,
                             lineError(index + 1, QStringLiteral("物料、库位和批次组合重复。")));
            rollback();
            return false;
        }
        identities.insert(identity);

        if (inbound && type == QStringLiteral("CGRK")) {
            if (movement.orderedQuantity < -DocumentQuantityTolerance
                || movement.giftQuantity < -DocumentQuantityTolerance
                || movement.giftQuantity > qMax(0.0, movement.quantity - movement.orderedQuantity)
                                               + DocumentQuantityTolerance) {
                setDocumentError(errorMessage, lineError(index + 1,
                    QStringLiteral("采购数量或赠送数量无效，赠送数量不能超过多到货数量。")));
                rollback();
                return false;
            }
        } else if (std::abs(movement.orderedQuantity) > DocumentQuantityTolerance
                   || std::abs(movement.giftQuantity) > DocumentQuantityTolerance) {
            setDocumentError(errorMessage, lineError(index + 1,
                QStringLiteral("只有采购入库可以填写采购数量和赠送数量。")));
            rollback();
            return false;
        }

        QString detail;
        const MaterialRules rules = materialRules(movement.materialId, &detail);
        if (!rules.valid || !validateMovement(movement, rules, &detail)
            || !validateLocation(movement.warehouseId, movement.locationId, &detail)) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            rollback();
            return false;
        }
        const qlonglong itemId = createDocumentItem(documentId, index + 1, movement,
                                                     QVariant(), &detail);
        double before = 0.0;
        double after = 0.0;
        const double delta = inbound ? movement.quantity : -movement.quantity;
        if (itemId <= 0
            || !changeBalance(movement.materialId, movement.warehouseId, movement.locationId,
                              movement.batchNo.trimmed(), delta, &before, &after, &detail)) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            rollback();
            return false;
        }
        if (inbound && type == QStringLiteral("CGRK")
            && !savePurchaseSupplier(itemId, movement.materialId,
                movement.supplier.trimmed().isEmpty() ? request.supplier : movement.supplier, &detail)) {
            setDocumentError(errorMessage, lineError(index + 1, detail)); rollback(); return false;
        }
        const qlonglong ledgerId = createLedger(documentId, itemId, type, movement.materialId,
                                                 movement.batchNo.trimmed(),
                                                 inbound ? movement.quantity : 0.0,
                                                 inbound ? 0.0 : movement.quantity,
                                                 before, after, movement.warehouseId,
                                                 movement.locationId, movement.notes, &detail);
        if (ledgerId <= 0) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            rollback();
            return false;
        }
        if (inbound && !movement.batchNo.trimmed().isEmpty()) {
            QSqlQuery batch(m_database);
            batch.prepare(QStringLiteral(
                "INSERT INTO batches(material_id,batch_no,supplier,first_in_at) VALUES(?,?,?,?) "
                "ON CONFLICT(material_id,batch_no) DO UPDATE SET supplier="
                "CASE WHEN excluded.supplier<>'' THEN excluded.supplier ELSE batches.supplier END"));
            batch.addBindValue(movement.materialId);
            batch.addBindValue(normalizedText(movement.batchNo));
            batch.addBindValue(normalizedText(movement.supplier.trimmed().isEmpty()
                                                  ? request.supplier : movement.supplier));
            batch.addBindValue(QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
            if (!batch.exec()) {
                setDocumentError(errorMessage, lineError(index + 1, batch.lastError().text()));
                rollback();
                return false;
            }
        }
        const bool serialsOk = inbound
            ? attachSerialsToInbound(movement, documentId, ledgerId, &detail)
            : attachSerialsToOutbound(movement, documentId, ledgerId, &detail);
        if (!serialsOk) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            rollback();
            return false;
        }
    }

    if (inbound && type == QStringLiteral("CPRK") && request.productionRunId > 0) {
        QSqlQuery serialBatch(m_database);
        serialBatch.prepare(QStringLiteral("UPDATE serial_numbers SET production_batch="
            "(SELECT batch_no FROM production_runs WHERE id=?) WHERE last_document_id=?"));
        serialBatch.addBindValue(request.productionRunId); serialBatch.addBindValue(documentId);
        if (!serialBatch.exec()) { setDocumentError(errorMessage, serialBatch.lastError().text()); rollback(); return false; }
    }
    if (inbound && request.inspectionNoticeId > 0) {
        const QString now = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
        QSqlQuery consumeQuantities(m_database);
        consumeQuantities.prepare(QStringLiteral(
            "UPDATE inspection_notice_items SET inbound_quantity=qualified_quantity "
            "WHERE notice_id=? AND qualified_quantity>inbound_quantity"));
        consumeQuantities.addBindValue(request.inspectionNoticeId);
        if (!consumeQuantities.exec()) {
            setDocumentError(errorMessage, QStringLiteral("更新送检合格入库数量失败：%1")
                                               .arg(consumeQuantities.lastError().text()));
            rollback();
            return false;
        }
        QSqlQuery useNotice(m_database);
        useNotice.prepare(QStringLiteral(
            "UPDATE inspection_notices SET status=%1,linked_document_id=COALESCE(linked_document_id,?),"
            "updated_by=?,updated_at=? WHERE id=? AND status<>'CANCELLED'").arg(inspectionNoticeStatusSql()));
        useNotice.addBindValue(documentId);
        useNotice.addBindValue(m_operatorId);
        useNotice.addBindValue(now);
        useNotice.addBindValue(request.inspectionNoticeId);
        if (!useNotice.exec() || useNotice.numRowsAffected() != 1) {
            setDocumentError(errorMessage,
                             QStringLiteral("送检通知已被取消或合格数量状态已变化，请刷新后重试。"));
            rollback();
            return false;
        }
        QSqlQuery audit(m_database);
        audit.prepare(QStringLiteral(
            "INSERT INTO audit_logs(user_id,action,entity_type,entity_id,detail) "
            "VALUES(?,'INSPECTION_NOTICE_USE','inspection_notice',?,?)"));
        audit.addBindValue(m_operatorId);
        audit.addBindValue(request.inspectionNoticeId);
        audit.addBindValue(number);
        if (!audit.exec()) {
            setDocumentError(errorMessage, QStringLiteral("记录送检通知入库日志失败：%1")
                                               .arg(audit.lastError().text()));
            rollback();
            return false;
        }
    }

    if (!finalizeDocument(documentId, errorMessage)
        || (inbound && type == QStringLiteral("CGRK") && !refreshPurchaseSuppliers(errorMessage))
        || (inbound && type == QStringLiteral("CPRK") && request.productionRunId > 0
            && !refreshProductionRunStatus(request.productionRunId, errorMessage))
        || !writeAudit(QStringLiteral("POST"), QStringLiteral("business_document"),
                       documentId, number, errorMessage)
        || !commit(errorMessage)) {
        rollback();
        return false;
    }
    if (postedDocument) {
        postedDocument->documentId = documentId;
        postedDocument->documentNumber = number;
    }
    return true;
}

bool InventoryService::importInitialInventory(const InitialInventoryRequest &request,
                                              PostedDocument *postedDocument,
                                              QString *errorMessage)
{
    // RPC InventoryService.importInitialInventory
    if (RemoteBackend::isRemote(m_database)) {
        QJsonObject arguments;
        arguments.insert("request",BusinessWire::Codec<InitialInventoryRequest>::put(request));
        // A dedicated RPC keeps old servers from silently treating SET as a receipt.
        const QString method = request.quantityMode.isEmpty() ? QStringLiteral("InventoryService.importInitialInventory")
                                                               : QStringLiteral("InventoryService.importExcelInventory");
        const auto reply=RemoteBackend::rpc(m_database,method,arguments,errorMessage);
        if(reply.contains("error")) return {};
        if(postedDocument) *postedDocument=BusinessWire::Codec<PostedDocument>::get(reply.value("postedDocument"));
        return BusinessWire::Codec<bool>::get(reply.value("result"));
    }

    return importInitialInventoryInternal(request, postedDocument, true, errorMessage);
}

bool InventoryService::importInitialInventoryInCurrentTransaction(
    const InitialInventoryRequest &request,
    PostedDocument *postedDocument,
    QString *errorMessage)
{
    // RPC InventoryService.importInitialInventoryInCurrentTransaction
    if (RemoteBackend::isRemote(m_database)) {
        QJsonObject arguments;
        arguments.insert("request",BusinessWire::Codec<InitialInventoryRequest>::put(request));
        const auto reply=RemoteBackend::rpc(m_database,"InventoryService.importInitialInventoryInCurrentTransaction",arguments,errorMessage);
        if(reply.contains("error")) return {};
        if(postedDocument) *postedDocument=BusinessWire::Codec<PostedDocument>::get(reply.value("postedDocument"));
        return BusinessWire::Codec<bool>::get(reply.value("result"));
    }

    return importInitialInventoryInternal(request, postedDocument, false, errorMessage);
}

bool InventoryService::importInitialInventoryInternal(const InitialInventoryRequest &request,
                                                      PostedDocument *postedDocument,
                                                      bool manageTransaction,
                                                      QString *errorMessage)
{
    if (!m_database.isOpen() || m_operatorId <= 0 || !request.documentDate.isValid()
        || request.warehouseId <= 0 || request.locationId <= 0 || request.lines.isEmpty()
        || request.submissionToken.trimmed().isEmpty()) {
        setDocumentError(errorMessage, QStringLiteral("期初库存导入资料不完整。"));
        return false;
    }
    const bool setQuantity = request.quantityMode == QStringLiteral("SET");
    if (!setQuantity && !request.quantityMode.isEmpty() && request.quantityMode != QStringLiteral("ADD")) {
        setDocumentError(errorMessage, QStringLiteral("未知的库存数量处理方式。"));
        return false;
    }
    const auto rollbackIfOwned = [this, manageTransaction]() {
        if (manageTransaction) rollback();
    };
    if (!validateLocation(request.warehouseId, request.locationId, errorMessage)
        || (manageTransaction && !beginImmediate(errorMessage))) return false;

    const QString type = setQuantity ? QStringLiteral("PD") : QStringLiteral("QTRK");
    const QString number = nextDocumentNumber(type, request.documentDate,
                                               errorMessage);
    const QString notes = QStringLiteral("期初库存导入：%1").arg(request.sourceFile);
    const qlonglong documentId = number.isEmpty()
        ? 0
        : createDocument(number, type, setQuantity ? QStringLiteral("ADJUST") : QStringLiteral("IN"),
                         request.documentDate, request.handlerName,
                         setQuantity ? QStringLiteral("按表格数量导入") : QStringLiteral("期初库存导入"),
                         notes, QVariant(), errorMessage);
    if (documentId <= 0) {
        rollbackIfOwned();
        return false;
    }
    if (request.quantityMode.isEmpty()) {
        // 旧版撤销后仍保留原文件的提交标识。仅在重导这份文件的事务内释放它。
        QSqlQuery releaseToken(m_database);
        releaseToken.prepare(QStringLiteral("UPDATE business_documents SET submission_token=NULL "
                                            "WHERE submission_token=? AND id IN (%1)")
                                 .arg(OpeningInventoryHistory::reversedImports()));
        releaseToken.addBindValue(request.submissionToken.trimmed());
        if (!releaseToken.exec()) {
            setDocumentError(errorMessage, releaseToken.lastError().text());
            rollbackIfOwned();
            return false;
        }
    }
    if (!setDocumentSubmissionToken(documentId, request.submissionToken, errorMessage)) {
        rollbackIfOwned();
        return false;
    }

    InventoryCountRequest countRequest;
    countRequest.documentDate = request.documentDate;
    QSet<QString> identities;
    for (int index = 0; index < request.lines.size(); ++index) {
        const InitialInventoryLine &source = request.lines.at(index);
        const QString code = source.materialCode.trimmed().toUpper();
        const QString name = source.materialName.trimmed();
        const QString batchNo = source.batchNo.trimmed();
        // 期初库存允许为0（只建立物料档案），但不允许任何负数，小数点后的极小负值同样拒绝。
        if (code.isEmpty() || name.isEmpty() || !std::isfinite(source.quantity) || source.quantity < 0.0) {
            setDocumentError(errorMessage,
                             lineError(index + 1, QStringLiteral("物料编码、名称无效或数量为负数。")));
            rollbackIfOwned();
            return false;
        }
        const QString identity = code + QLatin1Char('|') + batchNo.toUpper();
        if (identities.contains(identity)) {
            setDocumentError(errorMessage,
                             lineError(index + 1, QStringLiteral("物料编码和批次重复。")));
            rollbackIfOwned();
            return false;
        }
        identities.insert(identity);

        qlonglong materialId = 0;
        QSqlQuery existing(m_database);
        existing.prepare(QStringLiteral("SELECT id,is_active FROM materials WHERE code=?"));
        existing.addBindValue(code);
        if (!existing.exec()) {
            setDocumentError(errorMessage, existing.lastError().text());
            rollbackIfOwned();
            return false;
        }
        if (existing.next()) {
            if (!existing.value(1).toBool()) {
                setDocumentError(errorMessage,
                                 lineError(index + 1, QStringLiteral("已有同编码物料处于停用状态。")));
                rollbackIfOwned();
                return false;
            }
            materialId = existing.value(0).toLongLong();
        } else {
            QSqlQuery category(m_database);
            category.prepare(QStringLiteral(
                "SELECT id FROM material_categories WHERE code=? AND is_active=1"));
            category.addBindValue(source.categoryCode.trimmed().toUpper().isEmpty()
                                      ? QStringLiteral("RAW")
                                      : source.categoryCode.trimmed().toUpper());
            if (!category.exec() || !category.next()) {
                setDocumentError(errorMessage,
                                 lineError(index + 1, QStringLiteral("物料分类不存在或已停用。")));
                rollbackIfOwned();
                return false;
            }
            QSqlQuery insert(m_database);
            insert.prepare(QStringLiteral(
                "INSERT INTO materials(code,name,specification,category_id,unit,"
                "default_warehouse_id,default_location_id,require_batch,require_serial,notes) "
                "VALUES(?,?,?,?,?,?,?,?,0,?)"));
            insert.addBindValue(code);
            insert.addBindValue(name);
            insert.addBindValue(normalizedText(source.specification));
            insert.addBindValue(category.value(0));
            insert.addBindValue(source.unit.trimmed().isEmpty() ? QStringLiteral("个")
                                                                : source.unit.trimmed());
            insert.addBindValue(request.warehouseId);
            insert.addBindValue(request.locationId);
            insert.addBindValue(!batchNo.isEmpty());
            insert.addBindValue(QStringLiteral("由期初库存导入自动创建"));
            if (!insert.exec()) {
                setDocumentError(errorMessage,
                                 lineError(index + 1, QStringLiteral("创建物料失败：%1")
                                                               .arg(insert.lastError().text())));
                rollbackIfOwned();
                return false;
            }
            materialId = insert.lastInsertId().toLongLong();
        }

        if (source.materialOnly) continue;
        if (setQuantity) {
            InventoryCountLine line;
            line.materialId = materialId;
            line.warehouseId = request.warehouseId;
            line.locationId = request.locationId;
            line.batchNo = batchNo;
            line.actualQuantity = source.quantity;
            line.differenceReason = QStringLiteral("按表格数量导入：%1 %2").arg(request.sourceFile, source.notes);
            line.serialNumbers = source.serialNumbers;
            line.serialNumbersSpecified = !line.serialNumbers.isEmpty();
            countRequest.lines.append(line);
            continue;
        }
        // 累加模式的零数量只建档。
        if (source.quantity <= DocumentQuantityTolerance) continue;

        if (request.quantityMode.isEmpty()) {
            // 仅允许重用已撤销期初单留下的零余额。正常领完、盘点归零等仍有业务流水。
            QSqlQuery existingBalance(m_database);
            existingBalance.prepare(OpeningInventoryHistory::reversedHistoryCte() + QStringLiteral(
                "SELECT s.quantity,w.name,l.name FROM stock_balances s "
                "JOIN warehouses w ON w.id=s.warehouse_id "
                "JOIN locations l ON l.id=s.location_id "
                "WHERE s.material_id=? AND s.warehouse_id=? AND s.location_id=? AND s.batch_no=? "
                "AND (s.quantity<>0 OR NOT EXISTS (SELECT 1 FROM business_document_items i "
                "WHERE i.document_id IN (SELECT id FROM reversed_imports) AND i.material_id=s.material_id "
                "AND i.warehouse_id=s.warehouse_id AND i.location_id=s.location_id AND i.batch_no=s.batch_no) "
                "OR EXISTS (SELECT 1 FROM inventory_ledger h WHERE h.material_id=s.material_id "
                "AND h.warehouse_id=s.warehouse_id AND h.location_id=s.location_id AND h.batch_no=s.batch_no "
                "AND h.document_id NOT IN (SELECT id FROM reversed_history)))"));
            existingBalance.addBindValue(materialId);
            existingBalance.addBindValue(request.warehouseId);
            existingBalance.addBindValue(request.locationId);
            existingBalance.addBindValue(normalizedText(batchNo));
            if (!existingBalance.exec()) {
                setDocumentError(errorMessage, existingBalance.lastError().text());
                rollbackIfOwned();
                return false;
            }
            if (existingBalance.next()) {
                setDocumentError(
                    errorMessage,
                    lineError(index + 1,
                              QStringLiteral("物料 %1（批次 %2）在仓库 %3 库位 %4 已有库存记录"
                                             "（当前数量 %5），期初库存不能重复导入；"
                                             "请改用库存盘点或正常出入库业务处理。")
                                  .arg(code,
                                       batchNo.isEmpty() ? QStringLiteral("无批次") : batchNo,
                                       existingBalance.value(1).toString(),
                                       existingBalance.value(2).toString(),
                                       QString::number(existingBalance.value(0).toDouble(),
                                                       'g', 12))));
                rollbackIfOwned();
                return false;
            }
        }

        StockMovementRequest movement;
        movement.documentType = QStringLiteral("QTRK");
        movement.documentDate = request.documentDate;
        movement.materialId = materialId;
        movement.quantity = source.quantity;
        movement.batchNo = batchNo;
        movement.warehouseId = request.warehouseId;
        movement.locationId = request.locationId;
        movement.serialNumbers = source.serialNumbers;
        movement.notes = source.notes;
        QString detail;
        const MaterialRules rules = materialRules(materialId, &detail);
        if (!rules.valid || !validateMovement(movement, rules, &detail)) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            rollbackIfOwned();
            return false;
        }
        const qlonglong itemId = createDocumentItem(documentId, index + 1, movement,
                                                     QVariant(), &detail);
        double before = 0.0;
        double after = 0.0;
        if (itemId <= 0
            || !changeBalance(materialId, request.warehouseId, request.locationId, batchNo,
                              source.quantity, &before, &after, &detail)) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            rollbackIfOwned();
            return false;
        }
        const qlonglong ledgerId = createLedger(
            documentId, itemId, QStringLiteral("QTRK"), materialId, batchNo,
            source.quantity, 0.0, before, after, request.warehouseId,
            request.locationId, source.notes, &detail);
        if (ledgerId <= 0
            || !attachSerialsToInbound(movement, documentId, ledgerId, &detail)) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            rollbackIfOwned();
            return false;
        }
        if (!batchNo.isEmpty()) {
            QSqlQuery batch(m_database);
            batch.prepare(QStringLiteral(
                "INSERT OR IGNORE INTO batches(material_id,batch_no,first_in_at) VALUES(?,?,?)"));
            batch.addBindValue(materialId);
            batch.addBindValue(batchNo);
            batch.addBindValue(QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
            if (!batch.exec()) {
                setDocumentError(errorMessage, lineError(index + 1, batch.lastError().text()));
                rollbackIfOwned();
                return false;
            }
        }
    }

    if ((setQuantity && !recordInventoryCount(documentId, number, countRequest, true, errorMessage))
        || !finalizeDocument(documentId, errorMessage)
        || !writeAudit(QStringLiteral("IMPORT"), QStringLiteral("business_document"),
                       documentId, QStringLiteral("%1；%2 行").arg(number).arg(request.lines.size()),
                       errorMessage)
        || (manageTransaction && !commit(errorMessage))) {
        rollbackIfOwned();
        return false;
    }
    if (postedDocument) {
        postedDocument->documentId = documentId;
        postedDocument->documentNumber = number;
    }
    return true;
}

bool InventoryService::postInventoryCount(const InventoryCountRequest &request,
                                          PostedDocument *postedDocument,
                                          QString *errorMessage)
{
    // RPC InventoryService.postInventoryCount
    if (RemoteBackend::isRemote(m_database)) {
        QJsonObject arguments;
        arguments.insert("request",BusinessWire::Codec<InventoryCountRequest>::put(request));
        const auto reply=RemoteBackend::rpc(m_database,"InventoryService.postInventoryCount",arguments,errorMessage);
        if(reply.contains("error")) return {};
        if(postedDocument) *postedDocument=BusinessWire::Codec<PostedDocument>::get(reply.value("postedDocument"));
        return BusinessWire::Codec<bool>::get(reply.value("result"));
    }

    if (!m_database.isOpen() || m_operatorId <= 0 || !request.documentDate.isValid()
        || request.lines.isEmpty() || request.submissionToken.trimmed().isEmpty()) {
        setDocumentError(errorMessage, QStringLiteral("盘点单头、明细或当前用户无效。"));
        return false;
    }
    if (!beginImmediate(errorMessage)) return false;
    const QString number = nextDocumentNumber(QStringLiteral("PD"), request.documentDate,
                                               errorMessage);
    const qlonglong documentId = number.isEmpty()
        ? 0
        : createDocument(number, QStringLiteral("PD"), QStringLiteral("ADJUST"),
                         request.documentDate, request.handlerName,
                         QStringLiteral("库存盘点"), request.notes, QVariant(), errorMessage);
    if (documentId <= 0
        || !setDocumentSubmissionToken(documentId, request.submissionToken, errorMessage)) {
        rollback();
        return false;
    }
    if (!recordInventoryCount(documentId, number, request, false, errorMessage)
        || !finalizeDocument(documentId, errorMessage) || !commit(errorMessage)) {
        rollback();
        return false;
    }
    if (postedDocument) {
        postedDocument->documentId = documentId;
        postedDocument->documentNumber = number;
    }
    return true;
}

bool InventoryService::recordInventoryCount(qlonglong documentId, const QString &number,
                                            const InventoryCountRequest &request, bool useCurrentBalance,
                                            QString *errorMessage)
{
    QSqlQuery count(m_database);
    count.prepare(QStringLiteral(
        "INSERT INTO inventory_counts(document_id,status) VALUES(?,'DRAFT')"));
    count.addBindValue(documentId);
    if (!count.exec()) {
        setDocumentError(errorMessage, count.lastError().text());
        return false;
    }
    const qlonglong countId = count.lastInsertId().toLongLong();
    QSet<QString> identities;
    int documentLine = 0;
    for (int index = 0; index < request.lines.size(); ++index) {
        InventoryCountLine line = request.lines.at(index);
        if (line.actualQuantity < -DocumentQuantityTolerance) {
            setDocumentError(errorMessage, lineError(index + 1, QStringLiteral("实盘数量不能小于0。")));
            return false;
        }
        const QString identity = QStringLiteral("%1|%2|%3|%4")
                                     .arg(line.materialId).arg(line.warehouseId)
                                     .arg(line.locationId).arg(line.batchNo.trimmed().toUpper());
        if (identities.contains(identity)) {
            setDocumentError(errorMessage, lineError(index + 1, QStringLiteral("盘点明细重复。")));
            return false;
        }
        identities.insert(identity);
        QString detail;
        const MaterialRules rules = materialRules(line.materialId, &detail);
        if (!rules.valid || !validateLocation(line.warehouseId, line.locationId, &detail)) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            return false;
        }
        if (rules.requireBatch && line.batchNo.trimmed().isEmpty()) {
            setDocumentError(errorMessage,
                             lineError(index + 1,
                                       QStringLiteral("该物料启用了批次管理，必须填写批次号。")));
            return false;
        }
        QSqlQuery current(m_database);
        current.prepare(QStringLiteral(
            "SELECT COALESCE(quantity,0) FROM stock_balances WHERE material_id=? "
            "AND warehouse_id=? AND location_id=? AND batch_no=?"));
        current.addBindValue(line.materialId);
        current.addBindValue(line.warehouseId);
        current.addBindValue(line.locationId);
        current.addBindValue(normalizedText(line.batchNo));
        if (!current.exec()) {
            setDocumentError(errorMessage, lineError(index + 1, current.lastError().text()));
            return false;
        }
        const double currentQuantity = current.next() ? current.value(0).toDouble() : 0.0;
        if (useCurrentBalance) {
            line.systemQuantity = currentQuantity;
            if (rules.requireSerial && line.actualQuantity == 0.0) line.serialNumbersSpecified = true;
        }
        if (std::abs(currentQuantity - line.systemQuantity) > DocumentQuantityTolerance) {
            setDocumentError(errorMessage,
                             lineError(index + 1, QStringLiteral("账面库存已变化，请刷新后重新盘点。")));
            return false;
        }
        const double difference = line.actualQuantity - line.systemQuantity;
        QStringList serialsToAdd;
        QStringList serialsToRemove;
        QStringList targetSerials;
        QMap<QString, QString> serialsToRename;
        int untrackedBalanceCorrection = 0;
        if (rules.requireSerial) {
            const bool systemIsWhole = std::abs(line.systemQuantity
                                                - std::round(line.systemQuantity))
                <= DocumentQuantityTolerance;
            const bool actualIsWhole = std::abs(line.actualQuantity
                                                - std::round(line.actualQuantity))
                <= DocumentQuantityTolerance;
            if (!systemIsWhole || !actualIsWhole) {
                setDocumentError(errorMessage,
                                 lineError(index + 1,
                                           QStringLiteral("SN管理物料的账面库存和目标库存必须是整数。")));
                return false;
            }
            if (std::abs(difference) > DocumentQuantityTolerance
                && !line.serialNumbersSpecified) {
                setDocumentError(errorMessage,
                                 lineError(index + 1,
                                           QStringLiteral("SN管理物料发生差异时必须提供调整后的完整SN列表。")));
                return false;
            }
            if (line.serialNumbersSpecified) {
                QSet<QString> targetSet;
                for (const QString &value : line.serialNumbers) {
                    const QString serial = value.trimmed();
                    const QString key = serial.toCaseFolded();
                    if (serial.isEmpty() || targetSet.contains(key)) {
                        setDocumentError(
                            errorMessage,
                            lineError(index + 1,
                                      serial.isEmpty()
                                          ? QStringLiteral("SN不能为空。")
                                          : QStringLiteral("SN %1 重复。可用SN不能重复。")
                                                .arg(serial)));
                        return false;
                    }
                    targetSet.insert(key);
                    targetSerials.append(serial);
                }
                const int targetQuantity = static_cast<int>(std::llround(line.actualQuantity));
                if (targetSerials.size() != targetQuantity) {
                    setDocumentError(
                        errorMessage,
                        lineError(index + 1,
                                  QStringLiteral("调整后SN数量（%1）必须等于目标库存（%2）。")
                                      .arg(targetSerials.size()).arg(targetQuantity)));
                    return false;
                }

                QStringList currentSerials;
                QSet<QString> currentSet;
                QMap<QString, QString> currentByKey;
                QSqlQuery serialQuery(m_database);
                serialQuery.prepare(QStringLiteral(
                    "SELECT serial_no FROM serial_numbers WHERE material_id=? "
                    "AND status='IN_STOCK' AND warehouse_id=? AND location_id=? "
                    "AND batch_no=? ORDER BY serial_no"));
                serialQuery.addBindValue(line.materialId);
                serialQuery.addBindValue(line.warehouseId);
                serialQuery.addBindValue(line.locationId);
                serialQuery.addBindValue(normalizedText(line.batchNo));
                if (!serialQuery.exec()) {
                    setDocumentError(
                        errorMessage,
                        lineError(index + 1,
                                  QStringLiteral("读取当前在库SN失败：%1")
                                      .arg(serialQuery.lastError().text())));
                    return false;
                }
                while (serialQuery.next()) {
                    const QString serial = serialQuery.value(0).toString().trimmed();
                    const QString key = serial.toCaseFolded();
                    currentSerials.append(serial);
                    currentSet.insert(key);
                    currentByKey.insert(key, serial);
                }
                const int systemQuantity = static_cast<int>(std::llround(line.systemQuantity));
                // 历史数据可能出现账面数量与有效SN数量不一致。用户已在编辑库存界面
                // 提交调整后的完整SN列表，因此可在同一事务内先补记账面差额，再按
                // 目标列表新增/移除SN，无需再限制“必须一个SN都没有”才能修复。
                untrackedBalanceCorrection = currentSerials.size() - systemQuantity;
                for (const QString &serial : std::as_const(targetSerials)) {
                    const QString key = serial.toCaseFolded();
                    if (!currentSet.contains(key)) {
                        serialsToAdd.append(serial);
                    } else if (currentByKey.value(key) != serial) {
                        serialsToRename.insert(currentByKey.value(key), serial);
                    }
                }
                for (const QString &serial : std::as_const(currentSerials)) {
                    if (!targetSet.contains(serial.toCaseFolded())) serialsToRemove.append(serial);
                }
                const int resultingDifference = untrackedBalanceCorrection
                    + serialsToAdd.size() - serialsToRemove.size();
                if (resultingDifference != static_cast<int>(std::llround(difference))) {
                    setDocumentError(errorMessage,
                                     lineError(index + 1,
                                               QStringLiteral("SN变化数量与库存差异不一致。")));
                    return false;
                }
            }
        } else if (line.serialNumbersSpecified || !line.serialNumbers.isEmpty()) {
            setDocumentError(errorMessage,
                             lineError(index + 1,
                                       QStringLiteral("该物料未启用SN管理，不能提交SN列表。")));
            return false;
        }
        if (std::abs(difference) > DocumentQuantityTolerance
            && line.differenceReason.trimmed().isEmpty()) {
            setDocumentError(errorMessage,
                             lineError(index + 1, QStringLiteral("存在盘点差异，必须填写差异原因。")));
            return false;
        }
        // 批次档案与盘点差异无关：实盘为0也要落库，否则零库存批次的供应商等资料无法维护。
        if (!line.batchNo.trimmed().isEmpty()) {
            QSqlQuery batch(m_database);
            if (line.supplier.isNull()) {
                batch.prepare(QStringLiteral(
                    "INSERT OR IGNORE INTO batches(material_id,batch_no,supplier,first_in_at) "
                    "VALUES(?,?,?,?)"));
            } else {
                batch.prepare(QStringLiteral(
                    "INSERT INTO batches(material_id,batch_no,supplier,first_in_at) VALUES(?,?,?,?) "
                    "ON CONFLICT(material_id,batch_no) DO UPDATE SET supplier=excluded.supplier"));
            }
            batch.addBindValue(line.materialId);
            batch.addBindValue(normalizedText(line.batchNo));
            batch.addBindValue(line.supplier.isNull()
                                   ? QStringLiteral("") : normalizedText(line.supplier));
            // 新建的零库存批次没有实际入库时间，写入 SQL NULL；冲突时保留已有 first_in_at。
            QVariant firstInAt;
            if (line.actualQuantity > DocumentQuantityTolerance) {
                firstInAt = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
            }
            batch.addBindValue(firstInAt);
            if (!batch.exec()) {
                setDocumentError(errorMessage,
                                 lineError(index + 1,
                                           QStringLiteral("保存批次供应商失败：%1")
                                               .arg(batch.lastError().text())));
                return false;
            }
        }
        QSqlQuery countItem(m_database);
        countItem.prepare(QStringLiteral(
            "INSERT INTO inventory_count_items(inventory_count_id,material_id,warehouse_id,"
            "location_id,batch_no,system_quantity,actual_quantity,difference_quantity,difference_reason) "
            "VALUES(?,?,?,?,?,?,?,?,?)"));
        countItem.addBindValue(countId);
        countItem.addBindValue(line.materialId);
        countItem.addBindValue(line.warehouseId);
        countItem.addBindValue(line.locationId);
        countItem.addBindValue(normalizedText(line.batchNo));
        countItem.addBindValue(line.systemQuantity);
        countItem.addBindValue(line.actualQuantity);
        countItem.addBindValue(difference);
        countItem.addBindValue(normalizedText(line.differenceReason));
        if (!countItem.exec()) {
            setDocumentError(errorMessage, lineError(index + 1, countItem.lastError().text()));
            return false;
        }
        if (rules.requireSerial && line.serialNumbersSpecified) {
            for (auto rename = serialsToRename.cbegin(); rename != serialsToRename.cend(); ++rename) {
                QSqlQuery updateSerial(m_database);
                updateSerial.prepare(QStringLiteral(
                    "UPDATE serial_numbers SET serial_no=? WHERE material_id=? "
                    "AND serial_no=? COLLATE NOCASE AND status='IN_STOCK' "
                    "AND warehouse_id=? AND location_id=? AND batch_no=?"));
                updateSerial.addBindValue(rename.value());
                updateSerial.addBindValue(line.materialId);
                updateSerial.addBindValue(rename.key());
                updateSerial.addBindValue(line.warehouseId);
                updateSerial.addBindValue(line.locationId);
                updateSerial.addBindValue(normalizedText(line.batchNo));
                if (!updateSerial.exec() || updateSerial.numRowsAffected() != 1) {
                    setDocumentError(
                        errorMessage,
                        lineError(index + 1,
                                  QStringLiteral("更新SN %1 的大小写失败：%2")
                                      .arg(rename.key(), updateSerial.lastError().text())));
                    return false;
                }
            }
            const auto postSerialMovement = [&](const QStringList &serials,
                                                bool inbound) -> bool {
                if (serials.isEmpty()) return true;
                StockMovementRequest movement;
                movement.documentType = QStringLiteral("PD");
                movement.documentDate = request.documentDate;
                movement.materialId = line.materialId;
                movement.quantity = serials.size();
                movement.batchNo = line.batchNo;
                movement.warehouseId = line.warehouseId;
                movement.locationId = line.locationId;
                movement.serialNumbers = serials;
                movement.notes = line.differenceReason;
                const qlonglong itemId = createDocumentItem(
                    documentId, ++documentLine, movement, QVariant(), &detail);
                double before = 0.0;
                double after = 0.0;
                const double delta = inbound ? serials.size() : -serials.size();
                if (itemId <= 0
                    || !changeBalance(line.materialId, line.warehouseId, line.locationId,
                                      line.batchNo, delta, &before, &after, &detail)) {
                    return false;
                }
                const qlonglong ledgerId = createLedger(
                    documentId, itemId,
                    inbound ? QStringLiteral("PD-PY") : QStringLiteral("PD-PK"),
                    line.materialId, line.batchNo,
                    inbound ? serials.size() : 0.0,
                    inbound ? 0.0 : serials.size(),
                    before, after, line.warehouseId, line.locationId,
                    line.differenceReason, &detail);
                if (ledgerId <= 0) return false;
                return inbound
                    ? attachSerialsToInbound(movement, documentId, ledgerId, &detail, true)
                    : attachSerialsToOutbound(movement, documentId, ledgerId, &detail);
            };
            const auto postUntrackedBalanceCorrection = [&](int quantity,
                                                            bool inbound) -> bool {
                if (quantity <= 0) return true;
                StockMovementRequest movement;
                movement.documentType = QStringLiteral("PD");
                movement.documentDate = request.documentDate;
                movement.materialId = line.materialId;
                movement.quantity = quantity;
                movement.batchNo = line.batchNo;
                movement.warehouseId = line.warehouseId;
                movement.locationId = line.locationId;
                movement.notes = line.differenceReason.trimmed().isEmpty()
                    ? QStringLiteral("修正账面库存与SN数量不一致") : line.differenceReason;
                const qlonglong itemId = createDocumentItem(
                    documentId, ++documentLine, movement, QVariant(), &detail);
                double before = 0.0;
                double after = 0.0;
                const double delta = inbound ? quantity : -quantity;
                if (itemId <= 0
                    || !changeBalance(line.materialId, line.warehouseId, line.locationId,
                                      line.batchNo, delta, &before, &after, &detail)) {
                    return false;
                }
                return createLedger(documentId, itemId,
                                    inbound ? QStringLiteral("PD-PY") : QStringLiteral("PD-PK"),
                                    line.materialId, line.batchNo,
                                    inbound ? quantity : 0.0,
                                    inbound ? 0.0 : quantity,
                                    before, after, line.warehouseId, line.locationId,
                                    movement.notes, &detail) > 0;
            };
            // 先把账面数量修正到当前有效SN数量，再按目标完整列表移除或加入SN。
            // 所有步骤处于同一事务，最终账面库存严格等于目标SN数量。
            if ((untrackedBalanceCorrection != 0
                 && !postUntrackedBalanceCorrection(
                     std::abs(untrackedBalanceCorrection), untrackedBalanceCorrection > 0))
                || !postSerialMovement(serialsToRemove, false)
                || !postSerialMovement(serialsToAdd, true)) {
                setDocumentError(errorMessage, lineError(index + 1, detail));
                return false;
            }
            continue;
        }
        if (std::abs(difference) <= DocumentQuantityTolerance) continue;

        StockMovementRequest movement;
        movement.documentType = QStringLiteral("PD");
        movement.documentDate = request.documentDate;
        movement.materialId = line.materialId;
        movement.quantity = std::abs(difference);
        movement.batchNo = line.batchNo;
        movement.warehouseId = line.warehouseId;
        movement.locationId = line.locationId;
        movement.notes = line.differenceReason;
        const qlonglong itemId = createDocumentItem(documentId, ++documentLine, movement,
                                                     QVariant(), &detail);
        double before = 0.0;
        double after = 0.0;
        if (itemId <= 0
            || !changeBalance(line.materialId, line.warehouseId, line.locationId,
                              line.batchNo, difference, &before, &after, &detail)) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            return false;
        }
        const bool gain = difference > 0.0;
        if (createLedger(documentId, itemId,
                         gain ? QStringLiteral("PD-PY") : QStringLiteral("PD-PK"),
                         line.materialId, line.batchNo,
                         gain ? difference : 0.0,
                         gain ? 0.0 : -difference,
                         before, after, line.warehouseId, line.locationId,
                         line.differenceReason, &detail) <= 0) {
            setDocumentError(errorMessage, lineError(index + 1, detail));
            return false;
        }
    }

    QSqlQuery confirm(m_database);
    confirm.prepare(QStringLiteral(
        "UPDATE inventory_counts SET status='CONFIRMED',confirmed_at=? WHERE id=?"));
    confirm.addBindValue(QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
    confirm.addBindValue(countId);
    if (!confirm.exec()
        || !writeAudit(QStringLiteral("COUNT"), QStringLiteral("inventory_count"),
                       countId, number, errorMessage)) {
        if (errorMessage && errorMessage->isEmpty()) *errorMessage = confirm.lastError().text();
        return false;
    }
    return true;
}
