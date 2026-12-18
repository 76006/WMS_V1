#include "ui/dialogs/DocumentTemplateDialog.h"

#include "core/SystemProfile.h"

#include <QAbstractItemView>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

#include <utility>

namespace {
struct FieldDefinition
{
    QString key;
    QString label;
    QString defaultValue;
    bool required = false;
};

QList<FieldDefinition> fieldDefinitions(const OfficeTemplateDocument &document)
{
    switch (document.kind) {
    case OfficeFormKind::RawMaterialInbound:
    case OfficeFormKind::FinishedGoodsInbound:
    case OfficeFormKind::SemiFinishedInbound:
        return {};
    case OfficeFormKind::ProductionIssue: {
        const QString issueType = document.fields.value(QStringLiteral("issueType"),
                                                        QStringLiteral("SCLL"));
        const bool productionType = issueType == QStringLiteral("SCLL")
            || issueType == QStringLiteral("SCTL");
        const bool production = productionType
            && (document.fields.value(QStringLiteral("hasProductionContext"))
                        == QStringLiteral("1")
                    || !document.fields.value(QStringLiteral("productionBatch"))
                            .trimmed().isEmpty());
        QList<FieldDefinition> fields = {
            {QStringLiteral("receivingDepartment"), QStringLiteral("领用部门"),
             productionType ? QStringLiteral("生产部") : QString(), true}
        };
        if (production) {
            fields.append(FieldDefinition{QStringLiteral("productName"),
                                          QStringLiteral("产品名称"), QString(), true});
            fields.append(FieldDefinition{QStringLiteral("productModel"),
                                          QStringLiteral("产品型号"), QString(), false});
            fields.append(FieldDefinition{QStringLiteral("productionBatch"),
                                          QStringLiteral("生产批次"), QString(), true});
            fields.append(FieldDefinition{QStringLiteral("plannedQuantity"),
                                          QStringLiteral("本次生产台数"), QString(), true});
        }
        return fields;
    }
    case OfficeFormKind::StockOutbound:
        return {
            {QStringLiteral("customerCompany"), QStringLiteral("发往单位"), QString(), false},
            {QStringLiteral("customerContact"), QStringLiteral("收货人"), QString(), false}
        };
    case OfficeFormKind::DeliveryConfirmation:
        return {
            {QStringLiteral("customerCompany"), QStringLiteral("发往单位"), QString(), false},
            {QStringLiteral("salesOrderNumber"), QStringLiteral("客户合同号/订单号"), QString(), false},
            {QStringLiteral("destination"), QStringLiteral("收货地址"), QString(), false}
        };
    case OfficeFormKind::Inspection:
        return {
            {QStringLiteral("entrustedBy"), QStringLiteral("委托人员"), QString(), true},
            {QStringLiteral("notificationDepartment"), QStringLiteral("通知单位"),
             QStringLiteral("检验部"), true},
            {QStringLiteral("arrivalDate"), QStringLiteral("到货日期（yyyy-MM-dd）"),
             document.documentDate.toString(QStringLiteral("yyyy-MM-dd")), true},
            {QStringLiteral("urgency"), QStringLiteral("待检状态（EXPEDITED/URGENT/NORMAL）"),
             QStringLiteral("NORMAL"), true},
            {QStringLiteral("purchaseOrderNumber"), QStringLiteral("采购单号（明细默认值）"),
             QString(), false},
            {QStringLiteral("supplier"), QStringLiteral("供应商（明细默认值）"),
             QString(), false}
        };
    }
    return {};
}

QString quantityText(double value)
{
    return QString::number(value, 'g', 12);
}
}

DocumentTemplateDialog::DocumentTemplateDialog(OfficeTemplateDocument document, QWidget *parent)
    : QDialog(parent), m_document(std::move(document))
{
    const QString documentNotes = m_document.fields.value(QStringLiteral("notes")).trimmed();
    if (!documentNotes.isEmpty()
        && (m_document.kind == OfficeFormKind::RawMaterialInbound
            || m_document.kind == OfficeFormKind::FinishedGoodsInbound
            || m_document.kind == OfficeFormKind::SemiFinishedInbound
            || m_document.kind == OfficeFormKind::StockOutbound
            || m_document.kind == OfficeFormKind::ProductionIssue)) {
        for (OfficeTemplateLine &line : m_document.lines) {
            if (line.notes.trimmed().isEmpty()) line.notes = documentNotes;
        }
    }
    const QString title = OfficeTemplateService::formTitle(m_document.kind);
    setWindowTitle(QStringLiteral("在线填写%1").arg(title));
    setModal(true);
    resize(1080, 720);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(20, 18, 20, 18);
    root->setSpacing(12);

    auto *heading = new QLabel(title, this);
    heading->setAlignment(Qt::AlignCenter);
    heading->setStyleSheet(QStringLiteral("font-size:20px;font-weight:600;"));
    root->addWidget(heading);

    auto *description = new QLabel(
        QStringLiteral("以下内容按“%1”目录中的 JSON 模板生成 Excel 表单。正式提交后同时保存到数据库附件和“我的文档\\%2”分类文件夹。所有签字、批准和签署日期位置保持空白，打印后手写。")
            .arg(SystemProfile::templateDirectoryName(),
                 SystemProfile::archiveDirectoryName()),
        this);
    description->setObjectName(QStringLiteral("mutedText"));
    description->setWordWrap(true);
    root->addWidget(description);

    auto *fixedForm = new QFormLayout;
    fixedForm->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    auto *number = new QLabel(m_document.documentNumber.trimmed().isEmpty()
                                  ? QStringLiteral("提交后自动生成正式单号")
                                  : m_document.documentNumber,
                              this);
    number->setObjectName(QStringLiteral("mutedText"));
    fixedForm->addRow(QStringLiteral("业务单号"), number);
    QString dateLabel = QStringLiteral("业务日期");
    if (m_document.kind == OfficeFormKind::StockOutbound)
        dateLabel = QStringLiteral("出库日期");
    else if (m_document.kind == OfficeFormKind::DeliveryConfirmation)
        dateLabel = QStringLiteral("送货日期");
    fixedForm->addRow(dateLabel,
                      new QLabel(m_document.documentDate.toString(QStringLiteral("yyyy-MM-dd")), this));
    root->addLayout(fixedForm);

    addEditableFields();

    auto *lineTitle = new QLabel(QStringLiteral("模板明细（来源于当前业务页面）"), this);
    if (m_document.kind == OfficeFormKind::RawMaterialInbound)
        lineTitle->setText(QStringLiteral("模板明细（双击供应商单元格可逐行填写）"));
    lineTitle->setStyleSheet(QStringLiteral("font-weight:600;"));
    root->addWidget(lineTitle);
    QStringList headers;
    switch (m_document.kind) {
    case OfficeFormKind::Inspection:
        headers = {QStringLiteral("序号"), QStringLiteral("物料号"), QStringLiteral("材料名称"),
                   QStringLiteral("数量"), QStringLiteral("采购单号"), QStringLiteral("批号"),
                   QStringLiteral("供应商")};
        break;
    case OfficeFormKind::StockOutbound:
        headers = {QStringLiteral("序号"), QStringLiteral("产品名称"), QStringLiteral("规格型号"),
                   QStringLiteral("单位"), QStringLiteral("数量"), QStringLiteral("生产批号"),
                   QStringLiteral("序列号"), QStringLiteral("备注")};
        break;
    case OfficeFormKind::DeliveryConfirmation:
        headers = {QStringLiteral("序号"), QStringLiteral("客户合同号/订单号"),
                   QStringLiteral("产品名称"),
                   QStringLiteral("规格型号"), QStringLiteral("单位"), QStringLiteral("数量"),
                   QStringLiteral("生产批号"), QStringLiteral("序列号"), QStringLiteral("备注")};
        break;
    case OfficeFormKind::ProductionIssue:
        if (!m_document.fields.value(QStringLiteral("originalIssueNumber")).trimmed().isEmpty()) {
            headers = {QStringLiteral("序号"), QStringLiteral("物料编码"), QStringLiteral("物料名称"),
                       QStringLiteral("单台用量"), QStringLiteral("批号"), QStringLiteral("原领用数量"),
                       QStringLiteral("外发数量"), QStringLiteral("二次外发数量"),
                       QStringLiteral("损耗数量"), QStringLiteral("本次退料数量"),
                       QStringLiteral("备注")};
        } else {
            headers = {QStringLiteral("序号"), QStringLiteral("物料编码"), QStringLiteral("物料名称"),
                       QStringLiteral("单台用量"), QStringLiteral("批号"), QStringLiteral("领用数量"),
                       QStringLiteral("外发"), QStringLiteral("二次外发"), QStringLiteral("损耗"),
                       QStringLiteral("退库"), QStringLiteral("逐行备注")};
        }
        break;
    case OfficeFormKind::RawMaterialInbound:
    case OfficeFormKind::FinishedGoodsInbound:
    case OfficeFormKind::SemiFinishedInbound:
        headers = {QStringLiteral("序号"), QStringLiteral("日期"), QStringLiteral("物料编码"),
                   QStringLiteral("批号"), QStringLiteral("物料名称"), QStringLiteral("规格型号"),
                   QStringLiteral("单位"), QStringLiteral("数量"), QStringLiteral("备注")};
        if (m_document.kind == OfficeFormKind::RawMaterialInbound)
            headers.insert(8, QStringLiteral("供应商"));
        break;
    }
    m_lineTable = new QTableWidget(0, headers.size(), this);
    m_lineTable->setHorizontalHeaderLabels(headers);
    const bool editableIssueLines = m_document.kind == OfficeFormKind::ProductionIssue
        && m_document.fields.value(QStringLiteral("originalIssueNumber")).trimmed().isEmpty();
    if (editableIssueLines || m_document.kind == OfficeFormKind::RawMaterialInbound) {
        m_lineTable->setEditTriggers(QAbstractItemView::DoubleClicked
                                     | QAbstractItemView::SelectedClicked
                                     | QAbstractItemView::EditKeyPressed);
    } else {
        m_lineTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    }
    m_lineTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_lineTable->verticalHeader()->hide();
    m_lineTable->horizontalHeader()->setStretchLastSection(true);
    root->addWidget(m_lineTable, 1);
    populateLines();
    if (m_document.kind == OfficeFormKind::DeliveryConfirmation) {
        if (auto *orderEdit = m_fieldEdits.value(QStringLiteral("salesOrderNumber"), nullptr)) {
            connect(orderEdit, &QLineEdit::textChanged, this, [this](const QString &orderNumber) {
                for (int row = 0; row < m_lineTable->rowCount(); ++row)
                    m_lineTable->item(row, 1)->setText(orderNumber.trimmed());
            });
        }
    }

    auto *buttons = new QDialogButtonBox(this);
    auto *fullScreen = buttons->addButton(QStringLiteral("全屏显示"), QDialogButtonBox::ActionRole);
    auto *preview = buttons->addButton(QStringLiteral("打开模板预览"), QDialogButtonBox::ActionRole);
    preview->setVisible(false);
    auto *cancel = buttons->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole);
    auto *save = buttons->addButton(QStringLiteral("保存表单并继续"), QDialogButtonBox::AcceptRole);
    save->setProperty("primary", true);
    root->addWidget(buttons);
    connect(preview, &QPushButton::clicked, this, &DocumentTemplateDialog::previewTemplate);
    connect(fullScreen, &QPushButton::clicked, this, [this] {
        if (isMaximized()) showNormal(); else showMaximized();
    });
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(save, &QPushButton::clicked, this, &DocumentTemplateDialog::acceptForm);
}

void DocumentTemplateDialog::addEditableFields()
{
    const QList<FieldDefinition> definitions = fieldDefinitions(m_document);
    if (definitions.isEmpty()) return;
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    for (const FieldDefinition &definition : definitions) {
        auto *edit = new QLineEdit(this);
        edit->setText(m_document.fields.value(definition.key, definition.defaultValue));
        if (m_document.kind == OfficeFormKind::ProductionIssue
            && m_document.fields.value(QStringLiteral("hasProductionContext")) == QStringLiteral("1")
            && definition.key != QStringLiteral("receivingDepartment")) {
            edit->setReadOnly(true);
        }
        edit->setProperty("required", definition.required);
        m_fieldEdits.insert(definition.key, edit);
        form->addRow(definition.label + (definition.required ? QStringLiteral(" *") : QString()), edit);
    }
    if (auto *root = qobject_cast<QVBoxLayout *>(layout())) root->addLayout(form);
}

void DocumentTemplateDialog::populateLines()
{
    for (const OfficeTemplateLine &line : std::as_const(m_document.lines)) {
        const int row = m_lineTable->rowCount();
        m_lineTable->insertRow(row);
        QStringList values;
        switch (m_document.kind) {
        case OfficeFormKind::Inspection:
            values = {QString::number(row + 1), line.materialCode, line.materialName,
                      quantityText(line.quantity), line.orderNumber, line.batchNo, line.supplier};
            break;
        case OfficeFormKind::StockOutbound:
            values = {QString::number(row + 1), line.materialName, line.specification, line.unit,
                      quantityText(line.quantity), line.batchNo, line.serialNumbers, line.notes};
            break;
        case OfficeFormKind::DeliveryConfirmation:
            values = {QString::number(row + 1), line.orderNumber, line.materialName,
                      line.specification, line.unit, quantityText(line.quantity), line.batchNo,
                      line.serialNumbers, line.notes};
            break;
        case OfficeFormKind::ProductionIssue: {
            if (!m_document.fields.value(QStringLiteral("originalIssueNumber")).trimmed().isEmpty()) {
                values = {QString::number(row + 1), line.materialCode, line.materialName,
                          quantityText(line.unitUsage), line.batchNo, quantityText(line.quantity),
                          quantityText(line.externalQuantity), quantityText(line.reworkQuantity),
                          quantityText(line.lossQuantity), quantityText(line.returnQuantity), line.notes};
                break;
            }
            values = {QString::number(row + 1), line.materialCode, line.materialName,
                      quantityText(line.unitUsage), line.batchNo, quantityText(line.quantity)};
            for (int column = 0; column < values.size(); ++column) {
                auto *item = new QTableWidgetItem(values.at(column));
                item->setFlags(item->flags() & ~Qt::ItemIsEditable);
                m_lineTable->setItem(row, column, item);
            }
            const QList<double> options = {line.externalQuantity, line.reworkQuantity,
                                            line.lossQuantity, line.returnQuantity};
            for (int option = 0; option < static_cast<int>(options.size()); ++option) {
                auto *item = new QTableWidgetItem;
                item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
                item->setCheckState(options.at(option) > 0.0 ? Qt::Checked : Qt::Unchecked);
                item->setTextAlignment(Qt::AlignCenter);
                m_lineTable->setItem(row, 6 + option, item);
            }
            m_lineTable->setItem(row, 10, new QTableWidgetItem(line.notes));
            continue;
        }
        case OfficeFormKind::RawMaterialInbound:
        case OfficeFormKind::FinishedGoodsInbound:
        case OfficeFormKind::SemiFinishedInbound:
            values = {QString::number(row + 1),
                      m_document.documentDate.toString(QStringLiteral("yyyy-MM-dd")),
                      line.materialCode, line.batchNo, line.materialName, line.specification,
                      line.unit, quantityText(line.quantity), line.notes};
            if (m_document.kind == OfficeFormKind::RawMaterialInbound)
                values.insert(8, line.supplier.trimmed().isEmpty()
                                    ? m_document.fields.value(QStringLiteral("supplier"))
                                    : line.supplier);
            break;
        }
        for (int column = 0; column < values.size(); ++column) {
            auto *item = new QTableWidgetItem(values.at(column));
            if (m_document.kind != OfficeFormKind::RawMaterialInbound || column != 8)
                item->setFlags(item->flags() & ~Qt::ItemIsEditable);
            m_lineTable->setItem(row, column, item);
        }
    }
    m_lineTable->resizeColumnsToContents();
    m_lineTable->setColumnWidth(2, qMax(150, m_lineTable->columnWidth(2)));
    m_lineTable->setColumnWidth(3, qMax(150, m_lineTable->columnWidth(3)));
}

OfficeTemplateDocument DocumentTemplateDialog::document() const
{
    OfficeTemplateDocument result = m_document;
    for (auto it = m_fieldEdits.cbegin(); it != m_fieldEdits.cend(); ++it)
        result.fields.insert(it.key(), it.value()->text().trimmed());
    if (result.kind == OfficeFormKind::DeliveryConfirmation) {
        for (OfficeTemplateLine &line : result.lines)
            line.orderNumber = result.fields.value(QStringLiteral("salesOrderNumber"));
    }
    if (result.kind == OfficeFormKind::RawMaterialInbound) {
        for (int row = 0; row < result.lines.size(); ++row) {
            result.lines[row].supplier = m_lineTable->item(row, 8)->text().trimmed();
            if (result.lines[row].supplier.isEmpty())
                result.lines[row].supplier = result.fields.value(QStringLiteral("supplier"));
        }
    }
    if (result.kind == OfficeFormKind::Inspection) {
        const QString orderNumber = result.fields.value(QStringLiteral("purchaseOrderNumber"));
        const QString supplier = result.fields.value(QStringLiteral("supplier"));
        for (OfficeTemplateLine &line : result.lines) {
            if (line.orderNumber.trimmed().isEmpty()) line.orderNumber = orderNumber;
            if (line.supplier.trimmed().isEmpty()) line.supplier = supplier;
        }
    }
    if (result.kind == OfficeFormKind::ProductionIssue
        && result.fields.value(QStringLiteral("originalIssueNumber")).trimmed().isEmpty()) {
        const int count = qMin(static_cast<int>(result.lines.size()), m_lineTable->rowCount());
        for (int row = 0; row < count; ++row) {
            OfficeTemplateLine &line = result.lines[row];
            const auto checked = [this, row](int column) {
                const QTableWidgetItem *item = m_lineTable->item(row, column);
                return item && item->checkState() == Qt::Checked;
            };
            line.externalQuantity = checked(6) ? line.quantity : 0.0;
            line.reworkQuantity = checked(7) ? line.quantity : 0.0;
            line.lossQuantity = checked(8) ? line.quantity : 0.0;
            line.returnQuantity = checked(9) ? line.quantity : 0.0;
            const QTableWidgetItem *notes = m_lineTable->item(row, 10);
            line.notes = notes ? notes->text().trimmed() : QString();
        }
    }
    return result;
}

void DocumentTemplateDialog::previewTemplate()
{
    OfficeTemplateService::openPreview(document(), this);
}

void DocumentTemplateDialog::acceptForm()
{
    for (auto it = m_fieldEdits.cbegin(); it != m_fieldEdits.cend(); ++it) {
        if (it.value()->property("required").toBool() && it.value()->text().trimmed().isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("表单资料不完整"),
                                 QStringLiteral("带 * 的模板字段不能为空。"));
            it.value()->setFocus();
            return;
        }
    }
    m_document = document();
    accept();
}
