#include "ui/widgets/StockLineTable.h"

#include "core/SystemProfile.h"
#include "core/IssueDepartment.h"

#include "ui/widgets/ComboBoxSearch.h"

#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QBoxLayout>
#include <QComboBox>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QSignalBlocker>
#include <QSqlQuery>
#include <QTableWidget>
#include <QTextEdit>
#include <QVBoxLayout>

#include <cmath>
#include <utility>

namespace {
constexpr int RequireBatchRole = Qt::UserRole + 1;
constexpr int RequireSerialRole = Qt::UserRole + 2;
constexpr int DefaultWarehouseRole = Qt::UserRole + 3;
constexpr int DefaultLocationRole = Qt::UserRole + 4;
constexpr int UnitUsageRole = Qt::UserRole + 5;
constexpr int MaterialColumn = 0;
constexpr int WarehouseColumn = 1;
constexpr int LocationColumn = 2;
constexpr int BatchColumn = 3;
constexpr int AvailableColumn = 4;
constexpr int UnitUsageColumn = 5;
constexpr int OrderedColumn = 6;
constexpr int QuantityColumn = 7;
constexpr int GiftColumn = 8;
constexpr int ExternalDispatchColumn = 9;
constexpr int SecondaryDispatchColumn = 10;
constexpr int LossMarkedColumn = 11;
constexpr int ReturnToStockColumn = 12;
constexpr int LineNotesColumn = 13;
constexpr int SerialColumn = 14;
constexpr int ActionColumn = 15;
constexpr double QuantityTolerance = 0.0000001;
constexpr int BatchColumnWidth = 170;
constexpr auto AutomaticBatchProperty = "automaticBatch";
constexpr auto ManualIssueQuantityProperty = "manualIssueQuantity";
constexpr auto ApplyingAutomaticBatchProperty = "applyingAutomaticBatch";

// 物料必须由用户显式选择：占位项使用 0 作为数据，物料主键从 1 开始。
qlonglong selectedMaterialId(const QComboBox *material)
{
    if (!material) return 0;
    const QVariant data = material->currentData();
    if (!data.isValid()) return 0;
    const qlonglong id = data.toLongLong();
    return id > 0 ? id : 0;
}

// 可编辑下拉框可能只输入了文字而没有真正选中物料，这类行不能当作空行忽略。
bool hasMaterialText(const QComboBox *material)
{
    if (!material) return false;
    const QString text = material->currentText().trimmed();
    return !text.isEmpty() && text != QStringLiteral("请选择物料");
}

int departmentPriority(const QString &issueType, const QString &assignedType, const QString &name)
{
    if (!assignedType.isEmpty()) return assignedType == issueType ? 3 : 0;
    QString department = receivingDepartment(issueType);
    if (department.endsWith(QStringLiteral("部"))) department.chop(1);
    if (name.contains(department)) return 2;
    if (issueType == QStringLiteral("SHLL") && name.contains(QStringLiteral("维修"))) return 1;
    if (issueType == QStringLiteral("SCLL") &&
        (name.contains(QStringLiteral("原材料")) || name.contains(QStringLiteral("原料")))) return 1;
    return 0;
}
}

StockLineTable::StockLineTable(QSqlDatabase database, Mode mode, QWidget *parent)
    : QWidget(parent), m_database(std::move(database)), m_mode(mode),
      m_purchaseMode(mode == Mode::Inbound)
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(8);
    m_toolbarLayout = new QHBoxLayout;
    auto *hint = new QLabel(m_mode == Mode::Inbound
                                ? QStringLiteral("逐行选择入库物料、目标库位、批号和数量")
                                : QStringLiteral("逐行选择出库物料、库存批次和数量"), this);
    hint->setObjectName(QStringLiteral("mutedText"));
    auto *addButton = new QPushButton(QStringLiteral("添加物料"), this);
    addButton->setProperty("primary", true);
    m_importProductionBomButton = new QPushButton(QStringLiteral("一键导入BOM用料"), this);
    m_importProductionBomButton->setVisible(false);
    m_importProductionBomButton->setToolTip(
        QStringLiteral("按本次台数带入所选生产阶段的用料，可逐行调整实领数量"));
    m_fullScreenButton = new QPushButton(QStringLiteral("全屏显示"), this);
    m_fullScreenButton->setToolTip(QStringLiteral("全屏显示物料明细表，按 Esc 可退出"));
    m_toolbarLayout->addWidget(hint);
    m_toolbarLayout->addStretch();
    m_toolbarLayout->addWidget(m_fullScreenButton);
    m_toolbarLayout->addWidget(addButton);
    m_toolbarLayout->addWidget(m_importProductionBomButton);
    root->addLayout(m_toolbarLayout);

    m_table = new QTableWidget(0, 16, this);
    m_table->setHorizontalHeaderLabels({QStringLiteral("物料"), QStringLiteral("仓库"),
                                        QStringLiteral("库位"),
                                        m_mode == Mode::Inbound ? QStringLiteral("批号")
                                                                : QStringLiteral("批次"),
                                        QStringLiteral("当前库存"),
                                        QStringLiteral("单台用量"),
                                        QStringLiteral("采购数量"),
                                        m_mode == Mode::Inbound ? QStringLiteral("入库数量")
                                                                : QStringLiteral("出库数量"),
                                        QStringLiteral("其中赠送"),
                                        QStringLiteral("外发"),
                                        QStringLiteral("二次外发"),
                                        QStringLiteral("损耗"),
                                        QStringLiteral("退库"),
                                        QStringLiteral("备注"),
                                        QStringLiteral("SN"), QStringLiteral("操作")});
    // 使用垂直表头显示行序号，不占用业务列，避免改变现有列索引和提交逻辑。
    m_table->verticalHeader()->setVisible(true);
    m_table->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    m_table->verticalHeader()->setDefaultSectionSize(36);
    m_table->verticalHeader()->setDefaultAlignment(Qt::AlignCenter);
    m_table->verticalHeader()->setFixedWidth(48);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setAlternatingRowColors(true);
    m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    // “物料”列不能使用 Stretch：其余内容较宽时 Stretch 会被压缩到几乎不可见。
    // 使用可调列宽并提供足够的初始宽度，超出页面宽度时通过横向滚动查看全部列。
    m_table->horizontalHeader()->setSectionResizeMode(MaterialColumn, QHeaderView::Interactive);
    m_table->setColumnWidth(MaterialColumn, 320);
    // 批次编码固定为 SM+日期+3位流水，预留足够宽度并允许用户继续拖动调整。
    m_table->horizontalHeader()->setSectionResizeMode(BatchColumn, QHeaderView::Interactive);
    m_table->setColumnWidth(BatchColumn, BatchColumnWidth);
    m_table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    // 入库明细列较多，固定保留完整的横向滚动条；外层入库页负责纵向滚动，
    // 因此较矮窗口中滚动条也不会被父布局裁掉。其他业务页维持按需显示。
    m_table->setHorizontalScrollBarPolicy(
        m_mode == Mode::Inbound ? Qt::ScrollBarAlwaysOn : Qt::ScrollBarAsNeeded);
    m_table->setMinimumHeight(m_mode == Mode::Inbound ? 260 : 240);
    m_table->setColumnHidden(UnitUsageColumn, true);
    for (int column = ExternalDispatchColumn; column <= LineNotesColumn; ++column)
        m_table->setColumnHidden(column, true);
    if (m_mode == Mode::Outbound) {
        m_table->setColumnHidden(OrderedColumn, true);
        m_table->setColumnHidden(GiftColumn, true);
    }
    root->addWidget(m_table, 1);

    connect(addButton, &QPushButton::clicked, this, &StockLineTable::addLine);
    connect(m_fullScreenButton, &QPushButton::clicked,
            this, &StockLineTable::toggleFullScreen);
    connect(m_importProductionBomButton, &QPushButton::clicked,
            this, &StockLineTable::productionBomRequested);
    addLine();
}

void StockLineTable::addToolbarAction(QWidget *action)
{
    if (!action || !m_toolbarLayout) return;
    action->setParent(this);
    m_toolbarLayout->addWidget(action);
}

int StockLineTable::rowForWidget(const QWidget *widget, int column) const
{
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (m_table->cellWidget(row, column) == widget) {
            return row;
        }
    }
    return -1;
}

QComboBox *StockLineTable::comboAt(int row, int column) const
{
    return qobject_cast<QComboBox *>(m_table->cellWidget(row, column));
}

void StockLineTable::loadMaterials(QComboBox *combo, const QVariant &selected)
{
    combo->blockSignals(true);
    combo->clear();
    // 占位项保证任何模式下都必须显式选择物料，绝不回退到第一个物料。
    combo->addItem(QStringLiteral("请选择物料"), QVariant(qlonglong(0)));
    QSqlQuery query(m_database);
    QString sql = QStringLiteral(
        "SELECT m.id,m.code,m.name,m.require_batch,m.require_serial,"
        "m.default_warehouse_id,m.default_location_id,m.specification,c.name,m.unit,m.unit_usage "
        "FROM materials m LEFT JOIN material_categories c ON c.id=m.category_id "
        "WHERE m.is_active=1");
    if (m_mode == Mode::Outbound && m_productionUsageMode) {
        sql += QStringLiteral(" AND COALESCE(c.code,'')<>'FINISHED'");
    } else if (m_mode == Mode::Outbound) {
        sql += QStringLiteral(
            " AND EXISTS(SELECT 1 FROM stock_balances s "
            "WHERE s.material_id=m.id AND s.quantity>0)");
    }
    if (!m_materialCategoryFilter.isEmpty()) sql += QStringLiteral(" AND c.code=?");
    sql += QStringLiteral(" ORDER BY m.code");
    query.prepare(sql);
    if (!m_materialCategoryFilter.isEmpty()) query.addBindValue(m_materialCategoryFilter);
    query.exec();
    while (query.next()) {
        const int index = combo->count();
        combo->addItem(QStringLiteral("%1 - %2")
                           .arg(query.value(1).toString(), query.value(2).toString()),
                       query.value(0));
        combo->setItemData(index, query.value(3), RequireBatchRole);
        combo->setItemData(index, query.value(4), RequireSerialRole);
        combo->setItemData(index, query.value(5), DefaultWarehouseRole);
        combo->setItemData(index, query.value(6), DefaultLocationRole);
        combo->setItemData(index, query.value(10), UnitUsageRole);
        combo->setItemData(index,
            QStringLiteral("编码：%1\n名称：%2\n规格：%3\n分类：%4\n单位：%5\n单台用量：%6")
                .arg(query.value(1).toString(), query.value(2).toString(),
                     query.value(7).toString(), query.value(8).toString(),
                     query.value(9).toString(),
                     QString::number(query.value(10).toDouble(), 'g', 12)),
            Qt::ToolTipRole);
    }
    const int selectedIndex = selected.isValid() ? combo->findData(selected) : -1;
    combo->setCurrentIndex(selectedIndex >= 0 ? selectedIndex : 0);
    if (combo->lineEdit()) {
        combo->lineEdit()->deselect();
        combo->lineEdit()->setCursorPosition(0);
    }
    combo->blockSignals(false);
}

void StockLineTable::addLine()
{
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    auto *material = new QComboBox(m_table);
    ComboBoxSearch::enableContainsSearch(
        material, QStringLiteral("输入物料编码或名称检索"));
    auto *warehouse = new QComboBox(m_table);
    auto *location = new QComboBox(m_table);
    auto *batch = new QComboBox(m_table);
    batch->setEditable(m_mode == Mode::Inbound);
    batch->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    batch->setMinimumContentsLength(13);
    batch->setProperty(AutomaticBatchProperty, false);
    if (m_mode == Mode::Inbound) batch->setInsertPolicy(QComboBox::NoInsert);
    auto *quantity = new QDoubleSpinBox(m_table);
    quantity->setButtonSymbols(QAbstractSpinBox::NoButtons);
    quantity->setDecimals(6);
    // 允许0：空行保持0，是否必须大于0由 lines() 在选中物料后校验。
    quantity->setRange(0.0, 999999999999.0);
    quantity->setValue(0.0);
    auto *unitUsage = new QDoubleSpinBox(m_table);
    unitUsage->setButtonSymbols(QAbstractSpinBox::NoButtons);
    unitUsage->setDecimals(6);
    unitUsage->setRange(0.0, 999999999999.0);
    unitUsage->setValue(0.0);
    auto *ordered = new QDoubleSpinBox(m_table);
    ordered->setButtonSymbols(QAbstractSpinBox::NoButtons);
    ordered->setDecimals(6);
    ordered->setRange(0.0, 999999999999.0);
    ordered->setValue(0.0);
    auto *gift = new QDoubleSpinBox(m_table);
    gift->setButtonSymbols(QAbstractSpinBox::NoButtons);
    gift->setDecimals(6);
    gift->setRange(0.0, qMax(0.0, quantity->value() - ordered->value()));
    gift->setValue(0.0);
    auto *serialButton = new QPushButton(QStringLiteral("无需选择"), m_table);
    const auto issueOption = [this] {
        auto *option = new QCheckBox(m_table);
        option->setStyleSheet(QStringLiteral("QCheckBox { margin-left: 18px; }"));
        return option;
    };
    auto *externalDispatch = issueOption();
    auto *secondaryDispatch = issueOption();
    auto *lossMarked = issueOption();
    auto *returnToStock = issueOption();
    auto *lineNotes = new QLineEdit(m_table);
    lineNotes->setPlaceholderText(QStringLiteral("填写本行备注"));
    auto *removeButton = new QPushButton(QStringLiteral("删除"), m_table);
    removeButton->setProperty("danger", true);
    m_table->setCellWidget(row, MaterialColumn, material);
    m_table->setCellWidget(row, WarehouseColumn, warehouse);
    m_table->setCellWidget(row, LocationColumn, location);
    m_table->setCellWidget(row, BatchColumn, batch);
    m_table->setItem(row, AvailableColumn, new QTableWidgetItem(QStringLiteral("0")));
    m_table->setCellWidget(row, UnitUsageColumn, unitUsage);
    m_table->setCellWidget(row, OrderedColumn, ordered);
    m_table->setCellWidget(row, QuantityColumn, quantity);
    m_table->setCellWidget(row, GiftColumn, gift);
    m_table->setCellWidget(row, ExternalDispatchColumn, externalDispatch);
    m_table->setCellWidget(row, SecondaryDispatchColumn, secondaryDispatch);
    m_table->setCellWidget(row, LossMarkedColumn, lossMarked);
    m_table->setCellWidget(row, ReturnToStockColumn, returnToStock);
    m_table->setCellWidget(row, LineNotesColumn, lineNotes);
    m_table->setCellWidget(row, SerialColumn, serialButton);
    m_table->setCellWidget(row, ActionColumn, removeButton);

    connect(material, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this, material] {
                if (material->lineEdit()) {
                    material->lineEdit()->deselect();
                    material->lineEdit()->setCursorPosition(0);
                }
                const int currentRow = rowForWidget(material, MaterialColumn);
                if (currentRow >= 0) {
                    if (m_mode == Mode::Inbound && m_inspectionBatchMode) {
                        setBatchText(comboAt(currentRow, BatchColumn), QString(), false);
                    }
                    loadUnitUsage(currentRow);
                    loadWarehouses(currentRow, m_issueType.isEmpty());
                }
            });
    connect(material, &QComboBox::editTextChanged, this,
            [this, material](const QString &text) {
                // 可编辑下拉框的清除按钮只会清空显示文字，可能仍保留原物料索引。
                // 显式退回占位项并刷新依赖字段，确保未提交行的自动批号立即释放。
                if (!text.trimmed().isEmpty() || selectedMaterialId(material) <= 0) return;
                const int currentRow = rowForWidget(material, MaterialColumn);
                if (currentRow < 0) return;
                {
                    const QSignalBlocker blocker(material);
                    material->setCurrentIndex(0);
                }
                loadUnitUsage(currentRow);
                loadWarehouses(currentRow);
            });
    connect(warehouse, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this, warehouse] {
                const int currentRow = rowForWidget(warehouse, WarehouseColumn);
                if (currentRow >= 0) loadLocations(currentRow);
            });
    connect(location, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this, location] {
                const int currentRow = rowForWidget(location, LocationColumn);
                if (currentRow >= 0) loadBatches(currentRow);
            });
    connect(batch, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this, batch] {
                const int currentRow = rowForWidget(batch, BatchColumn);
                if (currentRow >= 0) {
                    auto *serialButton = qobject_cast<QPushButton *>(
                        m_table->cellWidget(currentRow, SerialColumn));
                    if (serialButton) serialButton->setProperty("serials", QStringList());
                    updateAvailable(currentRow);
                }
            });
    if (m_mode == Mode::Inbound) {
        connect(batch, &QComboBox::editTextChanged, this,
                [this, batch](const QString &text) {
                    // 程序生成时由属性保护；除此之外的编辑都视为用户手工输入，日期变化不得覆盖。
                    if (!batch->property(ApplyingAutomaticBatchProperty).toBool()) {
                        batch->setProperty(AutomaticBatchProperty, false);
                    }
                    batch->setToolTip(text.trimmed());
                    const int currentRow = rowForWidget(batch, BatchColumn);
                    if (currentRow >= 0) updateAvailable(currentRow);
                });
    } else {
        connect(batch, &QComboBox::currentTextChanged, batch,
                [batch](const QString &text) { batch->setToolTip(text.trimmed()); });
    }
    connect(serialButton, &QPushButton::clicked, this,
            [this, serialButton] {
                const int currentRow = rowForWidget(serialButton, SerialColumn);
                if (currentRow >= 0) chooseSerials(currentRow);
            });
    auto updateGiftMaximum = [ordered, quantity, gift] {
        gift->setMaximum(qMax(0.0, quantity->value() - ordered->value()));
    };
    connect(quantity, qOverload<double>(&QDoubleSpinBox::valueChanged), gift,
            [this, quantity, updateGiftMaximum](double) {
                if (m_productionUsageMode) quantity->setProperty(ManualIssueQuantityProperty, true);
                updateGiftMaximum();
            });
    connect(ordered, qOverload<double>(&QDoubleSpinBox::valueChanged), gift,
            [updateGiftMaximum](double) { updateGiftMaximum(); });
    connect(unitUsage, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
            [this, unitUsage](double) {
                const int currentRow = rowForWidget(unitUsage, UnitUsageColumn);
                if (currentRow >= 0) updateProductionQuantity(currentRow);
            });
    connect(removeButton, &QPushButton::clicked, this,
            [this, removeButton] {
                const int currentRow = rowForWidget(removeButton, ActionColumn);
                if (currentRow >= 0) removeLine(currentRow);
            });

    loadMaterials(material);
    loadUnitUsage(row);
    loadWarehouses(row);
    refreshRowNumbers();
}

bool StockLineTable::setProductionMaterials(
    const QList<QPair<qlonglong, double>> &materials,
    QString *errorMessage)
{
    return fillProductionMaterials(materials, {}, errorMessage);
}

bool StockLineTable::fillProductionMaterials(const QList<QPair<qlonglong, double>> &materials,
                                            const QHash<qlonglong, double> &remaining,
                                            QString *errorMessage)
{
    if (!m_productionUsageMode) {
        if (errorMessage) *errorMessage = QStringLiteral("当前明细表不是生产领料模式。");
        return false;
    }

    m_table->setUpdatesEnabled(false);
    const int originalRows = m_table->rowCount();
    QString missingMaterial;
    for (const auto &productionMaterial : materials) {
        const qlonglong materialId = productionMaterial.first;
        addLine();
        const int row = m_table->rowCount() - 1;
        QComboBox *material = comboAt(row, MaterialColumn);
        const int materialIndex = material ? material->findData(materialId) : -1;
        if (materialIndex < 0) {
            missingMaterial = QString::number(materialId);
            break;
        }
        material->setCurrentIndex(materialIndex);
        auto *unitUsage = qobject_cast<QDoubleSpinBox *>(
            m_table->cellWidget(row, UnitUsageColumn));
        if (unitUsage) {
            const QSignalBlocker blocker(unitUsage);
            unitUsage->setValue(productionMaterial.second);
            updateProductionQuantity(row);
        }
        if (remaining.contains(materialId)) {
            const double available = m_table->item(row, AvailableColumn)->data(Qt::UserRole).toDouble();
            if (available <= QuantityTolerance) {
                m_table->removeRow(row);
                continue;
            }
            auto *quantity = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, QuantityColumn));
            quantity->setValue(qMin(available, remaining.value(materialId)));
            quantity->setProperty(ManualIssueQuantityProperty, true);
        }
    }
    if (!missingMaterial.isEmpty()) {
        m_table->setRowCount(originalRows);
        m_table->setUpdatesEnabled(true);
        refreshRowNumbers();
        if (errorMessage) {
            *errorMessage = QStringLiteral("物料 ID %1 已停用或不存在，无法自动生成领料明细。")
                                .arg(missingMaterial);
        }
        return false;
    }
    if (!remaining.isEmpty() && m_table->rowCount() == originalRows) {
        m_table->setUpdatesEnabled(true);
        refreshRowNumbers();
        if (errorMessage) *errorMessage = QStringLiteral("待领物料暂无可用库存。");
        return false;
    }
    for (int row = originalRows - 1; row >= 0; --row) m_table->removeRow(row);
    m_table->setUpdatesEnabled(true);
    if (materials.isEmpty() && !m_keepEmptyWhenNoRows) addLine();
    refreshRowNumbers();
    return true;
}

bool StockLineTable::setProductionRemaining(const QList<ProductionDemand> &materials, QString *errorMessage)
{
    QList<QPair<qlonglong, double>> usage;
    QHash<qlonglong, double> remaining;
    for (const auto &d : materials) {
        if (d.remaining() <= QuantityTolerance) continue;
        usage.append({d.materialId, d.unitUsage});
        remaining.insert(d.materialId, d.remaining());
    }
    return fillProductionMaterials(usage, remaining, errorMessage);
}

bool StockLineTable::setInboundMaterials(const QList<StockMovementRequest> &materials,
                                         QString *errorMessage)
{
    if (m_mode != Mode::Inbound) {
        if (errorMessage) *errorMessage = QStringLiteral("当前明细表不是入库模式。");
        return false;
    }

    m_inspectionBatchMode = true;
    m_inspectionBatchNumbers.clear();
    for (const StockMovementRequest &source : materials) {
        if (source.materialId > 0 && !source.batchNo.trimmed().isEmpty()
            && !m_inspectionBatchNumbers.contains(source.materialId)) {
            m_inspectionBatchNumbers.insert(source.materialId, source.batchNo.trimmed());
        }
    }

    m_table->setUpdatesEnabled(false);
    m_table->setRowCount(0);
    QString missingMaterial;
    for (const StockMovementRequest &source : materials) {
        addLine();
        const int row = m_table->rowCount() - 1;
        QComboBox *material = comboAt(row, MaterialColumn);
        const int materialIndex = material ? material->findData(source.materialId) : -1;
        if (materialIndex < 0) {
            missingMaterial = QString::number(source.materialId);
            break;
        }
        material->setCurrentIndex(materialIndex);
        material->setProperty("inspectionSupplier", source.supplier);

        if (QComboBox *batch = comboAt(row, BatchColumn)) {
            setBatchText(batch, source.batchNo.trimmed(), false);
            if (source.batchNo.trimmed().isEmpty()) assignAutomaticBatch(row);
            // 送检单批号自动带入后仍允许人工修改；提交时服务层会再次校验
            // 物料及批号是否与所选送检单一致。
            batch->setEnabled(true);
        }
        auto *ordered = qobject_cast<QDoubleSpinBox *>(
            m_table->cellWidget(row, OrderedColumn));
        auto *quantity = qobject_cast<QDoubleSpinBox *>(
            m_table->cellWidget(row, QuantityColumn));
        if (ordered) ordered->setValue(source.orderedQuantity > QuantityTolerance
                                           ? source.orderedQuantity : source.quantity);
        if (quantity) quantity->setValue(source.quantity);
    }
    m_table->setUpdatesEnabled(true);

    if (!missingMaterial.isEmpty()) {
        m_table->setRowCount(0);
        addLine();
        refreshRowNumbers();
        if (errorMessage) {
            *errorMessage = QStringLiteral("送检通知中的物料 ID %1 已停用或不存在，无法载入入库明细。")
                                .arg(missingMaterial);
        }
        return false;
    }
    if (materials.isEmpty()) addLine();
    refreshRowNumbers();
    return true;
}

void StockLineTable::setInspectionBatchMode(bool enabled)
{
    if (m_mode != Mode::Inbound) return;
    m_inspectionBatchMode = enabled;
    if (!enabled) m_inspectionBatchNumbers.clear();
}

void StockLineTable::setProductionUsageMode(bool enabled)
{
    if (m_productionUsageMode == (m_mode == Mode::Outbound && enabled)) return;
    m_productionUsageMode = m_mode == Mode::Outbound && enabled;
    m_importProductionBomButton->setVisible(m_productionUsageMode);
    m_keepEmptyWhenNoRows = m_productionUsageMode || m_forceKeepEmptyWhenNoRows;
    m_table->setColumnHidden(UnitUsageColumn,
                             !m_productionUsageMode && !m_issueOptionsMode);
    m_table->setHorizontalHeaderItem(
        QuantityColumn,
        new QTableWidgetItem(m_productionUsageMode ? QStringLiteral("实领数量")
                                                   : (m_mode == Mode::Inbound
                                                          ? QStringLiteral("入库数量")
                                                          : QStringLiteral("出库数量"))));
    for (int row = 0; row < m_table->rowCount(); ++row) {
        auto *unitUsage = qobject_cast<QDoubleSpinBox *>(
            m_table->cellWidget(row, UnitUsageColumn));
        if (unitUsage) unitUsage->setEnabled(m_productionUsageMode || m_issueOptionsMode);
        loadUnitUsage(row);
    }
    if (m_productionUsageMode) m_table->setRowCount(0);
    else if (m_table->rowCount() == 0 && !m_keepEmptyWhenNoRows) addLine();
    refreshRowNumbers();
}

void StockLineTable::setIssueOptionsMode(bool enabled)
{
    m_issueOptionsMode = m_mode == Mode::Outbound && enabled;
    for (int column = ExternalDispatchColumn; column <= LineNotesColumn; ++column)
        m_table->setColumnHidden(column, !m_issueOptionsMode);
    m_table->setColumnHidden(UnitUsageColumn,
                             !m_productionUsageMode && !m_issueOptionsMode);
    if (m_issueOptionsMode) {
        m_table->horizontalHeader()->setSectionResizeMode(LineNotesColumn,
                                                          QHeaderView::Interactive);
        m_table->setColumnWidth(LineNotesColumn, 220);
    }
    for (int row = 0; row < m_table->rowCount(); ++row) {
        auto *unitUsage = qobject_cast<QDoubleSpinBox *>(
            m_table->cellWidget(row, UnitUsageColumn));
        if (unitUsage) unitUsage->setEnabled(m_productionUsageMode || m_issueOptionsMode);
    }
}

void StockLineTable::setIssueType(const QString &issueType)
{
    if (m_mode != Mode::Outbound || m_issueType == issueType) return;
    m_issueType = issueType;
    for (int row = 0; row < m_table->rowCount(); ++row) loadWarehouses(row, false);
}

void StockLineTable::setKeepEmptyWhenNoRows(bool enabled)
{
    m_forceKeepEmptyWhenNoRows = enabled;
    m_keepEmptyWhenNoRows = m_productionUsageMode || m_forceKeepEmptyWhenNoRows;
    if (m_keepEmptyWhenNoRows) {
        // 调用方在切换模式前会主动清空；这里只去掉构造时自动产生的全空占位行。
        if (m_table->rowCount() == 1
            && selectedMaterialId(comboAt(0, MaterialColumn)) <= 0) {
            m_table->setRowCount(0);
            refreshRowNumbers();
        }
    } else if (m_table->rowCount() == 0) {
        addLine();
    }
}

void StockLineTable::setMaterialCategoryFilter(const QString &categoryCode)
{
    const QString normalized = categoryCode.trimmed().toUpper();
    if (m_materialCategoryFilter == normalized) return;
    m_materialCategoryFilter = normalized;
    refreshReferenceData();
}

void StockLineTable::setDocumentDate(const QDate &date)
{
    if (m_mode != Mode::Inbound) return;

    const QDate normalized = date.isValid() ? date : QDate::currentDate();
    const bool dateChanged = normalized != m_documentDate;
    m_documentDate = normalized;

    // 先统一清除旧日期下由系统生成的号码，再按行重新编号；用户手工输入始终保留。
    if (dateChanged) {
        for (int row = 0; row < m_table->rowCount(); ++row) {
            QComboBox *batch = comboAt(row, BatchColumn);
            if (batch && batch->property(AutomaticBatchProperty).toBool()) {
                setBatchText(batch, QString(), true);
            }
        }
    }
    for (int row = 0; row < m_table->rowCount(); ++row) {
        assignAutomaticBatch(row);
    }
}

void StockLineTable::setProductionQuantity(double quantity)
{
    if (m_productionQuantity == quantity) return;
    m_productionQuantity = qMax(0.0, quantity);
    if (!m_productionUsageMode) return;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        const auto *actual = m_table->cellWidget(row, QuantityColumn);
        if (actual && !actual->property(ManualIssueQuantityProperty).toBool())
            updateProductionQuantity(row);
    }
}

void StockLineTable::updateProductionQuantity(int row)
{
    auto *unitUsage = qobject_cast<QDoubleSpinBox *>(
        m_table->cellWidget(row, UnitUsageColumn));
    auto *quantity = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, QuantityColumn));
    QComboBox *material = comboAt(row, MaterialColumn);
    if (!material || !unitUsage || !quantity) return;
    if (!m_productionUsageMode) return;
    quantity->setMinimum(0.0);
    quantity->setValue(unitUsage->value() * m_productionQuantity);
    quantity->setProperty(ManualIssueQuantityProperty, false);
    auto *serialButton = qobject_cast<QPushButton *>(m_table->cellWidget(row, SerialColumn));
    if (serialButton) {
        serialButton->setProperty("serials", QStringList());
        serialButton->setText(material->currentData(RequireSerialRole).toBool()
                                  ? QStringLiteral("已选 0 个")
                                  : QStringLiteral("无需选择"));
    }
}

void StockLineTable::loadUnitUsage(int row)
{
    QComboBox *material = comboAt(row, MaterialColumn);
    auto *unitUsage = qobject_cast<QDoubleSpinBox *>(
        m_table->cellWidget(row, UnitUsageColumn));
    if (!material || !unitUsage) return;
    const QSignalBlocker blocker(unitUsage);
    unitUsage->setValue(material->currentData(UnitUsageRole).toDouble());
    updateProductionQuantity(row);
}

void StockLineTable::setPurchaseMode(bool enabled)
{
    m_purchaseMode = m_mode == Mode::Inbound && enabled;
    m_table->setColumnHidden(OrderedColumn, !m_purchaseMode);
    m_table->setColumnHidden(GiftColumn, !m_purchaseMode);
    m_table->setHorizontalHeaderItem(
        QuantityColumn,
        new QTableWidgetItem(m_purchaseMode ? QStringLiteral("实际入库")
                                            : (m_mode == Mode::Inbound
                                                   ? QStringLiteral("入库数量")
                                                   : QStringLiteral("出库数量"))));
    for (int row = 0; row < m_table->rowCount(); ++row) {
        auto *ordered = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, OrderedColumn));
        auto *quantity = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, QuantityColumn));
        auto *gift = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, GiftColumn));
        if (!ordered || !quantity || !gift) continue;
        // 未选择物料的空行不是业务明细，不能因为切换采购模式产生采购数量或赠送数量。
        if (selectedMaterialId(comboAt(row, MaterialColumn)) <= 0) continue;
        if (m_purchaseMode) {
            if (ordered->value() <= QuantityTolerance) ordered->setValue(quantity->value());
        } else {
            ordered->setValue(0.0);
            gift->setValue(0.0);
        }
    }
}

QStringList StockLineTable::purchaseWarnings() const
{
    QStringList warnings;
    if (!m_purchaseMode) return warnings;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        auto *material = comboAt(row, MaterialColumn);
        auto *ordered = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, OrderedColumn));
        auto *quantity = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, QuantityColumn));
        auto *gift = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, GiftColumn));
        if (!material || !ordered || !quantity || !gift) continue;
        // 空行不参与采购对账提示，否则空白行会被提示成少到货。
        if (selectedMaterialId(material) <= 0) continue;
        const double difference = quantity->value() - ordered->value();
        const QString label = material->currentText();
        if (difference < -QuantityTolerance) {
            warnings.append(QStringLiteral("第 %1 行 %2：少到货 %3")
                                .arg(row + 1).arg(label)
                                .arg(-difference, 0, 'g', 12));
        } else if (difference > QuantityTolerance
                   && gift->value() + QuantityTolerance < difference) {
            warnings.append(QStringLiteral("第 %1 行 %2：多到货 %3，其中仍有 %4 未标记为赠送，将计入对账数量")
                                .arg(row + 1).arg(label)
                                .arg(difference, 0, 'g', 12)
                                .arg(difference - gift->value(), 0, 'g', 12));
        }
    }
    return warnings;
}

void StockLineTable::refreshReferenceData()
{
    if (m_table->rowCount() == 0) {
        if (!m_keepEmptyWhenNoRows) addLine();
        return;
    }
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QComboBox *material = comboAt(row, MaterialColumn);
        const QVariant selected = material ? material->currentData() : QVariant();
        auto *serial = qobject_cast<QPushButton *>(m_table->cellWidget(row, SerialColumn));
        const bool preserveIssue = m_issueOptionsMode && selected.toLongLong() > 0;
        const auto *warehouse = comboAt(row, WarehouseColumn);
        const auto *location = comboAt(row, LocationColumn);
        const auto *batch = comboAt(row, BatchColumn);
        const QVariant oldWarehouse = warehouse ? warehouse->currentData() : QVariant();
        const QVariant oldLocation = location ? location->currentData() : QVariant();
        const QString oldBatch = batch ? batch->currentText() : QString();
        const QVariant oldSerials = serial ? serial->property("serials") : QVariant();
        const QString oldSerialText = serial ? serial->text() : QString();
        if (material) loadMaterials(material, selected);
        const bool sameIssueMaterial = preserveIssue && material && material->currentData() == selected;
        if (!sameIssueMaterial) loadUnitUsage(row);
        loadWarehouses(row);
        if (sameIssueMaterial && serial && warehouse && location && batch
            && warehouse->currentData() == oldWarehouse && location->currentData() == oldLocation
            && batch->currentText() == oldBatch) {
            serial->setProperty("serials", oldSerials);
            serial->setText(oldSerialText);
        }
    }
}

void StockLineTable::clearLines()
{
    m_table->setRowCount(0);
    if (!m_keepEmptyWhenNoRows) addLine();
    refreshRowNumbers();
}

void StockLineTable::loadWarehouses(int row, bool preserveSelection)
{
    QComboBox *material = comboAt(row, MaterialColumn);
    QComboBox *warehouse = comboAt(row, WarehouseColumn);
    if (!material || !warehouse) return;
    const QVariant previous = warehouse->currentData();
    warehouse->blockSignals(true);
    warehouse->clear();
    QSqlQuery query(m_database);
    if (m_mode == Mode::Inbound) {
        query.prepare(QStringLiteral(
            "SELECT id,code,name FROM warehouses WHERE is_active=1 ORDER BY code"));
    } else if (!m_issueType.isEmpty()) {
        query.prepare(QStringLiteral(
            "SELECT DISTINCT w.id,w.code,w.name,w.issue_department FROM warehouses w "
            "JOIN stock_balances s ON s.warehouse_id=w.id "
            "JOIN locations l ON l.id=s.location_id AND l.warehouse_id=w.id "
            "WHERE w.is_active=1 AND l.is_active=1 AND s.material_id=? AND s.quantity>0 ORDER BY w.code"));
        query.addBindValue(material->currentData());
    } else {
        query.prepare(QStringLiteral(
            "SELECT DISTINCT w.id,w.code,w.name FROM warehouses w "
            "JOIN stock_balances s ON s.warehouse_id=w.id "
            "WHERE w.is_active=1 AND s.material_id=? AND s.quantity>0 ORDER BY w.code"));
        query.addBindValue(material->currentData());
    }
    query.exec();
    const qlonglong materialDefault = material->currentData(DefaultWarehouseRole).toLongLong();
    int suggestedIndex = -1;
    std::pair<int, bool> highestPriority{-1, false};
    while (query.next()) {
        const int departmentRank = m_issueType.isEmpty() ? 0
            : departmentPriority(m_issueType, query.value(3).toString(), query.value(2).toString());
        const std::pair<int, bool> priority{departmentRank, query.value(0).toLongLong() == materialDefault};
        if (priority > highestPriority) {
            highestPriority = priority;
            suggestedIndex = warehouse->count();
        }
        warehouse->addItem(QStringLiteral("%1 - %2")
                               .arg(query.value(1).toString(), query.value(2).toString()),
                           query.value(0));
    }
    const int selectedIndex = preserveSelection ? warehouse->findData(previous) : -1;
    warehouse->setCurrentIndex(selectedIndex >= 0 ? selectedIndex : suggestedIndex);
    warehouse->blockSignals(false);
    loadLocations(row);
}

void StockLineTable::loadLocations(int row)
{
    QComboBox *material = comboAt(row, MaterialColumn);
    QComboBox *warehouse = comboAt(row, WarehouseColumn);
    QComboBox *location = comboAt(row, LocationColumn);
    if (!material || !warehouse || !location) return;
    const QVariant previous = location->currentData();
    location->blockSignals(true);
    location->clear();
    QSqlQuery query(m_database);
    if (m_mode == Mode::Inbound) {
        query.prepare(QStringLiteral(
            "SELECT id,code,name FROM locations WHERE is_active=1 AND warehouse_id=? ORDER BY code"));
        query.addBindValue(warehouse->currentData());
    } else {
        query.prepare(QStringLiteral(
            "SELECT DISTINCT l.id,l.code,l.name FROM locations l "
            "JOIN stock_balances s ON s.location_id=l.id "
            "WHERE l.is_active=1 AND l.warehouse_id=? AND s.material_id=? AND s.quantity>0 "
            "ORDER BY l.code"));
        query.addBindValue(warehouse->currentData());
        query.addBindValue(material->currentData());
    }
    query.exec();
    while (query.next()) {
        QString label = query.value(1).toString();
        if (!query.value(2).toString().isEmpty()) label += QStringLiteral(" - ") + query.value(2).toString();
        location->addItem(label, query.value(0));
    }
    QVariant selected = previous;
    if (!selected.isValid()) selected = material->currentData(DefaultLocationRole);
    const int selectedIndex = location->findData(selected);
    if (selectedIndex >= 0) location->setCurrentIndex(selectedIndex);
    else if (location->count() > 0) location->setCurrentIndex(0);
    location->blockSignals(false);
    loadBatches(row);
}

void StockLineTable::loadBatches(int row)
{
    QComboBox *material = comboAt(row, MaterialColumn);
    QComboBox *warehouse = comboAt(row, WarehouseColumn);
    QComboBox *location = comboAt(row, LocationColumn);
    QComboBox *batch = comboAt(row, BatchColumn);
    if (!material || !warehouse || !location || !batch) return;
    const QString previous = m_mode == Mode::Inbound
        ? batch->currentText().trimmed() : batch->currentData().toString();
    batch->blockSignals(true);
    batch->clear();
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT batch_no,quantity FROM stock_balances WHERE material_id=? AND warehouse_id=? "
        "AND location_id=? %1 ORDER BY batch_no")
                      .arg(m_mode == Mode::Inbound ? QString() : QStringLiteral("AND quantity>0")));
    query.addBindValue(material->currentData());
    query.addBindValue(warehouse->currentData());
    query.addBindValue(location->currentData());
    query.exec();
    while (query.next()) {
        const QString value = query.value(0).toString();
        batch->addItem(value.isEmpty() ? QStringLiteral("无批次") : value, value);
    }
    if (m_mode == Mode::Inbound) {
        if (batch->findData(QString()) < 0) batch->insertItem(0, QStringLiteral("无批次"), QString());
        batch->setEditText(previous);
    } else {
        const int selectedIndex = batch->findData(previous);
        if (selectedIndex >= 0) batch->setCurrentIndex(selectedIndex);
        else if (batch->count() > 0) batch->setCurrentIndex(0);
    }
    batch->blockSignals(false);
    if (m_mode == Mode::Inbound) {
        const bool requiresBatch = selectedMaterialId(material) > 0
            && material->currentData(RequireBatchRole).toBool();
        if (m_inspectionBatchMode && selectedMaterialId(material) > 0) {
            batch->setEnabled(true);
            if (batch->currentText().trimmed().isEmpty()) assignAutomaticBatch(row);
        } else if (!requiresBatch) {
            batch->setEnabled(false);
            // 不管理批次的物料不得沿用上一种物料的批次。
            setBatchText(batch, QString(), false);
        } else {
            batch->setEnabled(true);
            if (batch->currentText().trimmed().isEmpty()) assignAutomaticBatch(row);
            else batch->setToolTip(batch->currentText().trimmed());
        }
    } else {
        batch->setToolTip(batch->currentText().trimmed());
    }
    auto *serialButton = qobject_cast<QPushButton *>(m_table->cellWidget(row, SerialColumn));
    if (serialButton) serialButton->setProperty("serials", QStringList());
    updateAvailable(row);
}

void StockLineTable::assignAutomaticBatch(int row)
{
    if (m_mode != Mode::Inbound) return;
    QComboBox *material = comboAt(row, MaterialColumn);
    QComboBox *batch = comboAt(row, BatchColumn);
    if (!material || !batch || selectedMaterialId(material) <= 0
        || !batch->currentText().trimmed().isEmpty()) {
        return;
    }

    if (m_inspectionBatchMode) {
        const QString inspectionBatch = m_inspectionBatchNumbers
                                            .value(selectedMaterialId(material)).trimmed();
        if (!inspectionBatch.isEmpty()) {
            setBatchText(batch, inspectionBatch, false);
            updateAvailable(row);
        } else {
            batch->setToolTip(QStringLiteral("所选物料不在当前送检单中，没有可自动带入的批号"));
        }
        return;
    }

    if (!material->currentData(RequireBatchRole).toBool()) return;

    const QString generated = nextAutomaticBatchNumber(row);
    if (generated.isEmpty()) {
        batch->setToolTip(QStringLiteral("当日自动批次流水已达到 999，请手工填写批次号"));
        return;
    }
    setBatchText(batch, generated, true);
    updateAvailable(row);
}

QString StockLineTable::nextAutomaticBatchNumber(int excludedRow) const
{
    const QString prefix = QStringLiteral("%1%2")
        .arg(SystemProfile::batchNumberPrefix(),
             m_documentDate.toString(QStringLiteral("yyyyMMdd")));
    const QRegularExpression pattern(
        QStringLiteral("^%1(\\d{3})$").arg(QRegularExpression::escape(prefix)));
    QSet<int> usedSequences;
    const auto includeNumber = [&pattern, &usedSequences](const QString &candidate) {
        const QRegularExpressionMatch match = pattern.match(candidate.trimmed().toUpper());
        if (!match.hasMatch()) return;
        const int sequence = match.captured(1).toInt();
        if (sequence >= 1 && sequence <= 999) usedSequences.insert(sequence);
    };

    // 批次可能存在于档案、余额、单据或台账中的任意一处，统一扫描避免重复编号。
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT batch_no FROM batches WHERE UPPER(batch_no) GLOB ? "
        "UNION ALL SELECT batch_no FROM stock_balances WHERE UPPER(batch_no) GLOB ? "
        "UNION ALL SELECT batch_no FROM business_document_items WHERE UPPER(batch_no) GLOB ? "
        "UNION ALL SELECT batch_no FROM inventory_ledger WHERE UPPER(batch_no) GLOB ? "
        "UNION ALL SELECT batch_no FROM inspection_notice_items WHERE UPPER(batch_no) GLOB ?"));
    const QString glob = prefix + QStringLiteral("[0-9][0-9][0-9]");
    for (int index = 0; index < 5; ++index) query.addBindValue(glob);
    if (query.exec()) {
        while (query.next()) includeNumber(query.value(0).toString());
    }

    // 尚未提交的当前页面也属于已占用号码，保证同一张入库单多行不重复。
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (row == excludedRow) continue;
        if (QComboBox *batch = comboAt(row, BatchColumn)) {
            includeNumber(batch->currentText());
        }
    }
    // 未提交且已删除的行不会出现在 usedSequences 中，因此其号码可以立即复用。
    for (int sequence = 1; sequence <= 999; ++sequence) {
        if (!usedSequences.contains(sequence)) {
            return QStringLiteral("%1%2").arg(prefix).arg(
                sequence, 3, 10, QLatin1Char('0'));
        }
    }
    return {};
}

void StockLineTable::setBatchText(QComboBox *batch, const QString &text, bool automatic)
{
    if (!batch) return;
    batch->setProperty(ApplyingAutomaticBatchProperty, true);
    {
        const QSignalBlocker blocker(batch);
        batch->setEditText(text);
    }
    batch->setProperty(AutomaticBatchProperty, automatic);
    batch->setProperty(ApplyingAutomaticBatchProperty, false);
    batch->setToolTip(text.trimmed());
}

void StockLineTable::toggleFullScreen()
{
    if (m_fullScreenDialog) {
        m_fullScreenDialog->accept();
        return;
    }

    QWidget *originalParent = parentWidget();
    QLayout *originalLayout = originalParent ? originalParent->layout() : nullptr;
    if (!originalParent || !originalLayout) return;

    const int originalIndex = originalLayout->indexOf(this);
    Qt::Alignment originalAlignment;
    int originalStretch = 0;
    if (originalIndex >= 0) {
        if (QLayoutItem *item = originalLayout->itemAt(originalIndex)) {
            originalAlignment = item->alignment();
        }
        if (auto *box = dynamic_cast<QBoxLayout *>(originalLayout)) {
            originalStretch = box->stretch(originalIndex);
        }
    }

    QDialog dialog(window());
    dialog.setWindowTitle(QStringLiteral("物料明细（全屏）"));
    auto *dialogLayout = new QVBoxLayout(&dialog);
    dialogLayout->setContentsMargins(16, 16, 16, 16);
    originalLayout->removeWidget(this);
    setParent(&dialog);
    dialogLayout->addWidget(this);

    m_fullScreenDialog = &dialog;
    m_fullScreenButton->setText(QStringLiteral("退出全屏"));
    m_fullScreenButton->setToolTip(QStringLiteral("退出全屏并返回原页面"));
    dialog.showFullScreen();
    dialog.exec();

    // 必须在临时对话框析构前恢复父对象，否则对话框会一并销毁共用明细表。
    dialogLayout->removeWidget(this);
    setParent(originalParent);
    if (auto *box = dynamic_cast<QBoxLayout *>(originalLayout)) {
        box->insertWidget(originalIndex < 0 ? box->count() : originalIndex,
                          this, originalStretch, originalAlignment);
    } else {
        originalLayout->addWidget(this);
    }
    show();
    m_fullScreenDialog = nullptr;
    m_fullScreenButton->setText(QStringLiteral("全屏显示"));
    m_fullScreenButton->setToolTip(QStringLiteral("全屏显示物料明细表，按 Esc 可退出"));
}

void StockLineTable::updateAvailable(int row)
{
    QComboBox *material = comboAt(row, MaterialColumn);
    QComboBox *warehouse = comboAt(row, WarehouseColumn);
    QComboBox *location = comboAt(row, LocationColumn);
    QComboBox *batch = comboAt(row, BatchColumn);
    if (!material || !warehouse || !location || !batch) return;
    QSqlQuery query(m_database);
    query.prepare(QStringLiteral(
        "SELECT COALESCE(quantity,0) FROM stock_balances WHERE material_id=? AND warehouse_id=? "
        "AND location_id=? AND batch_no=?"));
    query.addBindValue(material->currentData());
    query.addBindValue(warehouse->currentData());
    query.addBindValue(location->currentData());
    query.addBindValue(m_mode == Mode::Inbound ? batch->currentText().trimmed()
                                               : batch->currentData().toString());
    double available = 0.0;
    if (query.exec() && query.next()) available = query.value(0).toDouble();
    m_table->item(row, AvailableColumn)->setText(QString::number(available, 'g', 12));
    m_table->item(row, AvailableColumn)->setData(Qt::UserRole, available);

    auto *serialButton = qobject_cast<QPushButton *>(m_table->cellWidget(row, SerialColumn));
    const bool requireSerial = material->currentData(RequireSerialRole).toBool();
    serialButton->setEnabled(requireSerial && (m_mode == Mode::Inbound || available > 0.0));
    if (!requireSerial) {
        serialButton->setProperty("serials", QStringList());
        serialButton->setText(QStringLiteral("无需选择"));
    } else {
        const QStringList selected = serialButton->property("serials").toStringList();
        serialButton->setText(QStringLiteral("已选 %1 个").arg(selected.size()));
    }
}

void StockLineTable::chooseSerials(int row)
{
    QComboBox *material = comboAt(row, MaterialColumn);
    QComboBox *warehouse = comboAt(row, WarehouseColumn);
    QComboBox *location = comboAt(row, LocationColumn);
    QComboBox *batch = comboAt(row, BatchColumn);
    auto *button = qobject_cast<QPushButton *>(m_table->cellWidget(row, SerialColumn));
    if (!material || !warehouse || !location || !batch || !button) return;

    QDialog dialog(this);
    dialog.setWindowTitle(m_mode == Mode::Inbound
                              ? QStringLiteral("填写本行入库SN")
                              : QStringLiteral("选择本行出库SN"));
    dialog.resize(480, 430);
    auto *layout = new QVBoxLayout(&dialog);
    auto *label = new QLabel(m_mode == Mode::Inbound
                                 ? QStringLiteral("每行填写一个SN，也可以用逗号分隔；重复SN会被自动去除。")
                                 : QStringLiteral("仅显示所选物料、仓库、库位和批次中的可用SN。"),
                             &dialog);
    label->setWordWrap(true);
    layout->addWidget(label);
    const QStringList previous = button->property("serials").toStringList();
    QListWidget *list = nullptr;
    QTextEdit *editor = nullptr;
    if (m_mode == Mode::Inbound) {
        editor = new QTextEdit(&dialog);
        editor->setPlainText(previous.join(QLatin1Char('\n')));
        layout->addWidget(editor);
    } else {
        list = new QListWidget(&dialog);
        list->setSelectionMode(QAbstractItemView::ExtendedSelection);
        const QSet<QString> selected(previous.cbegin(), previous.cend());
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral(
            "SELECT serial_no FROM serial_numbers WHERE material_id=? AND warehouse_id=? "
            "AND location_id=? AND batch_no=? AND status='IN_STOCK' ORDER BY serial_no"));
        query.addBindValue(material->currentData());
        query.addBindValue(warehouse->currentData());
        query.addBindValue(location->currentData());
        query.addBindValue(batch->currentData().toString());
        query.exec();
        while (query.next()) {
            auto *item = new QListWidgetItem(query.value(0).toString(), list);
            item->setSelected(selected.contains(item->text()));
        }
        layout->addWidget(list);
    }
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted) return;
    QStringList serials;
    if (editor) {
        QSet<QString> unique;
        const QStringList values = editor->toPlainText().split(
            QRegularExpression(QStringLiteral("[,，;；\\s]+")), Qt::SkipEmptyParts);
        for (const QString &value : values) unique.insert(value.trimmed().toUpper());
        serials = unique.values();
    } else {
        for (const QListWidgetItem *item : list->selectedItems()) serials.append(item->text());
    }
    serials.sort();
    button->setProperty("serials", serials);
    button->setText(QStringLiteral("已选 %1 个").arg(serials.size()));
}

void StockLineTable::removeLine(int row)
{
    if (row >= 0) m_table->removeRow(row);
    refreshRowNumbers();
}

void StockLineTable::refreshRowNumbers()
{
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QTableWidgetItem *numberItem = m_table->verticalHeaderItem(row);
        if (!numberItem) {
            numberItem = new QTableWidgetItem;
            m_table->setVerticalHeaderItem(row, numberItem);
        }
        numberItem->setText(QString::number(row + 1));
        numberItem->setTextAlignment(Qt::AlignCenter);
    }
}

QList<StockMovementRequest> StockLineTable::lines(QString *errorMessage) const
{
    QList<StockMovementRequest> result;
    QSet<QString> identities;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QComboBox *material = comboAt(row, MaterialColumn);
        QComboBox *warehouse = comboAt(row, WarehouseColumn);
        QComboBox *location = comboAt(row, LocationColumn);
        QComboBox *batch = comboAt(row, BatchColumn);
        auto *ordered = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, OrderedColumn));
        auto *quantity = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, QuantityColumn));
        auto *unitUsage = qobject_cast<QDoubleSpinBox *>(
            m_table->cellWidget(row, UnitUsageColumn));
        auto *gift = qobject_cast<QDoubleSpinBox *>(m_table->cellWidget(row, GiftColumn));
        auto *serialButton = qobject_cast<QPushButton *>(m_table->cellWidget(row, SerialColumn));
        auto *externalDispatch = qobject_cast<QCheckBox *>(
            m_table->cellWidget(row, ExternalDispatchColumn));
        auto *secondaryDispatch = qobject_cast<QCheckBox *>(
            m_table->cellWidget(row, SecondaryDispatchColumn));
        auto *lossMarked = qobject_cast<QCheckBox *>(m_table->cellWidget(row, LossMarkedColumn));
        auto *returnToStock = qobject_cast<QCheckBox *>(
            m_table->cellWidget(row, ReturnToStockColumn));
        auto *lineNotes = qobject_cast<QLineEdit *>(m_table->cellWidget(row, LineNotesColumn));
        if (!material || !warehouse || !location || !batch || !ordered || !quantity || !gift) {
            if (errorMessage) *errorMessage = QStringLiteral("第 %1 行资料不完整。").arg(row + 1);
            return {};
        }
        const QStringList serialNumbers = serialButton
            ? serialButton->property("serials").toStringList() : QStringList();
        const qlonglong materialId = selectedMaterialId(material);
        // 完全空白的行只是界面上的待填行，必须忽略，不能生成真实出入库业务。
        const bool untouchedRow = materialId <= 0 && !hasMaterialText(material)
            && quantity->value() <= QuantityTolerance
            && ordered->value() <= QuantityTolerance
            && gift->value() <= QuantityTolerance
            && serialNumbers.isEmpty()
            && (!externalDispatch || !externalDispatch->isChecked())
            && (!secondaryDispatch || !secondaryDispatch->isChecked())
            && (!lossMarked || !lossMarked->isChecked())
            && (!returnToStock || !returnToStock->isChecked())
            && (!lineNotes || lineNotes->text().trimmed().isEmpty())
            && batch->currentText().trimmed().isEmpty();
        if (untouchedRow) continue;
        if (materialId <= 0) {
            if (errorMessage) {
                *errorMessage = QStringLiteral("第 %1 行未选择物料，请选择物料或删除该行。").arg(row + 1);
            }
            return {};
        }
        if (warehouse->currentIndex() < 0 || location->currentIndex() < 0
            || (m_mode == Mode::Outbound && batch->currentIndex() < 0)) {
            if (errorMessage) *errorMessage = QStringLiteral("第 %1 行资料不完整。").arg(row + 1);
            return {};
        }
        if (quantity->value() <= QuantityTolerance) {
            if (errorMessage) *errorMessage = QStringLiteral("第 %1 行数量必须大于0。")
                                                  .arg(row + 1);
            return {};
        }
        const QString batchNumber = m_mode == Mode::Inbound ? batch->currentText().trimmed()
                                                            : batch->currentData().toString();
        const QString identity = QStringLiteral("%1|%2|%3|%4")
                                     .arg(materialId)
                                     .arg(warehouse->currentData().toLongLong())
                                     .arg(location->currentData().toLongLong())
                                     .arg(batchNumber.toUpper());
        if (!m_issueOptionsMode && identities.contains(identity)) {
            if (errorMessage) *errorMessage = QStringLiteral("第 %1 行与前面明细重复。").arg(row + 1);
            return {};
        }
        identities.insert(identity);
        StockMovementRequest line;
        line.materialId = materialId;
        line.orderedQuantity = m_purchaseMode ? ordered->value() : 0.0;
        line.quantity = quantity->value();
        line.giftQuantity = m_purchaseMode ? gift->value() : 0.0;
        line.batchNo = batchNumber;
        line.warehouseId = warehouse->currentData().toLongLong();
        line.locationId = location->currentData().toLongLong();
        line.supplier = material->property("inspectionSupplier").toString().trimmed();
        line.serialNumbers = serialNumbers;
        if (m_issueOptionsMode) {
            line.unitUsage = unitUsage ? unitUsage->value() : 0.0;
            line.externalDispatch = externalDispatch && externalDispatch->isChecked();
            line.secondaryDispatch = secondaryDispatch && secondaryDispatch->isChecked();
            line.lossMarked = lossMarked && lossMarked->isChecked();
            line.returnToStock = returnToStock && returnToStock->isChecked();
            line.notes = lineNotes ? lineNotes->text().trimmed() : QString();
        }
        if (line.giftQuantity < -QuantityTolerance
            || line.giftQuantity > qMax(0.0, line.quantity - line.orderedQuantity)
                                        + QuantityTolerance) {
            if (errorMessage) *errorMessage = QStringLiteral("第 %1 行赠送数量不能超过多到货数量。")
                                                  .arg(row + 1);
            return {};
        }
        if (material->currentData(RequireSerialRole).toBool()) {
            const double roundedQuantity = std::round(line.quantity);
            if (std::abs(line.quantity - roundedQuantity) > 0.0000001
                || line.serialNumbers.size() != static_cast<int>(roundedQuantity)) {
                if (errorMessage) *errorMessage = QStringLiteral("第 %1 行的SN数量必须等于整数业务数量。").arg(row + 1);
                return {};
            }
        }
        result.append(line);
    }
    if (result.isEmpty() && errorMessage) {
        *errorMessage = QStringLiteral("至少添加并完整填写一条物料明细。");
    }
    return result;
}
