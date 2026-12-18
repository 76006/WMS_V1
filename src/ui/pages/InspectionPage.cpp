#include "ui/pages/InspectionPage.h"

#include "core/SystemProfile.h"
#include "services/InspectionService.h"
#include "services/OfficeTemplateService.h"
#include "services/UserService.h"
#include "ui/widgets/ComboBoxSearch.h"
#include "ui/widgets/TableExcelExport.h"

#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QComboBox>
#include <QDateEdit>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMimeDatabase>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QSqlQuery>
#include <QSqlError>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTextEdit>
#include <QVBoxLayout>
#include <QUrl>
#include <QUuid>

#include <cmath>
#include <utility>

namespace {
enum NoticeColumn {
    NoticeRowColumn,
    NoticeMaterialColumn,
    NoticeSpecificationColumn,
    NoticeQuantityColumn,
    NoticeOrderColumn,
    NoticeBatchColumn,
    NoticeSupplierColumn,
    NoticeDeleteColumn,
    NoticeColumnCount
};

constexpr auto AutomaticBatchProperty = "automaticBatch";
constexpr auto NoticeItemIdProperty = "noticeItemId";
constexpr int MaterialSupplierRole = Qt::UserRole + 2;

QString quantityText(double value)
{
    return QString::number(value, 'g', 12);
}

QString inspectionResultText(const InspectionResultRecord &record)
{
    const double repair = qMax(0.0, record.unqualifiedQuantity - record.refundQuantity
                                    - record.undisposedQuantity);
    QString text = QStringLiteral("合格 %1，返修 %2，退款 %3")
        .arg(quantityText(record.qualifiedQuantity), quantityText(repair),
             quantityText(record.refundQuantity));
    if (record.undisposedQuantity > 0.0000001)
        text += QStringLiteral("，未登记处理方式 %1").arg(quantityText(record.undisposedQuantity));
    return text;
}

OfficeTemplateDocument noticeTemplate(const InspectionNotice &notice)
{
    OfficeTemplateDocument document;
    document.kind = OfficeFormKind::Inspection;
    document.documentNumber = notice.inspectionNumber;
    document.documentDate = notice.notificationDate;
    document.fields.insert(QStringLiteral("entrustedBy"), notice.entrustedBy);
    document.fields.insert(QStringLiteral("notificationDepartment"), notice.notificationDepartment);
    document.fields.insert(QStringLiteral("arrivalDate"), notice.arrivalDate.toString(Qt::ISODate));
    document.fields.insert(QStringLiteral("urgency"), notice.urgency);
    document.fields.insert(QStringLiteral("purchaseOrderNumber"), notice.purchaseOrderNumber);
    document.fields.insert(QStringLiteral("supplier"), notice.supplier);
    for (const InspectionNoticeLine &source : notice.lines) {
        OfficeTemplateLine line;
        line.materialCode = source.materialCode;
        line.materialName = source.materialName;
        line.specification = source.specification;
        line.quantity = source.quantity;
        line.orderNumber = source.purchaseOrderNumber;
        line.batchNo = source.batchNumber;
        line.supplier = source.supplier;
        document.lines.append(line);
    }
    return document;
}

class NoticeEditDialog final : public QDialog
{
public:
    NoticeEditDialog(QSqlDatabase database, Session session, qlonglong noticeId,
                     QWidget *parent = nullptr)
        : QDialog(parent), m_database(std::move(database)), m_session(std::move(session)),
          m_noticeId(noticeId)
    {
        setWindowTitle(noticeId > 0 ? QStringLiteral("修改材料检验通知单")
                                    : QStringLiteral("在线填写材料检验通知单"));
        resize(1280, 800);
        setMinimumSize(980, 620);
        auto *root = new QVBoxLayout(this);
        auto *heading = new QLabel(QStringLiteral("材料检验通知单"), this);
        heading->setAlignment(Qt::AlignCenter);
        heading->setStyleSheet(QStringLiteral("font-size:20px;font-weight:600;"));
        root->addWidget(heading);
        auto *form = new QFormLayout;
        form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
        m_numberLabel = new QLabel(QStringLiteral("保存时生成"), this);
        m_notificationDate = new QDateEdit(QDate::currentDate(), this);
        m_notificationDate->setCalendarPopup(true);
        m_notificationDate->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
        m_arrivalDate = new QDateEdit(QDate::currentDate(), this);
        m_arrivalDate->setCalendarPopup(true);
        m_arrivalDate->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
        m_entrusted = new QLineEdit(
            UserService::displayNameForUser(m_database, m_session.userId,
                                            m_session.displayName),
            this);
        m_department = new QLineEdit(QStringLiteral("检验部"), this);
        m_urgency = new QComboBox(this);
        m_urgency->addItem(QStringLiteral("加急（1-3天）"), QStringLiteral("EXPEDITED"));
        m_urgency->addItem(QStringLiteral("急（7天内）"), QStringLiteral("URGENT"));
        m_urgency->addItem(QStringLiteral("正常（7-15天）"), QStringLiteral("NORMAL"));
        m_urgency->setCurrentIndex(2);
        m_purchaseOrder = new QLineEdit(this);
        form->addRow(QStringLiteral("通知单号"), m_numberLabel);
        form->addRow(QStringLiteral("通知日期 *"), m_notificationDate);
        form->addRow(QStringLiteral("到货日期 *"), m_arrivalDate);
        form->addRow(QStringLiteral("委托人员 *"), m_entrusted);
        form->addRow(QStringLiteral("通知单位 *"), m_department);
        form->addRow(QStringLiteral("待检状态 *"), m_urgency);
        form->addRow(QStringLiteral("默认采购单号"), m_purchaseOrder);
        root->addLayout(form);

        auto *toolbar = new QHBoxLayout;
        toolbar->addWidget(new QLabel(QStringLiteral("送检物料明细"), this));
        toolbar->addStretch();
        auto *fullScreen = new QPushButton(QStringLiteral("全屏显示"), this);
        auto *add = new QPushButton(QStringLiteral("添加物料"), this);
        toolbar->addWidget(fullScreen);
        toolbar->addWidget(add);
        root->addLayout(toolbar);
        m_lines = new QTableWidget(0, NoticeColumnCount, this);
        m_lines->setHorizontalHeaderLabels({
            QStringLiteral("序号"), QStringLiteral("物料"), QStringLiteral("规格型号"),
            QStringLiteral("送检数量"), QStringLiteral("采购单号"), QStringLiteral("批号"),
            QStringLiteral("供应商"), QStringLiteral("操作")});
        m_lines->verticalHeader()->hide();
        m_lines->setSelectionBehavior(QAbstractItemView::SelectRows);
        m_lines->horizontalHeader()->setStretchLastSection(false);
        m_lines->setColumnWidth(NoticeMaterialColumn, 280);
        m_lines->setColumnWidth(NoticeSpecificationColumn, 210);
        // 数量直接输入，保留足够宽度显示六位小数。
        m_lines->setColumnWidth(NoticeQuantityColumn, 180);
        m_lines->setColumnWidth(NoticeOrderColumn, 150);
        m_lines->setColumnWidth(NoticeSupplierColumn, 220);
        root->addWidget(m_lines, 1);
        auto *buttons = new QDialogButtonBox(this);
        auto *preview = buttons->addButton(QStringLiteral("预览当前通知单"), QDialogButtonBox::ActionRole);
        preview->setVisible(false);
        auto *cancel = buttons->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole);
        auto *saveButton = buttons->addButton(QStringLiteral("保存通知单"), QDialogButtonBox::AcceptRole);
        saveButton->setProperty("primary", true);
        root->addWidget(buttons);
        connect(add, &QPushButton::clicked, this, [this] { addLine({}); });
        connect(fullScreen, &QPushButton::clicked, this, [this] {
            if (isMaximized()) showNormal(); else showMaximized();
        });
        connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
        connect(saveButton, &QPushButton::clicked, this, [this] { this->save(); });
        connect(preview, &QPushButton::clicked, this, [this] {
            InspectionNotice notice;
            QString error;
            if (!draftNotice(&notice, &error)) {
                QMessageBox::warning(this, QStringLiteral("通知单不完整"), error);
                return;
            }
            OfficeTemplateService::openPreview(noticeTemplate(notice), this);
        });
        connect(m_notificationDate, &QDateEdit::dateChanged, this, [this](const QDate &date) {
            if (m_noticeId > 0) return;
            InspectionService service(m_database, m_session.userId);
            QString error;
            const QString number = service.previewNextInspectionNumber(date, &error);
            m_numberLabel->setText(number.isEmpty() ? QStringLiteral("保存时生成") : number);
            regenerateAutomaticBatches();
        });
        connect(m_purchaseOrder, &QLineEdit::textChanged, this, [this](const QString &text) {
            for (int row = 0; row < m_lines->rowCount(); ++row) {
                auto *edit = qobject_cast<QLineEdit *>(m_lines->cellWidget(row, NoticeOrderColumn));
                if (edit && edit->text().trimmed().isEmpty()) edit->setPlaceholderText(text);
            }
        });
        if (m_noticeId > 0) load();
        else {
            InspectionService service(m_database, m_session.userId);
            m_numberLabel->setText(service.previewNextInspectionNumber(QDate::currentDate()));
            addLine({});
        }
    }

    bool saved() const { return m_saved; }

private:
    QComboBox *materialCombo(qlonglong selectedId)
    {
        auto *combo = new QComboBox(m_lines);
        combo->addItem(QStringLiteral("请选择物料"), qlonglong(0));
        QSqlQuery query(m_database);
        query.exec(QStringLiteral(
            "SELECT id,code,name,specification,brand "
            "FROM materials ORDER BY code COLLATE NOCASE"));
        while (query.next()) {
            combo->addItem(QStringLiteral("%1 - %2").arg(query.value(1).toString(), query.value(2).toString()),
                           query.value(0));
            combo->setItemData(combo->count() - 1, query.value(3), Qt::UserRole + 1);
            combo->setItemData(combo->count() - 1, query.value(4), MaterialSupplierRole);
        }
        ComboBoxSearch::enableContainsSearch(combo, QStringLiteral("输入物料号或名称"));
        const int selected = combo->findData(selectedId);
        if (selected >= 0) combo->setCurrentIndex(selected);
        return combo;
    }

    void addLine(const InspectionNoticeLine &line)
    {
        const int row = m_lines->rowCount();
        m_lines->insertRow(row);
        m_lines->setItem(row, NoticeRowColumn, new QTableWidgetItem(QString::number(row + 1)));
        auto *material = materialCombo(line.materialId);
        material->setProperty(NoticeItemIdProperty, line.id);
        m_lines->setCellWidget(row, NoticeMaterialColumn, material);
        auto *specification = new QTableWidgetItem(line.specification);
        specification->setFlags(specification->flags() & ~Qt::ItemIsEditable);
        m_lines->setItem(row, NoticeSpecificationColumn, specification);
        auto *quantity = new QDoubleSpinBox(m_lines);
        quantity->setButtonSymbols(QAbstractSpinBox::NoButtons);
        quantity->setDecimals(6);
        quantity->setRange(0.000001, 999999999.0);
        quantity->setValue(line.quantity > 0 ? line.quantity : 1.0);
        quantity->setMinimumWidth(170);
        quantity->setAlignment(Qt::AlignRight);
        m_lines->setCellWidget(row, NoticeQuantityColumn, quantity);
        auto *order = new QLineEdit(line.purchaseOrderNumber, m_lines);
        order->setPlaceholderText(m_purchaseOrder->text());
        m_lines->setCellWidget(row, NoticeOrderColumn, order);
        auto *batch = new QLineEdit(line.batchNumber, m_lines);
        batch->setPlaceholderText(QStringLiteral("选择批次管理物料后自动生成"));
        batch->setProperty(AutomaticBatchProperty, false);
        m_lines->setCellWidget(row, NoticeBatchColumn, batch);
        auto *supplier = new QLineEdit(line.supplier, m_lines);
        supplier->setPlaceholderText(QStringLiteral("默认取物料品牌，可手工修改"));
        supplier->setToolTip(QStringLiteral("选择物料后自动带出该物料的品牌；更换物料时会覆盖当前值"));
        m_lines->setCellWidget(row, NoticeSupplierColumn, supplier);
        auto *remove = new QPushButton(QStringLiteral("删除"), m_lines);
        m_lines->setCellWidget(row, NoticeDeleteColumn, remove);
        connect(material, qOverload<int>(&QComboBox::currentIndexChanged), this,
                [this, material, batch, supplier](int index) {
            for (int row = 0; row < m_lines->rowCount(); ++row) {
                if (m_lines->cellWidget(row, NoticeMaterialColumn) != material) continue;
                m_lines->item(row, NoticeSpecificationColumn)->setText(
                    material->itemData(index, Qt::UserRole + 1).toString());
                updateBatchForMaterial(row, material, batch);
                if (index >= 0) updateSupplierForMaterial(material, supplier);
                break;
            }
        });
        connect(batch, &QLineEdit::textEdited, this, [batch] {
            batch->setProperty(AutomaticBatchProperty, false);
        });
        connect(remove, &QPushButton::clicked, this, [this, remove] {
            for (int row = 0; row < m_lines->rowCount(); ++row) {
                if (m_lines->cellWidget(row, NoticeDeleteColumn) != remove) continue;
                m_lines->removeRow(row);
                for (int next = row; next < m_lines->rowCount(); ++next)
                    m_lines->item(next, NoticeRowColumn)->setText(QString::number(next + 1));
                break;
            }
        });
        if (line.batchNumber.trimmed().isEmpty()) {
            updateBatchForMaterial(row, material, batch);
        }
        if (line.supplier.trimmed().isEmpty() && material->currentData().toLongLong() > 0) {
            updateSupplierForMaterial(material, supplier);
        }
    }

    QString nextAutomaticBatchNumber(int excludedRow) const
    {
        const QString prefix = QStringLiteral("%1%2")
            .arg(SystemProfile::batchNumberPrefix(),
                 m_notificationDate->date().toString(QStringLiteral("yyyyMMdd")));
        const QRegularExpression pattern(
            QStringLiteral("^%1(\\d{3})$").arg(QRegularExpression::escape(prefix)),
            QRegularExpression::CaseInsensitiveOption);
        QSet<int> usedSequences;
        const auto includeNumber = [&pattern, &usedSequences](const QString &candidate) {
            const QRegularExpressionMatch match = pattern.match(candidate.trimmed());
            if (!match.hasMatch()) return;
            const int sequence = match.captured(1).toInt();
            if (sequence >= 1 && sequence <= 999) usedSequences.insert(sequence);
        };

        QSqlQuery query(m_database);
        query.prepare(QStringLiteral(
            "SELECT batch_no FROM batches WHERE UPPER(batch_no) GLOB ? "
            "UNION ALL SELECT batch_no FROM stock_balances WHERE UPPER(batch_no) GLOB ? "
            "UNION ALL SELECT batch_no FROM business_document_items WHERE UPPER(batch_no) GLOB ? "
            "UNION ALL SELECT batch_no FROM inventory_ledger WHERE UPPER(batch_no) GLOB ? "
            "UNION ALL SELECT batch_no FROM inspection_notice_items "
            "WHERE UPPER(batch_no) GLOB ? AND notice_id<>?"));
        const QString glob = prefix + QStringLiteral("[0-9][0-9][0-9]");
        for (int index = 0; index < 5; ++index) query.addBindValue(glob);
        // 编辑已保存的送检单时，数据库仍保留着保存前的旧明细。
        // 排除当前单据后，再由下方界面行决定哪些批号仍在使用。
        query.addBindValue(m_noticeId);
        if (query.exec()) {
            while (query.next()) includeNumber(query.value(0).toString());
        }

        for (int row = 0; row < m_lines->rowCount(); ++row) {
            if (row == excludedRow) continue;
            if (auto *batch = qobject_cast<QLineEdit *>(
                    m_lines->cellWidget(row, NoticeBatchColumn))) {
                includeNumber(batch->text());
            }
        }
        // 删除尚未保存的明细后，该行号码不再存在于 usedSequences，可立即重新使用。
        for (int sequence = 1; sequence <= 999; ++sequence) {
            if (!usedSequences.contains(sequence)) {
                return QStringLiteral("%1%2").arg(prefix).arg(
                    sequence, 3, 10, QLatin1Char('0'));
            }
        }
        return {};
    }

    void updateBatchForMaterial(int row, QComboBox *material, QLineEdit *batch)
    {
        if (!material || !batch) return;
        const bool hasMaterial = material->currentData().toLongLong() > 0;
        batch->setEnabled(hasMaterial);
        if (!hasMaterial) {
            if (batch->property(AutomaticBatchProperty).toBool()) batch->clear();
            batch->setProperty(AutomaticBatchProperty, false);
            batch->setPlaceholderText(QStringLiteral("选择物料后自动生成"));
            return;
        }
        if (!batch->text().trimmed().isEmpty()) return;
        const QString generated = nextAutomaticBatchNumber(row);
        if (generated.isEmpty()) {
            batch->setPlaceholderText(QStringLiteral("当日批号已用完，请手工填写"));
            batch->setEnabled(true);
            return;
        }
        batch->setText(generated);
        batch->setProperty(AutomaticBatchProperty, true);
        batch->setToolTip(QStringLiteral("系统根据通知日期自动生成，可手工修改"));
    }

    void updateSupplierForMaterial(QComboBox *material, QLineEdit *supplier)
    {
        if (!material || !supplier) return;
        supplier->setText(material->currentData().toLongLong() > 0
                              ? material->currentData(MaterialSupplierRole).toString().trimmed()
                              : QString());
    }

    void regenerateAutomaticBatches()
    {
        for (int row = 0; row < m_lines->rowCount(); ++row) {
            auto *material = qobject_cast<QComboBox *>(
                m_lines->cellWidget(row, NoticeMaterialColumn));
            auto *batch = qobject_cast<QLineEdit *>(
                m_lines->cellWidget(row, NoticeBatchColumn));
            if (!material || !batch) continue;
            if (batch->property(AutomaticBatchProperty).toBool()) {
                batch->clear();
                batch->setProperty(AutomaticBatchProperty, false);
            }
            updateBatchForMaterial(row, material, batch);
        }
    }

    InspectionNoticeDraft draft(QString *errorMessage)
    {
        // 保存前再次补齐所有空批号，避免仅依赖下拉框切换事件。
        regenerateAutomaticBatches();
        InspectionNoticeDraft value;
        value.notificationDate = m_notificationDate->date();
        value.arrivalDate = m_arrivalDate->date();
        value.entrustedBy = m_entrusted->text().trimmed();
        value.notificationDepartment = m_department->text().trimmed();
        value.urgency = m_urgency->currentData().toString();
        value.purchaseOrderNumber = m_purchaseOrder->text().trimmed();
        if (value.entrustedBy.isEmpty() || value.notificationDepartment.isEmpty()) {
            if (errorMessage) *errorMessage = QStringLiteral("委托人员和通知单位不能为空。");
            return {};
        }
        for (int row = 0; row < m_lines->rowCount(); ++row) {
            auto *material = qobject_cast<QComboBox *>(m_lines->cellWidget(row, NoticeMaterialColumn));
            auto *quantity = qobject_cast<QDoubleSpinBox *>(m_lines->cellWidget(row, NoticeQuantityColumn));
            auto *order = qobject_cast<QLineEdit *>(m_lines->cellWidget(row, NoticeOrderColumn));
            auto *batch = qobject_cast<QLineEdit *>(m_lines->cellWidget(row, NoticeBatchColumn));
            auto *supplier = qobject_cast<QLineEdit *>(m_lines->cellWidget(row, NoticeSupplierColumn));
            if (!material || material->currentData().toLongLong() <= 0 || !quantity) {
                if (errorMessage) *errorMessage = QStringLiteral("第 %1 行物料或数量无效。").arg(row + 1);
                return {};
            }
            InspectionNoticeLine line;
            line.id = material->property(NoticeItemIdProperty).toLongLong();
            line.lineNumber = row + 1;
            line.materialId = material->currentData().toLongLong();
            line.materialCode = material->currentText().section(QStringLiteral(" - "), 0, 0);
            line.materialName = material->currentText().section(QStringLiteral(" - "), 1);
            line.specification = m_lines->item(row, NoticeSpecificationColumn)->text();
            line.quantity = quantity->value();
            line.purchaseOrderNumber = order && !order->text().trimmed().isEmpty()
                ? order->text().trimmed() : value.purchaseOrderNumber;
            line.batchNumber = batch ? batch->text().trimmed() : QString();
            line.supplier = supplier ? supplier->text().trimmed() : QString();
            if (line.batchNumber.isEmpty()) {
                if (errorMessage) *errorMessage = QStringLiteral("第 %1 行批号生成失败，请重新选择物料或手工填写。")
                                                      .arg(row + 1);
                return {};
            }
            value.lines.append(line);
        }
        QStringList suppliers;
        QSet<QString> supplierKeys;
        for (const InspectionNoticeLine &line : std::as_const(value.lines)) {
            if (line.supplier.isEmpty()) continue;
            const QString key = line.supplier.toCaseFolded();
            if (supplierKeys.contains(key)) continue;
            supplierKeys.insert(key);
            suppliers.append(line.supplier);
        }
        // 单据表中的供应商字段仅保存明细汇总，用于查询和历史列表展示。
        value.supplier = suppliers.join(QStringLiteral("、"));
        if (value.lines.isEmpty() && errorMessage)
            *errorMessage = QStringLiteral("至少添加一行送检物料。");
        return value;
    }

    bool draftNotice(InspectionNotice *notice, QString *errorMessage)
    {
        const InspectionNoticeDraft value = draft(errorMessage);
        if (value.lines.isEmpty()) return false;
        InspectionNotice result;
        result.id = m_noticeId;
        result.inspectionNumber = m_numberLabel->text();
        if (result.inspectionNumber.isEmpty() || result.inspectionNumber == QStringLiteral("保存时生成"))
            result.inspectionNumber = QStringLiteral("预览号-保存时生成");
        result.notificationDate = value.notificationDate;
        result.arrivalDate = value.arrivalDate;
        result.entrustedBy = value.entrustedBy;
        result.notificationDepartment = value.notificationDepartment;
        result.urgency = value.urgency;
        result.purchaseOrderNumber = value.purchaseOrderNumber;
        result.supplier = value.supplier;
        result.lines = value.lines;
        *notice = result;
        return true;
    }

    void load()
    {
        InspectionService service(m_database, m_session.userId);
        InspectionNotice notice;
        QString error;
        if (!service.readNotice(m_noticeId, &notice, &error)) {
            QMessageBox::warning(this, QStringLiteral("读取失败"), error);
            return;
        }
        m_numberLabel->setText(notice.inspectionNumber);
        m_notificationDate->setDate(notice.notificationDate);
        m_arrivalDate->setDate(notice.arrivalDate);
        m_entrusted->setText(notice.entrustedBy);
        m_department->setText(notice.notificationDepartment);
        int index = m_urgency->findData(notice.urgency);
        if (index >= 0) m_urgency->setCurrentIndex(index);
        m_purchaseOrder->setText(notice.purchaseOrderNumber);
        for (InspectionNoticeLine line : notice.lines) {
            // 兼容旧数据：历史明细未保存供应商时，用旧单据供应商补到该明细。
            if (line.supplier.trimmed().isEmpty()) line.supplier = notice.supplier;
            addLine(line);
        }
    }

    void save()
    {
        QString error;
        const InspectionNoticeDraft value = draft(&error);
        if (value.lines.isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("通知单不完整"), error);
            return;
        }
        InspectionService service(m_database, m_session.userId);
        qlonglong id = m_noticeId;
        QString number;
        const bool ok = id > 0
            ? service.updateNotice(id, value, &number, &error)
            : service.createNotice(value, &id, &number, &error);
        if (!ok) {
            QMessageBox::warning(this, QStringLiteral("保存失败"), error);
            return;
        }
        m_noticeId = id;
        m_numberLabel->setText(number);
        InspectionNotice notice;
        if (!service.readNotice(id, &notice, &error)) {
            QMessageBox::warning(this, QStringLiteral("通知单已保存"),
                                 QStringLiteral("通知数据已保存，但读取模板数据失败：%1").arg(error));
            m_saved = true;
            accept();
            return;
        }
        QString savedPath;
        if (!OfficeTemplateService::attachToInspectionNotice(
                noticeTemplate(notice), m_database, m_session.userId, id, &savedPath, &error)) {
            QMessageBox::warning(
                this, QStringLiteral("通知单已保存，Excel未完成"),
                QStringLiteral("通知数据已经保存，但Excel通知单未能归档或写入附件：\n%1")
                    .arg(error));
        } else {
            QMessageBox::information(
                this, QStringLiteral("保存完成"),
                QStringLiteral("通知单 %1 已保存。\n\n文件：%2")
                    .arg(number, QDir::toNativeSeparators(savedPath)));
        }
        m_saved = true;
        accept();
    }

    QSqlDatabase m_database;
    Session m_session;
    qlonglong m_noticeId = 0;
    bool m_saved = false;
    QLabel *m_numberLabel = nullptr;
    QDateEdit *m_notificationDate = nullptr;
    QDateEdit *m_arrivalDate = nullptr;
    QLineEdit *m_entrusted = nullptr;
    QLineEdit *m_department = nullptr;
    QComboBox *m_urgency = nullptr;
    QLineEdit *m_purchaseOrder = nullptr;
    QTableWidget *m_lines = nullptr;
};

class ResultDialog final : public QDialog
{
public:
    ResultDialog(QSqlDatabase database, Session session, qlonglong noticeId,
                 qlonglong resultId, QWidget *parent, bool dispositionOnly = false)
        : QDialog(parent), m_database(std::move(database)), m_session(std::move(session)),
          m_noticeId(noticeId), m_resultId(resultId)
    {
        setWindowTitle(dispositionOnly ? QStringLiteral("处理上次不合格")
                       : resultId > 0 ? QStringLiteral("修改本次检验记录")
                                      : QStringLiteral("录入本次检验结果"));
        resize(1100, 620);
        auto *root = new QVBoxLayout(this);
        auto *form = new QFormLayout;
        m_date = new QDateEdit(QDate::currentDate(), this);
        m_date->setCalendarPopup(true);
        m_date->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
        m_inspector = new QLineEdit(
            UserService::displayNameForUser(m_database, m_session.userId,
                                            m_session.displayName),
            this);
        m_conclusion = new QTextEdit(this);
        m_attachment = new QLabel(QStringLiteral("尚未选择新附件"), this);
        auto *choose = new QPushButton(QStringLiteral("选择检验附件"), this);
        choose->setVisible(!dispositionOnly);
        m_date->setReadOnly(dispositionOnly);
        m_inspector->setReadOnly(dispositionOnly);
        m_conclusion->setReadOnly(dispositionOnly);
        auto *attachmentRow = new QWidget(this);
        auto *attachmentLayout = new QHBoxLayout(attachmentRow);
        attachmentLayout->setContentsMargins(0, 0, 0, 0);
        attachmentLayout->addWidget(choose);
        attachmentLayout->addWidget(m_attachment, 1);
        form->addRow(QStringLiteral("检验日期 *"), m_date);
        form->addRow(QStringLiteral("检验员 *"), m_inspector);
        form->addRow(QStringLiteral("检验说明"), m_conclusion);
        form->addRow(QStringLiteral("检验附件"), attachmentRow);
        root->addLayout(form);
        auto *quantityTitle = new QLabel(QStringLiteral("按物料填写检验数量"), this);
        quantityTitle->setStyleSheet(QStringLiteral("font-weight:600;"));
        root->addWidget(quantityTitle);
        m_results = new QTableWidget(0, 8, this);
        m_results->setHorizontalHeaderLabels({
            QStringLiteral("序号"), QStringLiteral("物料"), QStringLiteral("规格型号"),
            QStringLiteral("批号"), QStringLiteral("本次检验数量"),
            QStringLiteral("合格数量"), QStringLiteral("返修数量"), QStringLiteral("退款数量")});
        m_results->setEditTriggers(QAbstractItemView::NoEditTriggers);
        m_results->verticalHeader()->hide();
        m_results->setSelectionBehavior(QAbstractItemView::SelectRows);
        m_results->horizontalHeader()->setStretchLastSection(false);
        m_results->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
        m_results->setColumnWidth(2, 180);
        m_results->setColumnWidth(3, 120);
        m_results->setColumnWidth(4, 110);
        for (int column = 5; column < 8; ++column) m_results->setColumnWidth(column, 118);
        root->addWidget(m_results, 1);
        auto *hint = new QLabel(
            dispositionOnly
                ? QStringLiteral("请将上次检验的不合格数量分到返修和退款两栏。保存后更新原记录，返修数量继续待复检。")
                : QStringLiteral("每行合格、返修和退款数量之和须等于本次检验数量。返修部分继续待复检，退款部分结束送检。有合格品时请附检验报告。"), this);
        hint->setWordWrap(true);
        hint->setObjectName(QStringLiteral("mutedText"));
        root->addWidget(hint);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Save, this);
        buttons->button(QDialogButtonBox::Save)->setText(QStringLiteral("保存检验结果"));
        root->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(buttons, &QDialogButtonBox::accepted, this, [this] { save(); });
        connect(choose, &QPushButton::clicked, this, [this] {
            const QString path = QFileDialog::getOpenFileName(
                this, QStringLiteral("选择检验附件"), {},
                QStringLiteral("常用文件 (*.pdf *.jpg *.jpeg *.png *.doc *.docx *.xls *.xlsx);;所有文件 (*.*)"));
            if (path.isEmpty()) return;
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) {
                QMessageBox::warning(this, QStringLiteral("附件读取失败"), file.errorString());
                return;
            }
            if (file.size() > InspectionService::MaximumAttachmentBytes) {
                QMessageBox::warning(this, QStringLiteral("附件过大"), QStringLiteral("附件不能超过50 MB。"));
                return;
            }
            m_data = file.readAll();
            m_fileName = QFileInfo(path).fileName();
            m_mimeType = QMimeDatabase().mimeTypeForFile(path).name();
            m_attachment->setText(QStringLiteral("已选择：%1").arg(m_fileName));
        });
        InspectionService service(m_database, m_session.userId);
        QString error;
        QList<InspectionNoticeLine> displayLines;
        if (m_resultId > 0) {
            InspectionResultRecord record;
            if (!service.readResult(m_resultId, &record, &error)) {
                QMessageBox::warning(this, QStringLiteral("读取本次检验记录失败"), error);
                return;
            }
            m_noticeId = record.noticeId;
            m_date->setDate(record.inspectionDate);
            m_inspector->setText(record.inspectorName);
            m_conclusion->setPlainText(record.conclusion);
            if (record.attachmentId > 0)
                m_attachment->setText(dispositionOnly ? QStringLiteral("已有检验附件")
                                                     : QStringLiteral("本次检验已有附件，可选择新文件替换"));
            displayLines = record.lines;
        } else {
            InspectionNotice notice;
            if (!service.readNotice(m_noticeId, &notice, &error)) {
                QMessageBox::warning(this, QStringLiteral("读取送检通知失败"), error);
                return;
            }
            for (InspectionNoticeLine line : std::as_const(notice.lines)) {
                const bool inspected = line.qualifiedQuantity > 0.0000001
                    || line.unqualifiedQuantity > 0.0000001;
                line.quantity = inspected ? line.unqualifiedQuantity - line.refundQuantity : line.quantity;
                if (line.quantity <= 0.0000001) continue;
                line.qualifiedQuantity = line.quantity;
                line.unqualifiedQuantity = 0.0;
                line.refundQuantity = 0.0;
                line.dispositionPending = false;
                displayLines.append(line);
            }
        }
        for (const InspectionNoticeLine &line : std::as_const(displayLines)) {
            const int row = m_results->rowCount();
            m_results->insertRow(row);
            auto *number = new QTableWidgetItem(QString::number(line.lineNumber));
            number->setData(Qt::UserRole, line.id);
            m_results->setItem(row, 0, number);
            m_results->setItem(row, 1, new QTableWidgetItem(
                QStringLiteral("%1 - %2").arg(line.materialCode, line.materialName)));
            m_results->setItem(row, 2, new QTableWidgetItem(line.specification));
            m_results->setItem(row, 3, new QTableWidgetItem(line.batchNumber));
            auto *total = new QTableWidgetItem(quantityText(line.quantity));
            total->setData(Qt::UserRole, line.quantity);
            m_results->setItem(row, 4, total);
            auto *qualified = quantitySpin(line.quantity, 0.0);
            qualified->setValue(line.qualifiedQuantity);
            qualified->setReadOnly(dispositionOnly);
            const double maximum = dispositionOnly ? line.unqualifiedQuantity : line.quantity;
            auto *repair = quantitySpin(maximum, 0.0);
            auto *refund = quantitySpin(maximum, 0.0);
            repair->setValue(line.dispositionPending ? 0.0 : line.unqualifiedQuantity - line.refundQuantity);
            refund->setValue(line.refundQuantity);
            m_results->setCellWidget(row, 5, qualified);
            m_results->setCellWidget(row, 6, repair);
            m_results->setCellWidget(row, 7, refund);
        }
    }

    bool saved() const { return m_saved; }

private:
    QDoubleSpinBox *quantitySpin(double maximum, double minimum)
    {
        auto *spin = new QDoubleSpinBox(m_results);
        spin->setButtonSymbols(QAbstractSpinBox::NoButtons);
        spin->setDecimals(6);
        spin->setRange(qMax(0.0, minimum), qMax(minimum, maximum));
        spin->setAlignment(Qt::AlignRight);
        return spin;
    }

    void save()
    {
        InspectionNoticeResult value;
        value.inspectionDate = m_date->date();
        value.inspectorName = m_inspector->text().trimmed();
        value.conclusion = m_conclusion->toPlainText().trimmed();
        value.attachmentFileName = m_fileName;
        value.attachmentMimeType = m_mimeType;
        value.attachmentData = m_data;
        for (int row = 0; row < m_results->rowCount(); ++row) {
            auto *qualified = qobject_cast<QDoubleSpinBox *>(m_results->cellWidget(row, 5));
            auto *repair = qobject_cast<QDoubleSpinBox *>(m_results->cellWidget(row, 6));
            auto *refund = qobject_cast<QDoubleSpinBox *>(m_results->cellWidget(row, 7));
            InspectionNoticeLineResult line;
            line.itemId = m_results->item(row, 0)->data(Qt::UserRole).toLongLong();
            line.qualifiedQuantity = qualified->value();
            line.refundQuantity = refund->value();
            line.unqualifiedQuantity = repair->value() + line.refundQuantity;
            const double total = m_results->item(row, 4)->data(Qt::UserRole).toDouble();
            if (std::abs(line.qualifiedQuantity + line.unqualifiedQuantity - total) > 0.0000001) {
                QMessageBox::warning(this, QStringLiteral("请核对检验数量"),
                    QStringLiteral("第 %1 行的合格、返修和退款数量之和须等于 %2。")
                        .arg(m_results->item(row, 0)->text(), quantityText(total)));
                repair->setFocus();
                return;
            }
            value.lines.append(line);
        }
        InspectionService service(m_database, m_session.userId);
        QString error;
        const bool ok = m_resultId > 0
            ? service.updateResult(m_resultId, value, &error)
            : service.recordResult(m_noticeId, value, &error);
        if (!ok) {
            QMessageBox::warning(this, QStringLiteral("保存检验结果失败"), error);
            return;
        }
        m_saved = true;
        accept();
    }

    QSqlDatabase m_database;
    Session m_session;
    qlonglong m_noticeId = 0;
    qlonglong m_resultId = 0;
    bool m_saved = false;
    QDateEdit *m_date = nullptr;
    QLineEdit *m_inspector = nullptr;
    QTableWidget *m_results = nullptr;
    QTextEdit *m_conclusion = nullptr;
    QLabel *m_attachment = nullptr;
    QString m_fileName;
    QString m_mimeType;
    QByteArray m_data;
};
}

InspectionPage::InspectionPage(QSqlDatabase database, Session session, QWidget *parent)
    : QWidget(parent), m_database(std::move(database)), m_session(std::move(session))
{
    setObjectName(QStringLiteral("pageRoot"));
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(20, 20, 20, 20);
    root->setSpacing(12);
    auto *panel = new QFrame(this);
    panel->setObjectName(QStringLiteral("panel"));
    auto *layout = new QVBoxLayout(panel);
    auto *toolbar = new QHBoxLayout;
    auto *title = new QLabel(QStringLiteral("材料检验通知与在检管理"), panel);
    title->setStyleSheet(QStringLiteral("font-size:17px;font-weight:600;"));
    m_searchEdit = new QLineEdit(panel);
    m_searchEdit->setPlaceholderText(QStringLiteral("按通知单号、采购单号、供应商或委托人检索"));
    auto *search = new QPushButton(QStringLiteral("查询"), panel);
    auto *create = new QPushButton(QStringLiteral("在线填写检验通知单"), panel);
    create->setProperty("primary", true);
    toolbar->addWidget(title);
    toolbar->addStretch();
    toolbar->addWidget(m_searchEdit, 1);
    toolbar->addWidget(search);
    toolbar->addWidget(create);
    layout->addLayout(toolbar);

    auto *pendingToolbar = new QHBoxLayout;
    pendingToolbar->addWidget(new QLabel(QStringLiteral("在检列表"), panel));
    pendingToolbar->addStretch();
    m_editPendingButton = new QPushButton(QStringLiteral("修改通知单"), panel);
    m_recordResultButton = new QPushButton(QStringLiteral("录入本次检验结果"), panel);
    auto *processFailed = new QPushButton(QStringLiteral("处理上次不合格"), panel);
    processFailed->setToolTip(QStringLiteral("在上次检验记录中登记返修、退款数量"));
    auto *openPendingNotice = new QPushButton(QStringLiteral("打开通知单Excel"), panel);
    auto *cancelPendingNotice = new QPushButton(QStringLiteral("撤销通知单"), panel);
    cancelPendingNotice->setProperty("danger", true);
    auto *fullScreenPending = new QPushButton(QStringLiteral("全屏显示"), panel);
    openPendingNotice->setVisible(false);
    pendingToolbar->addWidget(m_editPendingButton);
    pendingToolbar->addWidget(m_recordResultButton);
    pendingToolbar->addWidget(processFailed);
    pendingToolbar->addWidget(openPendingNotice);
    pendingToolbar->addWidget(cancelPendingNotice);
    pendingToolbar->addWidget(fullScreenPending);
    layout->addLayout(pendingToolbar);
    m_pendingTable = new QTableWidget(0, 12, panel);
    m_pendingTable->setProperty("excelExportTitle", QStringLiteral("在检列表"));
    m_pendingTable->setHorizontalHeaderLabels({
        QStringLiteral("序号"), QStringLiteral("通知单号"), QStringLiteral("通知日期"),
        QStringLiteral("到货日期"), QStringLiteral("委托人员"), QStringLiteral("通知单位"),
        QStringLiteral("供应商"), QStringLiteral("明细数"), QStringLiteral("送检数量"),
        QStringLiteral("合格数量"), QStringLiteral("退款数量"), QStringLiteral("检验进度")});
    m_pendingTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_pendingTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_pendingTable->horizontalHeader()->setStretchLastSection(true);
    layout->addWidget(m_pendingTable, 1);

    auto *historyToolbar = new QHBoxLayout;
    historyToolbar->addWidget(new QLabel(QStringLiteral("分次检验记录"), panel));
    historyToolbar->addStretch();
    m_viewHistoryButton = new QPushButton(QStringLiteral("查看/修改通知单"), panel);
    auto *historyResult = new QPushButton(QStringLiteral("修改本次检验"), panel);
    auto *openHistoryNotice = new QPushButton(QStringLiteral("打开通知单Excel"), panel);
    auto *openInspectionAttachment = new QPushButton(QStringLiteral("打开检验附件"), panel);
    auto *cancelHistoryNotice = new QPushButton(QStringLiteral("撤销通知单"), panel);
    cancelHistoryNotice->setProperty("danger", true);
    auto *fullScreenHistory = new QPushButton(QStringLiteral("全屏显示"), panel);
    openHistoryNotice->setVisible(false);
    openInspectionAttachment->setVisible(false);
    historyToolbar->addWidget(m_viewHistoryButton);
    historyToolbar->addWidget(historyResult);
    historyToolbar->addWidget(openHistoryNotice);
    historyToolbar->addWidget(openInspectionAttachment);
    historyToolbar->addWidget(cancelHistoryNotice);
    historyToolbar->addWidget(fullScreenHistory);
    layout->addLayout(historyToolbar);
    m_historyTable = new QTableWidget(0, 11, panel);
    m_historyTable->setProperty("excelExportTitle", QStringLiteral("分次检验记录"));
    m_historyTable->setHorizontalHeaderLabels({
        QStringLiteral("序号"), QStringLiteral("通知单号"), QStringLiteral("检验次数"),
        QStringLiteral("通知日期"), QStringLiteral("采购单号"), QStringLiteral("供应商"),
        QStringLiteral("检验日期"), QStringLiteral("检验员"), QStringLiteral("本次检验结果"),
        QStringLiteral("检验说明"), QStringLiteral("明细数")});
    m_historyTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_historyTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_historyTable->horizontalHeader()->setStretchLastSection(true);
    layout->addWidget(m_historyTable, 1);
    root->addWidget(panel, 1);

    connect(create, &QPushButton::clicked, this, &InspectionPage::createNotice);
    connect(search, &QPushButton::clicked, this, &InspectionPage::refreshNotices);
    connect(m_searchEdit, &QLineEdit::returnPressed, this, &InspectionPage::refreshNotices);
    connect(m_editPendingButton, &QPushButton::clicked, this, &InspectionPage::editPendingNotice);
    connect(m_recordResultButton, &QPushButton::clicked, this, &InspectionPage::recordInspectionResult);
    connect(processFailed, &QPushButton::clicked, this, &InspectionPage::editPendingDisposition);
    connect(m_viewHistoryButton, &QPushButton::clicked, this, &InspectionPage::viewHistoryNotice);
    connect(historyResult, &QPushButton::clicked, this, &InspectionPage::editHistoryResult);
    connect(cancelPendingNotice, &QPushButton::clicked, this,
            [this] { cancelSelectedNotice(m_pendingTable); });
    connect(cancelHistoryNotice, &QPushButton::clicked, this,
            [this] { cancelSelectedNotice(m_historyTable); });
    const auto openNoticeFile = [this](QTableWidget *table, bool templateFile) {
        const qlonglong id = selectedNoticeId(table);
        if (id <= 0) {
            QMessageBox::information(activeDialogParent(), QStringLiteral("请选择通知单"),
                                     QStringLiteral("请先选择一条送检通知单。"));
            return;
        }
        QSqlQuery query(m_database);
        query.prepare(templateFile
            ? QStringLiteral(
                "SELECT a.original_file_name,a.file_data FROM inspection_notices n "
                "JOIN attachments a ON a.id=n.template_file_attachment_id "
                "WHERE n.id=? AND a.is_deleted=0")
            : QStringLiteral(
                "SELECT a.original_file_name,a.file_data FROM inspection_notices n "
                "JOIN attachments a ON a.id=n.inspection_attachment_id "
                "WHERE n.id=? AND a.is_deleted=0"));
        query.addBindValue(id);
        if (!query.exec() || !query.next()) {
            QMessageBox::information(activeDialogParent(), QStringLiteral("没有可打开的文件"),
                                     templateFile ? QStringLiteral("该通知单Excel尚未成功保存。")
                                                  : QStringLiteral("该通知单尚未上传检验附件。"));
            return;
        }
        const QString name = QFileInfo(query.value(0).toString()).fileName();
        const QByteArray data = query.value(1).toByteArray();
        const QString directory = SystemProfile::temporaryPath(QStringLiteral("inspection-files"));
        QDir().mkpath(directory);
        const QString path = QDir(directory).filePath(
            QStringLiteral("%1_%2").arg(QUuid::createUuid().toString(QUuid::WithoutBraces), name));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) {
            QMessageBox::warning(activeDialogParent(), QStringLiteral("打开失败"), file.errorString());
            return;
        }
        file.close();
        OfficeTemplateService::openFileWithApplicationChoice(path, activeDialogParent());
    };
    const auto openResultAttachment = [this] {
        const qlonglong resultId = selectedResultId(m_historyTable);
        if (resultId <= 0) {
            QMessageBox::information(activeDialogParent(), QStringLiteral("请选择检验记录"),
                                     QStringLiteral("请先选择一次具体的检验记录。"));
            return;
        }
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral(
            "SELECT a.original_file_name,a.file_data FROM inspection_results r "
            "JOIN attachments a ON a.id=r.attachment_id "
            "WHERE r.id=? AND a.is_deleted=0"));
        query.addBindValue(resultId);
        if (!query.exec() || !query.next()) {
            QMessageBox::information(activeDialogParent(), QStringLiteral("没有可打开的文件"),
                                     QStringLiteral("该次检验没有上传附件。"));
            return;
        }
        const QString name = QFileInfo(query.value(0).toString()).fileName();
        const QByteArray data = query.value(1).toByteArray();
        const QString directory = SystemProfile::temporaryPath(QStringLiteral("inspection-files"));
        QDir().mkpath(directory);
        const QString path = QDir(directory).filePath(
            QStringLiteral("%1_%2").arg(QUuid::createUuid().toString(QUuid::WithoutBraces), name));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) {
            QMessageBox::warning(activeDialogParent(), QStringLiteral("打开失败"), file.errorString());
            return;
        }
        file.close();
        OfficeTemplateService::openFileWithApplicationChoice(path, activeDialogParent());
    };
    connect(openPendingNotice, &QPushButton::clicked, this,
            [openNoticeFile, this] { openNoticeFile(m_pendingTable, true); });
    connect(openHistoryNotice, &QPushButton::clicked, this,
            [openNoticeFile, this] { openNoticeFile(m_historyTable, true); });
    connect(openInspectionAttachment, &QPushButton::clicked, this,
            openResultAttachment);
    connect(fullScreenPending, &QPushButton::clicked, this, [this, openNoticeFile] {
        TableExcelExport::fullScreenTable(m_pendingTable, QStringLiteral("全部在检通知单"), this,
            [this] { refreshNotices(); }, {
                {QStringLiteral("修改通知单"), [this] { editPendingNotice(); }},
                {QStringLiteral("录入本次检验结果"), [this] { recordInspectionResult(); }},
                {QStringLiteral("处理上次不合格"), [this] { editPendingDisposition(); }},
                {QStringLiteral("撤销通知单"), [this] { cancelSelectedNotice(m_pendingTable); }, true},
                {QStringLiteral("打开通知单Excel"), [this, openNoticeFile] { openNoticeFile(m_pendingTable, true); }}
            });
    });
    connect(fullScreenHistory, &QPushButton::clicked, this, [this, openNoticeFile, openResultAttachment] {
        TableExcelExport::fullScreenTable(m_historyTable, QStringLiteral("全部分次检验记录"), this,
            [this] { refreshNotices(); }, {
                {QStringLiteral("查看/修改通知单"), [this] { viewHistoryNotice(); }},
                {QStringLiteral("修改本次检验"), [this] { editHistoryResult(); }},
                {QStringLiteral("撤销通知单"), [this] { cancelSelectedNotice(m_historyTable); }, true},
                {QStringLiteral("打开通知单Excel"), [this, openNoticeFile] { openNoticeFile(m_historyTable, true); }},
                {QStringLiteral("打开本次检验附件"), openResultAttachment}
            });
    });
    connect(m_pendingTable, &QTableWidget::cellDoubleClicked, this,
            [this](int, int) { editPendingNotice(); });
    connect(m_historyTable, &QTableWidget::cellDoubleClicked, this,
            [this](int, int) { editHistoryResult(); });
    refreshNotices();
}

void InspectionPage::refreshReferenceData()
{
    refreshNotices();
}

qlonglong InspectionPage::selectedNoticeId(QTableWidget *table) const
{
    if (!table || table->currentRow() < 0 || !table->item(table->currentRow(), 0)) return 0;
    if (table->isRowHidden(table->currentRow()) || table->selectedItems().isEmpty()) return 0;
    return table->item(table->currentRow(), 0)->data(Qt::UserRole).toLongLong();
}

qlonglong InspectionPage::selectedResultId(QTableWidget *table) const
{
    if (!table || table->currentRow() < 0 || !table->item(table->currentRow(), 0)) return 0;
    if (table->isRowHidden(table->currentRow()) || table->selectedItems().isEmpty()) return 0;
    return table->item(table->currentRow(), 0)->data(Qt::UserRole + 1).toLongLong();
}

QWidget *InspectionPage::activeDialogParent()
{
    for (QTableWidget *table : {m_pendingTable, m_historyTable}) {
        if (table && table->property("tableFullScreenActive").toBool()) return table->window();
    }
    return this;
}

bool InspectionPage::editNotice(qlonglong noticeId)
{
    NoticeEditDialog dialog(m_database, m_session, noticeId, activeDialogParent());
    dialog.exec();
    if (!dialog.saved()) return false;
    refreshNotices();
    emit inspectionChanged();
    return true;
}

void InspectionPage::createNotice()
{
    editNotice();
}

void InspectionPage::editPendingNotice()
{
    const qlonglong id = selectedNoticeId(m_pendingTable);
    if (id <= 0) {
        QMessageBox::information(activeDialogParent(), QStringLiteral("请选择通知单"), QStringLiteral("请先选择一条在检通知单。"));
        return;
    }
    editNotice(id);
}

void InspectionPage::viewHistoryNotice()
{
    const qlonglong id = selectedNoticeId(m_historyTable);
    if (id <= 0) {
        QMessageBox::information(activeDialogParent(), QStringLiteral("请选择通知单"), QStringLiteral("请先选择一条历史通知单。"));
        return;
    }
    editNotice(id);
}

void InspectionPage::recordInspectionResult()
{
    const qlonglong id = selectedNoticeId(m_pendingTable);
    if (id <= 0) {
        QMessageBox::information(activeDialogParent(), QStringLiteral("请选择通知单"), QStringLiteral("请先选择一条在检通知单。"));
        return;
    }
    openResult(id, 0);
}

void InspectionPage::editPendingDisposition()
{
    const qlonglong noticeId = selectedNoticeId(m_pendingTable);
    if (noticeId <= 0) {
        QMessageBox::information(activeDialogParent(), QStringLiteral("请选择通知单"),
                                 QStringLiteral("请先选择一条在检通知单。"));
        return;
    }
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT r.id FROM inspection_results r JOIN inspection_notices n ON n.id=r.notice_id "
        "WHERE n.id=? AND n.status='PENDING' AND EXISTS (SELECT 1 FROM inspection_notice_items i "
        "WHERE i.notice_id=n.id AND i.unqualified_quantity-i.refund_quantity>0.0000001) "
        "ORDER BY r.sequence_no DESC LIMIT 1"));
    query.addBindValue(noticeId);
    if (!query.exec()) {
        QMessageBox::warning(activeDialogParent(), QStringLiteral("读取上次检验失败"),
                             query.lastError().text());
        return;
    }
    if (!query.next()) {
        QMessageBox::information(activeDialogParent(), QStringLiteral("没有待处理的不合格品"),
                                 QStringLiteral("该通知单没有待处理的不合格数量。"));
        return;
    }
    const qlonglong resultId = query.value(0).toLongLong();
    query.finish();
    openResult(noticeId, resultId, true);
}

void InspectionPage::editHistoryResult()
{
    const qlonglong noticeId = selectedNoticeId(m_historyTable);
    const qlonglong resultId = selectedResultId(m_historyTable);
    if (noticeId <= 0 || resultId <= 0) {
        QMessageBox::information(activeDialogParent(), QStringLiteral("请选择检验记录"),
                                 QStringLiteral("请先选择一次具体的检验记录。"));
        return;
    }
    openResult(noticeId, resultId);
}

void InspectionPage::openResult(qlonglong noticeId, qlonglong resultId, bool dispositionOnly)
{
    ResultDialog dialog(m_database, m_session, noticeId, resultId, activeDialogParent(), dispositionOnly);
    dialog.exec();
    if (dialog.saved()) {
        refreshNotices();
        emit inspectionChanged();
    }
}

void InspectionPage::cancelSelectedNotice(QTableWidget *table)
{
    const qlonglong noticeId = selectedNoticeId(table);
    if (noticeId <= 0) {
        QMessageBox::information(activeDialogParent(), QStringLiteral("请选择通知单"),
                                 QStringLiteral("请先选择一条送检通知单。"));
        return;
    }
    if (!m_session.canManageWarehouse()) {
        QMessageBox::warning(activeDialogParent(), QStringLiteral("没有权限"),
                             QStringLiteral("当前账号没有撤销送检通知单的权限。"));
        return;
    }
    InspectionService service(m_database, m_session.userId);
    InspectionNotice notice;
    QString error;
    if (!service.readNotice(noticeId, &notice, &error)) {
        QMessageBox::warning(activeDialogParent(), QStringLiteral("无法撤销"), error);
        return;
    }
    if (!m_session.isAdministrator() && notice.createdBy != m_session.userId) {
        QMessageBox::warning(activeDialogParent(), QStringLiteral("无法撤销"),
                             QStringLiteral("只有管理员或通知单创建人可以撤销。"));
        return;
    }
    if (notice.status == QStringLiteral("CANCELLED")) {
        QMessageBox::information(activeDialogParent(), QStringLiteral("无需撤销"),
                                 QStringLiteral("该通知单已经撤销。"));
        return;
    }
    if (notice.linkedDocumentId > 0 || notice.status == QStringLiteral("USED")) {
        QMessageBox::warning(activeDialogParent(), QStringLiteral("请先撤销入库单"),
                             QStringLiteral("该通知单已经关联入库单。请先在入库历史中撤销对应入库单，"
                                            "库存同步完成后再撤销本通知单。"));
        return;
    }
    bool accepted = false;
    const QString reason = QInputDialog::getMultiLineText(
        activeDialogParent(), QStringLiteral("撤销送检通知单"),
        QStringLiteral("请输入撤销原因（必填）："), QString(), &accepted).trimmed();
    if (!accepted) return;
    if (reason.isEmpty()) {
        QMessageBox::information(activeDialogParent(), QStringLiteral("请填写原因"),
                                 QStringLiteral("撤销原因不能为空。"));
        return;
    }
    if (QMessageBox::question(activeDialogParent(), QStringLiteral("确认撤销"),
            QStringLiteral("确定撤销送检通知单 %1 吗？").arg(notice.inspectionNumber),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    if (!service.cancelNotice(noticeId, reason, &error)) {
        QMessageBox::warning(activeDialogParent(), QStringLiteral("撤销失败"), error);
        return;
    }

    QString archivedPath;
    QString fileWarning;
    QString sourcePath = notice.archivePath.trimmed();
    if (SystemProfile::isNetworkClient()) {
        // A server record may contain a path from another PC or an older client.
        // Only move this client's own isolated archive when cancelling a notice.
        OfficeTemplateDocument archivedNotice;
        archivedNotice.kind = OfficeFormKind::Inspection;
        archivedNotice.documentNumber = notice.inspectionNumber;
        sourcePath = OfficeTemplateService::archiveFilePath(archivedNotice);
    }
    if (!sourcePath.isEmpty() && QFileInfo::exists(sourcePath)) {
        const QFileInfo sourceInfo(sourcePath);
        QDir cancelledDir(sourceInfo.dir().filePath(QStringLiteral("已撤销")));
        if ((!cancelledDir.exists() && !sourceInfo.dir().mkpath(QStringLiteral("已撤销")))) {
            fileWarning = QStringLiteral("无法创建撤销归档目录：%1")
                              .arg(QDir::toNativeSeparators(cancelledDir.path()));
        } else {
            QString targetPath = cancelledDir.filePath(
                QStringLiteral("已撤销-%1").arg(sourceInfo.fileName()));
            if (QFileInfo::exists(targetPath)) {
                targetPath = cancelledDir.filePath(QStringLiteral("已撤销-%1-%2.%3")
                    .arg(sourceInfo.completeBaseName(),
                         QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")),
                         sourceInfo.suffix()));
            }
            if (QFile::rename(sourcePath, targetPath))
                archivedPath = QDir::toNativeSeparators(targetPath);
            else
                fileWarning = QStringLiteral("通知单文件可能正被占用，暂时无法移动：%1")
                                  .arg(QDir::toNativeSeparators(sourcePath));
        }
    }
    refreshNotices();
    emit inspectionChanged();
    QString message = QStringLiteral("送检通知单 %1 已撤销，相关附件已从有效文件中隐藏。")
                          .arg(notice.inspectionNumber);
    if (!archivedPath.isEmpty()) message += QStringLiteral("\n\n文件已移至：\n%1").arg(archivedPath);
    if (!fileWarning.isEmpty()) message += QStringLiteral("\n\n文件提示：%1").arg(fileWarning);
    QMessageBox::information(activeDialogParent(), QStringLiteral("撤销完成"), message);
}

void InspectionPage::populatePendingTable()
{
    QTableWidget *table = m_pendingTable;
    table->setRowCount(0);
    InspectionService service(m_database, m_session.userId);
    QList<InspectionNotice> notices;
    QString error;
    const QString keyword = table->property("tableFullScreenActive").toBool() ? QString() : m_searchEdit->text();
    if (!service.listNotices({QStringLiteral("PENDING")}, keyword, &notices, &error)) {
        QMessageBox::warning(activeDialogParent(), QStringLiteral("查询送检通知失败"), error);
        return;
    }
    for (const InspectionNotice &notice : std::as_const(notices)) {
        const int row = table->rowCount();
        table->insertRow(row);
        const double uninspected = notice.totalQuantity - notice.qualifiedQuantity - notice.unqualifiedQuantity;
        const double openFailures = notice.unqualifiedQuantity - notice.refundQuantity;
        QStringList progress;
        if (uninspected > 0.0000001)
            progress << QStringLiteral("待初检 %1").arg(quantityText(uninspected));
        if (openFailures > 0.0000001)
            progress << QStringLiteral("待复检 %1").arg(quantityText(openFailures));
        const QStringList values = {
            QString::number(row + 1), notice.inspectionNumber,
            notice.notificationDate.toString(Qt::ISODate), notice.arrivalDate.toString(Qt::ISODate),
            notice.entrustedBy, notice.notificationDepartment, notice.supplier,
            QString::number(notice.lineCount), quantityText(notice.totalQuantity),
            quantityText(notice.qualifiedQuantity), quantityText(notice.refundQuantity),
            progress.join(QStringLiteral("，"))};
        for (int column = 0; column < values.size(); ++column) {
            auto *item = new QTableWidgetItem(values.at(column));
            item->setData(Qt::UserRole, notice.id);
            table->setItem(row, column, item);
        }
    }
    table->resizeColumnsToContents();
    if (table->rowCount() > 0) table->selectRow(0);
}

void InspectionPage::populateResultHistory()
{
    m_historyTable->setRowCount(0);
    InspectionService service(m_database, m_session.userId);
    QList<InspectionResultRecord> records;
    QString error;
    const QString keyword = m_historyTable->property("tableFullScreenActive").toBool()
        ? QString() : m_searchEdit->text();
    if (!service.listResults(keyword, &records, &error)) {
        QMessageBox::warning(activeDialogParent(), QStringLiteral("查询分次检验记录失败"), error);
        return;
    }
    for (const InspectionResultRecord &record : std::as_const(records)) {
        const int row = m_historyTable->rowCount();
        m_historyTable->insertRow(row);
        const QStringList values = {
            QString::number(row + 1), record.inspectionNumber,
            QStringLiteral("第%1次").arg(record.sequenceNumber),
            record.notificationDate.toString(Qt::ISODate), record.purchaseOrderNumber,
            record.supplier, record.inspectionDate.toString(Qt::ISODate),
            record.inspectorName,
            inspectionResultText(record),
            record.conclusion, QString::number(record.lineCount)};
        for (int column = 0; column < values.size(); ++column) {
            auto *item = new QTableWidgetItem(values.at(column));
            item->setData(Qt::UserRole, record.noticeId);
            item->setData(Qt::UserRole + 1, record.id);
            m_historyTable->setItem(row, column, item);
        }
    }
    m_historyTable->resizeColumnsToContents();
    if (m_historyTable->rowCount() > 0) m_historyTable->selectRow(0);
}

void InspectionPage::refreshNotices()
{
    populatePendingTable();
    populateResultHistory();
}
