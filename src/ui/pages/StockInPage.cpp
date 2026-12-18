#include "ui/pages/StockInPage.h"

#include "services/InventoryService.h"
#include "services/InspectionService.h"
#include "services/OfficeTemplateService.h"
#include "ui/dialogs/DocumentTemplateDialog.h"
#include "ui/widgets/StockLineTable.h"
#include "ui/widgets/TableExcelExport.h"

#include <QAbstractItemView>
#include <QComboBox>
#include <QDateEdit>
#include <QDir>
#include <QFormLayout>
#include <QFrame>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSqlQuery>
#include <QTableWidget>
#include <QTextEdit>
#include <QUuid>
#include <QVBoxLayout>

#include <utility>

StockInPage::StockInPage(QSqlDatabase database, Session session, QWidget *parent)
    : QWidget(parent), m_database(std::move(database)), m_session(std::move(session))
{
    setObjectName(QStringLiteral("pageRoot"));
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // 入库表单内容较多，窗口高度不足时由整页负责纵向滚动，避免物料明细表
    // 被下方近期单据区域挤压，导致表格底部的横向滚动条被裁掉。
    auto *scrollArea = new QScrollArea(this);
    scrollArea->setFrameShape(QFrame::NoFrame);
    scrollArea->setWidgetResizable(true);
    scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *content = new QWidget(scrollArea);
    content->setObjectName(QStringLiteral("pageRoot"));
    auto *contentLayout = new QVBoxLayout(content);
    contentLayout->setContentsMargins(20, 20, 20, 20);
    contentLayout->setSpacing(12);
    contentLayout->setSizeConstraint(QLayout::SetMinimumSize);
    scrollArea->setWidget(content);
    root->addWidget(scrollArea);

    auto *panel = new QFrame(content);
    panel->setObjectName(QStringLiteral("panel"));
    auto *layout = new QVBoxLayout(panel);
    layout->setContentsMargins(20, 18, 20, 20);
    auto *heading = new QLabel(QStringLiteral("在线填写入库单"), panel);
    heading->setStyleSheet(QStringLiteral("font-size:17px;font-weight:600;"));
    layout->addWidget(heading);
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    m_typeCombo = new QComboBox(panel);
    m_typeCombo->addItem(QStringLiteral("采购入库"), QStringLiteral("CGRK"));
    m_typeCombo->addItem(QStringLiteral("生产完工入库"), QStringLiteral("SCWG"));
    m_typeCombo->addItem(QStringLiteral("退料入库"), QStringLiteral("TLRK"));
    m_typeCombo->addItem(QStringLiteral("其他入库"), QStringLiteral("QTRK"));
    m_typeCombo->addItem(QStringLiteral("期初入库"), QStringLiteral("QC"));
    m_dateEdit = new QDateEdit(QDate::currentDate(), panel);
    m_dateEdit->setCalendarPopup(true);
    m_dateEdit->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
    m_handlerEdit = new QLineEdit(m_session.displayName, panel);
    m_handlerEdit->setProperty("currentUserDefault", true);
    m_handlerEdit->setProperty("lastCurrentUserDefault", m_session.displayName);
    m_supplierEdit = new QLineEdit(panel);
    m_supplierEdit->setPlaceholderText(QStringLiteral("入库单供应商默认值；各物料可在表单中分别填写"));
    m_purposeEdit = new QLineEdit(panel);
    m_numberLabel = new QLabel(QStringLiteral("提交时自动生成"), panel);
    m_numberLabel->setObjectName(QStringLiteral("mutedText"));
    m_inspectionCombo = new QComboBox(panel);
    m_inspectionCombo->addItem(QStringLiteral("否（无需送检，直接入库）"), qlonglong(0));
    m_inspectionButton = new QPushButton(QStringLiteral("送检说明"), panel);
    m_inspectionStatusLabel = new QLabel(QStringLiteral("无需送检，可直接入库"), panel);
    m_inspectionStatusLabel->setObjectName(QStringLiteral("mutedText"));
    auto *inspectionRow = new QWidget(panel);
    auto *inspectionLayout = new QHBoxLayout(inspectionRow);
    inspectionLayout->setContentsMargins(0, 0, 0, 0);
    inspectionLayout->addWidget(m_inspectionCombo, 1);
    inspectionLayout->addWidget(m_inspectionButton);
    inspectionLayout->addWidget(m_inspectionStatusLabel, 1);
    m_notesEdit = new QTextEdit(panel);
    m_notesEdit->setMaximumHeight(65);
    form->addRow(QStringLiteral("入库类型 *"), m_typeCombo);
    form->addRow(QStringLiteral("入库日期 *"), m_dateEdit);
    form->addRow(QStringLiteral("经办人员"), m_handlerEdit);
    form->addRow(QStringLiteral("供应商"), m_supplierEdit);
    form->addRow(QStringLiteral("业务用途"), m_purposeEdit);
    form->addRow(QStringLiteral("是否送检 *"), inspectionRow);
    form->addRow(QStringLiteral("入库单号"), m_numberLabel);
    form->addRow(QStringLiteral("备注"), m_notesEdit);
    layout->addLayout(form);
    m_lines = new StockLineTable(m_database, StockLineTable::Mode::Inbound, panel);
    m_lines->setPurchaseMode(true);
    m_lines->setDocumentDate(m_dateEdit->date());
    m_submitButton = new QPushButton(QStringLiteral("确认并入库"), m_lines);
    m_submitButton->setProperty("primary", true);
    m_submitButton->setFixedSize(110, 34);
    m_lines->addToolbarAction(m_submitButton);
    layout->addWidget(m_lines);
    contentLayout->addWidget(panel);

    auto *recentPanel = new QFrame(content);
    recentPanel->setObjectName(QStringLiteral("panel"));
    auto *recentLayout = new QVBoxLayout(recentPanel);
    auto *recentToolbar = new QHBoxLayout;
    recentToolbar->addWidget(new QLabel(QStringLiteral("近期在线入库单"), recentPanel));
    recentToolbar->addStretch();
    auto *editRecentButton = new QPushButton(QStringLiteral("修改单据"), recentPanel);
    editRecentButton->setProperty("primary", true);
    auto *fullScreenRecentButton = new QPushButton(QStringLiteral("全屏显示"), recentPanel);
    recentToolbar->addWidget(editRecentButton);
    recentToolbar->addWidget(fullScreenRecentButton);
    recentLayout->addLayout(recentToolbar);
    m_recentTable = new QTableWidget(0, 8, recentPanel);
    m_recentTable->setProperty("businessDocumentTable", true);
    m_recentTable->setHorizontalHeaderLabels({QStringLiteral("单据号"), QStringLiteral("类型"),
                                              QStringLiteral("日期"), QStringLiteral("是否送检"),
                                              QStringLiteral("送检单号"), QStringLiteral("检验结果"),
                                              QStringLiteral("检验附件"), QStringLiteral("明细数")});
    m_recentTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_recentTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_recentTable->horizontalHeader()->setStretchLastSection(true);
    m_recentTable->setMinimumHeight(180);
    recentLayout->addWidget(m_recentTable);
    contentLayout->addWidget(recentPanel, 1);

    connect(editRecentButton, &QPushButton::clicked, this, [this] {
        TableExcelExport::editSelectedBusinessDocument(
            m_recentTable, this, [this] { refreshRecentDocuments(); });
    });
    connect(m_recentTable, &QTableWidget::cellDoubleClicked, this,
            [this](int row, int) {
        m_recentTable->setCurrentCell(row, 0);
        m_recentTable->selectRow(row);
        TableExcelExport::editSelectedBusinessDocument(
            m_recentTable, m_recentTable->window(),
            [this] { refreshRecentDocuments(); }, this->window());
    });
    connect(fullScreenRecentButton, &QPushButton::clicked, this, [this] {
        TableExcelExport::fullScreenTable(
            m_recentTable, QStringLiteral("全部在线入库单"), this, [this] { refreshRecentDocuments(); });
    });
    connect(m_submitButton, &QPushButton::clicked, this, &StockInPage::submit);
    connect(m_dateEdit, &QDateEdit::dateChanged,
            m_lines, &StockLineTable::setDocumentDate);
    connect(m_inspectionCombo, qOverload<int>(&QComboBox::currentIndexChanged),
            this, &StockInPage::updateInspectionRequirement);
    connect(m_inspectionButton, &QPushButton::clicked,
            this, &StockInPage::openInspectionForm);
    connect(m_typeCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
        const bool purchase = m_typeCombo->currentData().toString() == QStringLiteral("CGRK");
        m_lines->setPurchaseMode(purchase);
        const bool rawInbound = m_typeCombo->currentData().toString() != QStringLiteral("SCWG");
        m_supplierEdit->setEnabled(rawInbound);
        if (!rawInbound) m_supplierEdit->clear();
    });
    updateInspectionRequirement();
    resetSubmissionToken();
    refreshReferenceData();
}

void StockInPage::resetSubmissionToken()
{
    m_submissionToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
}

void StockInPage::refreshReferenceData()
{
    m_lines->refreshReferenceData();
    m_submitButton->setEnabled(m_session.canManageWarehouse());
    const qlonglong previous = m_inspectionCombo->currentData().toLongLong();
    m_inspectionCombo->blockSignals(true);
    m_inspectionCombo->clear();
    m_inspectionCombo->addItem(QStringLiteral("否（无需送检，直接入库）"), qlonglong(0));

    InspectionService inspectionService(m_database, m_session.userId);
    QList<InspectionNotice> notices;
    QString noticeError;
    if (inspectionService.listQualifiedUnused(&notices, &noticeError)) {
        for (const InspectionNotice &notice : std::as_const(notices)) {
            const QString supplier = notice.supplier.trimmed().isEmpty()
                ? QStringLiteral("未填写供应商") : notice.supplier.trimmed();
            const double availableQuantity = qMax(
                0.0, notice.qualifiedQuantity - notice.inboundQuantity);
            m_inspectionCombo->addItem(
                QStringLiteral("是｜%1｜%2｜%3条｜可入库%4")
                    .arg(notice.inspectionNumber, supplier)
                    .arg(notice.lineCount)
                    .arg(availableQuantity, 0, 'g', 12),
                notice.id);
        }
    }
    const int previousIndex = m_inspectionCombo->findData(previous);
    m_inspectionCombo->setCurrentIndex(previousIndex >= 0 ? previousIndex : 0);
    m_inspectionCombo->blockSignals(false);
    updateInspectionRequirement();
    refreshRecentDocuments();
}

void StockInPage::refreshInspectionNotices()
{
    m_loadedInspectionNoticeId = 0;
    refreshReferenceData();
}

void StockInPage::refreshRecentDocuments()
{
    m_recentTable->setRowCount(0);
    QSqlQuery query(m_database);
    query.exec(QStringLiteral(
        "SELECT d.id,d.document_no,d.document_type,d.document_date,"
        "CASE WHEN COALESCE(q.requires_inspection,0)=1 THEN '是' ELSE '否' END,"
        "COALESCE(q.inspection_no,''),"
        "CASE COALESCE(q.inspection_result,'NOT_REQUIRED') "
        "WHEN 'QUALIFIED' THEN '合格' WHEN 'UNQUALIFIED' THEN '不合格' "
        "WHEN 'PENDING' THEN '待检验' ELSE '无需送检' END,"
        "COALESCE(a.original_file_name,''),COUNT(i.id) "
        "FROM business_documents d LEFT JOIN business_document_items i ON i.document_id=d.id "
        "LEFT JOIN inbound_inspection_details q ON q.document_id=d.id "
        "LEFT JOIN attachments a ON a.id=q.inspection_attachment_id AND a.is_deleted=0 "
        "WHERE d.stock_direction='IN' AND d.status<>'REVERSED' "
        "AND d.document_type IN ('CGRK','SCWG','TLRK','QTRK','QC') "
        "GROUP BY d.id,q.document_id,a.id ORDER BY d.id DESC")
        + (m_recentTable->property("tableFullScreenActive").toBool() ? QString() : QStringLiteral(" LIMIT 20")));
    while (query.next()) {
        const int row = m_recentTable->rowCount();
        m_recentTable->insertRow(row);
        for (int column = 0; column < 8; ++column) {
            auto *item = new QTableWidgetItem(query.value(column + 1).toString());
            item->setData(Qt::UserRole, query.value(0));
            m_recentTable->setItem(row, column, item);
        }
    }
    m_recentTable->resizeColumnsToContents();
}

void StockInPage::updateInspectionRequirement()
{
    const qlonglong noticeId = m_inspectionCombo->currentData().toLongLong();
    if (noticeId <= 0) {
        m_loadedInspectionNoticeId = 0;
        m_lines->setInspectionBatchMode(false);
        m_inspectionStatusLabel->setText(QStringLiteral("无需送检，可直接提交入库"));
        return;
    }

    InspectionService service(m_database, m_session.userId);
    InspectionNotice notice;
    QString error;
    if (!service.readNotice(noticeId, &notice, &error)) {
        QMessageBox::warning(this, QStringLiteral("读取送检通知失败"), error);
        m_inspectionCombo->setCurrentIndex(0);
        return;
    }
    if (notice.status == QStringLiteral("CANCELLED")
        || notice.inspectionAttachmentId <= 0
        || notice.qualifiedQuantity - notice.inboundQuantity <= 0.0000001) {
        QMessageBox::warning(this, QStringLiteral("送检通知不可用"),
                             QStringLiteral("该送检通知没有尚未入库的合格数量，请刷新后重新选择。"));
        m_inspectionCombo->setCurrentIndex(0);
        return;
    }

    if (m_loadedInspectionNoticeId != noticeId) {
        QList<StockMovementRequest> materials;
        for (const InspectionNoticeLine &source : std::as_const(notice.lines)) {
            const double availableQuantity = qMax(
                0.0, source.qualifiedQuantity - source.inboundQuantity);
            if (availableQuantity <= 0.0000001) continue;
            StockMovementRequest line;
            line.materialId = source.materialId;
            line.quantity = availableQuantity;
            line.orderedQuantity = availableQuantity;
            line.batchNo = source.batchNumber;
            line.supplier = source.supplier;
            materials.append(line);
        }
        if (!m_lines->setInboundMaterials(materials, &error)) {
            m_lines->setInspectionBatchMode(false);
            QMessageBox::warning(this, QStringLiteral("载入送检物料失败"), error);
            m_inspectionCombo->setCurrentIndex(0);
            return;
        }
        m_loadedInspectionNoticeId = noticeId;
        m_supplierEdit->setText(notice.supplier);
        if (m_purposeEdit->text().trimmed().isEmpty())
            m_purposeEdit->setText(notice.purchaseOrderNumber);
    }
    m_inspectionStatusLabel->setText(
        QStringLiteral("已选择送检单 %1，可入库合格数量 %2")
            .arg(notice.inspectionNumber)
            .arg(qMax(0.0, notice.qualifiedQuantity - notice.inboundQuantity), 0, 'g', 12));
}

void StockInPage::openInspectionForm()
{
    QMessageBox::information(
        this, QStringLiteral("材料送检说明"),
        QStringLiteral("需要送检时，请先在左侧“材料送检”模块填写通知单并登记检验结果。"
                       "录入合格数量并上传附件后，可入库的合格数量会自动出现在这里；"
                       "不合格数量会继续保留在在检列表；"
                       "不需要送检时选择“否”即可直接入库。"));
}

void StockInPage::submit()
{
    QString error;
    const QList<StockMovementRequest> lines = m_lines->lines(&error);
    if (lines.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("入库明细有误"), error);
        return;
    }
    const qlonglong inspectionNoticeId = m_inspectionCombo->currentData().toLongLong();

    OfficeTemplateDocument inboundForm;
    inboundForm.documentDate = m_dateEdit->date();
    inboundForm.documentNumber = QStringLiteral("提交后自动生成");
    inboundForm.fields.insert(QStringLiteral("handler"), m_handlerEdit->text().trimmed());
    inboundForm.fields.insert(QStringLiteral("supplier"), m_supplierEdit->text().trimmed());
    inboundForm.fields.insert(QStringLiteral("purpose"), m_purposeEdit->text().trimmed());
    inboundForm.fields.insert(QStringLiteral("notes"), m_notesEdit->toPlainText().trimmed());
    inboundForm.lines = OfficeTemplateService::materialLines(m_database, lines, &error);
    inboundForm.kind = m_typeCombo->currentData().toString() == QStringLiteral("SCWG")
        ? OfficeTemplateService::productionInboundKind({}, inboundForm.lines)
        : OfficeFormKind::RawMaterialInbound;
    if (inboundForm.lines.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("无法填写入库单模板"), error);
        return;
    }
    for (int index = 0; index < inboundForm.lines.size(); ++index) {
        if (lines.at(index).supplier.trimmed().isEmpty()
            && !m_supplierEdit->text().trimmed().isEmpty())
            inboundForm.lines[index].supplier = m_supplierEdit->text().trimmed();
    }
    DocumentTemplateDialog inboundDialog(inboundForm, this);
    if (inboundDialog.exec() != QDialog::Accepted) return;
    inboundForm = inboundDialog.document();

    QString confirmation = QStringLiteral("确认提交 %1 条入库明细？库存将整单增加并生成流水。")
                               .arg(lines.size());
    if (m_typeCombo->currentData().toString() == QStringLiteral("CGRK")) {
        double ordered = 0.0;
        double received = 0.0;
        double gifted = 0.0;
        for (const StockMovementRequest &line : lines) {
            ordered += line.orderedQuantity;
            received += line.quantity;
            gifted += line.giftQuantity;
        }
        confirmation += QStringLiteral("\n\n采购数量：%1\n实际入库：%2\n其中赠送：%3\n对账数量：%4")
                            .arg(ordered, 0, 'g', 12)
                            .arg(received, 0, 'g', 12)
                            .arg(gifted, 0, 'g', 12)
                            .arg(received - gifted, 0, 'g', 12);
        const QStringList warnings = m_lines->purchaseWarnings();
        if (!warnings.isEmpty()) {
            confirmation += QStringLiteral("\n\n请注意：\n• ")
                                + warnings.join(QStringLiteral("\n• "));
        }
    }
    if (inspectionNoticeId > 0) {
        confirmation += QStringLiteral("\n\n将关联已合格送检通知：%1")
                            .arg(m_inspectionCombo->currentText());
    } else {
        confirmation += QStringLiteral("\n\n该入库单选择无需送检，确认后将直接入库。");
    }
    if (QMessageBox::question(this, QStringLiteral("确认入库"), confirmation)
        != QMessageBox::Yes) return;
    StockDocumentRequest request;
    request.documentType = m_typeCombo->currentData().toString();
    request.documentDate = m_dateEdit->date();
    request.handlerName = m_handlerEdit->text().trimmed();
    request.supplier = m_supplierEdit->text().trimmed();
    request.purpose = m_purposeEdit->text().trimmed();
    request.notes = m_notesEdit->toPlainText().trimmed();
    request.submissionToken = m_submissionToken;
    request.inspectionNoticeId = inspectionNoticeId;
    request.lines = lines;
    if (inboundForm.kind == OfficeFormKind::RawMaterialInbound) {
        for (int index = 0; index < request.lines.size(); ++index)
            request.lines[index].supplier = inboundForm.lines.at(index).supplier;
    }
    m_submitButton->setEnabled(false);
    InventoryService service(m_database, m_session.userId);
    PostedDocument posted;
    const bool ok = service.postStockDocument(request, true, &posted, &error);
    m_submitButton->setEnabled(m_session.canManageWarehouse());
    if (!ok) {
        QMessageBox::warning(this, QStringLiteral("入库失败"), error);
        return;
    }
    m_numberLabel->setText(posted.documentNumber);
    inboundForm.documentNumber = posted.documentNumber;
    QStringList formErrors;
    QString formError;
    if (!OfficeTemplateService::attachToDocument(inboundForm, m_database, m_session.userId,
                                                  posted.documentId, &formError)) {
        formErrors.append(QStringLiteral("%1：%2")
                              .arg(OfficeTemplateService::formTitle(inboundForm.kind), formError));
    }
    if (formErrors.isEmpty()) {
        QMessageBox::information(
            this, QStringLiteral("入库完成"),
            QStringLiteral("入库单 %1 已生效，模板表单已保存。\n\n文件：%2")
                .arg(posted.documentNumber,
                     QDir::toNativeSeparators(OfficeTemplateService::archiveFilePath(inboundForm))));
    } else {
        QMessageBox::warning(
            this, QStringLiteral("入库已完成，但模板处理未全部完成"),
            QStringLiteral("入库单 %1 已生效，但以下保存步骤未完成：\n\n%2")
                .arg(posted.documentNumber, formErrors.join(QStringLiteral("\n"))));
    }
    resetSubmissionToken();
    m_supplierEdit->clear();
    m_notesEdit->clear();
    m_lines->clearLines();
    m_lines->setInspectionBatchMode(false);
    m_inspectionCombo->setCurrentIndex(0);
    m_loadedInspectionNoticeId = 0;
    emit stockChanged();
    refreshReferenceData();
}
