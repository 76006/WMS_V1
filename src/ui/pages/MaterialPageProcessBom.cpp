#include "ui/pages/MaterialPage.h"
#include "services/ProductionTask.h"

#include <QComboBox>
#include <QFile>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlQueryModel>
#include <QStandardItemModel>
#include <QTabBar>
#include <QTableView>
#include <QJsonObject>
#include <QJsonDocument>
#include "import/LegacyInventoryImporter.h"
#include <QTreeWidget>
#include <algorithm>
#include <functional>

namespace {
QList<ProcessBomItem> &childrenAt(ProcessBom &bom, QTreeWidgetItem *parent)
{
    QList<int> path;
    for (auto *row = parent; row && row->parent(); row = row->parent())
        path.prepend(row->parent()->indexOfChild(row));
    auto *children = &bom.groups;
    for (const int index : path) children = &(*children)[index].items;
    return *children;
}

bool replaceMaterialTree(QSqlDatabase db, qlonglong productId, const ProcessBom &bom, QString &error)
{
    BomImportResult hierarchy;
    hierarchy.sourceSheet = QStringLiteral("JSON");
    hierarchy.productCode = bom.productCode;
    hierarchy.rows.append(BomImportRow{}); // The shared importer numbers the product root as row 0.
    QHash<QString, qlonglong> materialIds;
    std::function<void(const QList<ProcessBomItem> &, int)> append =
        [&](const QList<ProcessBomItem> &nodes, int parent) {
        for (const auto &node : nodes) {
            BomImportRow row;
            row.materialCode = node.code;
            row.quantity = node.quantity;
            row.parentIndex = parent;
            row.sourceRow = hierarchy.rows.size();
            hierarchy.rows.append(row);
            materialIds.insert(node.code, node.materialId);
            append(node.items, row.sourceRow);
        }
    };
    append(bom.groups, 0);
    return BomExcelImporter::replaceHierarchyInTransaction(db, productId, hierarchy, materialIds, &error);
}

void collectUnitUsage(const QList<ProcessBomItem> &nodes, double parentQuantity,
                      QHash<QString, double> &byCode)
{
    for (const auto &node : nodes) {
        const double quantity = parentQuantity * node.quantity;
        if (!node.code.isEmpty()) byCode[node.code.toUpper()] += quantity;
        collectUnitUsage(node.items, quantity, byCode);
    }
}

}

bool MaterialPage::processView() const
{
    return m_viewTabs->currentIndex() == 1;
}

void MaterialPage::updateMaterialActions()
{
    bool hasArchive = true;
    if (m_viewTabs->currentIndex() == 2) {
        const auto selected = m_table->selectionModel()->selectedRows(0);
        hasArchive = !selected.isEmpty() && std::all_of(selected.cbegin(), selected.cend(),
            [](const QModelIndex &index) { return index.data().toLongLong() > 0; });
    }
    for (auto *button : {m_editButton, m_deleteButton, m_batchEditButton})
        button->setEnabled(hasArchive && m_session.canManageMaterials());
    m_editStockButton->setEnabled(hasArchive && m_session.canManageWarehouse());
}

QVariant MaterialPage::CatalogComponent::unitUsage(const QVariant &archiveUsage) const
{
    if (usageByProduct.isEmpty()) return archiveUsage;
    if (usageByProduct.size() == 1) return usageByProduct.first();
    QStringList usage;
    for (auto it = usageByProduct.cbegin(); it != usageByProduct.cend(); ++it)
        usage.append(QStringLiteral("%1：%2").arg(it.key()).arg(it.value(), 0, 'g', 12));
    return usage.join(QStringLiteral("、"));
}

QMap<QString, MaterialPage::CatalogComponent> MaterialPage::catalogComponents(
    const QSqlQueryModel &archive, bool semiOnly, bool includeNamedOutputs, QStringList &errors) const
{
    QSqlQuery products(m_database);
    if (archive.lastError().isValid() ||
        !products.exec(QStringLiteral("SELECT p.product_material_id,m.code,m.name,p.payload FROM process_boms p "
                                      "JOIN materials m ON m.id=p.product_material_id ORDER BY m.code"))) {
        errors.append(archive.lastError().isValid() ? archive.lastError().text() : products.lastError().text());
        return {};
    }
    QHash<qlonglong, int> archiveRows;
    QMap<QString, CatalogComponent> components;
    for (int row = 0; row < archive.rowCount(); ++row) {
        archiveRows.insert(archive.index(row, 0).data().toLongLong(), row);
        if (!semiOnly) components[archive.index(row, 1).data().toString().toUpper()].archiveRow = row;
    }
    while (products.next()) {
        const QString code = products.value(1).toString();
        const QString product = code + QStringLiteral(" - ") + products.value(2).toString();
        ProcessBom bom;
        QString error;
        if (!ProcessBom::parse(products.value(3).toString().toUtf8(), bom, error)) {
            errors.append(product + QStringLiteral("：") + error);
            continue;
        }
        QHash<QString, double> recipeUsage;
        recipeUsage.insert(code.toUpper(), 1.0);
        collectUnitUsage(bom.groups, 1.0, recipeUsage);
        if (!semiOnly) {
            for (auto it = recipeUsage.cbegin(); it != recipeUsage.cend(); ++it) {
                auto found = components.find(it.key());
                if (found != components.end()) found->usageByProduct.insert(product, it.value());
            }
            // Named process outputs may be linked to an archive even though the recipe
            // has no material code for the group. Reuse the posting rules for that link.
            if (!includeNamedOutputs
                || std::none_of(bom.groups.cbegin(), bom.groups.cend(),
                                [](const ProcessBomItem &node) { return node.code.isEmpty(); })) continue;
        }
        ProductionTask task;
        if (!ProductionTask::loadCurrentProcessBom(m_database, products.value(0).toLongLong(), task, &error)) {
            errors.append(product + QStringLiteral("：") + error);
            continue;
        }
        QHash<QString, double> receiptUsage;
        for (const auto &stage : task.receiptStages()) {
            if (stage.key == QStringLiteral("0")) continue;
            qlonglong id = 0;
            if (!task.receiptMaterial(m_database, 0, stage.key, id, &error, true)) {
                errors.append(product + QStringLiteral(" / ") + stage.name + QStringLiteral("：") + error);
                continue;
            }
            const int row = archiveRows.value(id, -1);
            if (!semiOnly && row < 0) continue;
            if (id > 0 && row < 0) {
                errors.append(QStringLiteral("%1 的物料档案已变化，请刷新。").arg(stage.name));
                continue;
            }
            const QString code = id > 0 ? archive.index(row, 1).data().toString()
                                        : task.receiptMaterialCode(stage.key);
            const auto key = code.toUpper();
            auto &component = components[key];
            component.archiveRow = row;
            if (!component.names.contains(stage.name)) component.names.append(stage.name);
            receiptUsage[key] += stage.perMachine;
        }
        for (auto it = receiptUsage.cbegin(); it != receiptUsage.cend(); ++it) {
            components[it.key()].usageByProduct[product] = recipeUsage.value(it.key(), it.value());
        }
    }

    return components;
}

void MaterialPage::refreshCatalog(const QStringList &headers, bool semiOnly)
{
    m_catalogModel->clear();
    m_catalogModel->setHorizontalHeaderLabels(headers + QStringList{QStringLiteral("适用成品")});
    m_catalogModel->horizontalHeaderItem(8)->setToolTip(QStringLiteral(
        "显示各成品当前工艺BOM的累计用量。未列入工艺BOM的物料显示档案中维护的单台用量。"));
    m_countLabel->setToolTip({});
    QStringList errors;
    const auto components = catalogComponents(*m_model, semiOnly, !m_categoryCombo->currentData().isValid(), errors);
    const QString search = m_searchEdit->text().trimmed();
    const QVariant status = m_statusCombo->currentData();
    for (auto it = components.cbegin(); it != components.cend(); ++it) {
        const auto &component = it.value();
        QList<QVariant> values(headers.size());
        if (component.archiveRow >= 0) {
            for (int col = 0; col < headers.size(); ++col)
                values[col] = m_model->index(component.archiveRow, col).data();
        } else {
            values[1] = it.key();
            values[4] = QStringLiteral("半成品");
            values[7] = QStringLiteral("组");
            values[9] = 0;
            values[12] = QStringLiteral("待建档");
            values[17] = QStringLiteral("首次完工入库时建立物料档案");
        }
        if (semiOnly && status.isValid() && values[12].toString() !=
            (status.toBool() ? QStringLiteral("正常") : QStringLiteral("停用"))) continue;
        const QString archiveName = values[2].toString();
        if (semiOnly) values[2] = component.names.join(QStringLiteral("、"));
        const QStringList productsForComponent = component.usageByProduct.keys();
        values.append(productsForComponent.join(QStringLiteral("、")));
        const QStringList terms{values[1].toString(), values[2].toString(), archiveName,
                                values[3].toString(), values[6].toString(), values.last().toString()};
        if (semiOnly && !terms.join(QLatin1Char('\n')).contains(search, Qt::CaseInsensitive)) continue;
        values[8] = component.unitUsage(values[8]);
        QList<QStandardItem *> row;
        for (const auto &value : values) {
            auto *item = new QStandardItem;
            item->setData(value, Qt::DisplayRole);
            row.append(item);
        }
        m_catalogModel->appendRow(row);
    }
    QString summary;
    if (semiOnly) {
        summary = QStringLiteral("当前显示 %1 条 / 工艺BOM半成品 %2 条").arg(m_catalogModel->rowCount()).arg(components.size());
    } else {
        QSqlQuery total(m_database);
        summary = QStringLiteral("当前显示 %1 条").arg(m_catalogModel->rowCount());
        if (total.exec(QStringLiteral("SELECT COUNT(*) FROM materials")) && total.next())
            summary += QStringLiteral(" / 物料总数 %1 条").arg(total.value(0).toLongLong());
    }
    if (!errors.isEmpty()) {
        summary += QStringLiteral("（%1 项读取异常）").arg(errors.size());
        m_countLabel->setToolTip(errors.join(QLatin1Char('\n')));
    }
    m_countLabel->setText(summary);
}

bool MaterialPage::saveBomTree(qlonglong productId, const ProcessBom &bom, const QString *expected,
                                  const QString &action, const QString &detail)
{
    if (!m_session.canManageMaterials()) return false;
    QString error;
    if (!m_database.transaction()) {
        error = m_database.lastError().text();
    } else {
        QSqlQuery audit(m_database);
        audit.prepare("INSERT INTO audit_logs(user_id,action,entity_type,entity_id,detail) "
                      "VALUES(?,?,'material',?,?)");
        audit.addBindValue(m_session.userId);
        audit.addBindValue(action);
        audit.addBindValue(productId);
        audit.addBindValue(detail);
        const bool stored = processView() ? bom.store(m_database, productId, expected, error)
                                          : replaceMaterialTree(m_database, productId, bom, error);
        if (stored) {
            if (!audit.exec()) error = audit.lastError().text();
            else if (!m_database.commit()) error = m_database.lastError().text();
            else {
                refreshBomTree();
                emit dataChanged();
                return true;
            }
        }
        m_database.rollback();
    }
    QMessageBox::warning(this, QStringLiteral("保存 BOM 失败"), error);
    refreshBomTree();
    return false;
}

void MaterialPage::changeProcessNode(QTreeWidgetItem *item, bool add, const QString &code,
                                     const QString &name, double quantity)
{
    auto changed = m_processBom;
    auto *parent = add ? item : item->parent();
    auto &siblings = childrenAt(changed, parent);
    const int index = add ? -1 : parent->indexOfChild(item);
    if (code.isEmpty() && name.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("调整工艺组"), QStringLiteral("请填写工艺组名称。"));
        return;
    }
    const bool sameMaterial = !add && siblings[index].code.compare(code, Qt::CaseInsensitive) == 0;
    for (int i = 0; i < siblings.size(); ++i) {
        if (i == index) continue;
        const auto &other = siblings.at(i);
        // Repeated source lines retain their own quantities when edited.
        if ((!sameMaterial && !code.isEmpty() && other.code.compare(code, Qt::CaseInsensitive) == 0)
            || (code.isEmpty() && other.code.isEmpty() && other.name == name)) {
            QMessageBox::warning(this, QStringLiteral("节点已存在"), QStringLiteral("同一上级下已有此节点。"));
            return;
        }
    }
    auto &node = add ? siblings.emplaceBack() : siblings[index];
    node.code = code;
    node.name = name;
    node.quantity = quantity;
    saveBomTree(m_bomProductCombo->currentData().toLongLong(), changed, &m_processBom.originalPayload,
                   add ? "PROCESS_BOM_ADD" : "PROCESS_BOM_ADJUST",
                   QStringLiteral("%1，用量 %2").arg(node.label()).arg(quantity, 0, 'g', 15));
}

void MaterialPage::removeProcessNode(QTreeWidgetItem *item)
{
    const bool clear = !item->parent();
    if (clear && m_processBom.groups.isEmpty()) return;
    const auto title = clear ? QStringLiteral("清空整棵工艺 BOM") : QStringLiteral("删除工艺 BOM 节点");
    if (QMessageBox::warning(this, title,
            QStringLiteral("确认移除“%1”的%2？物料档案和库存将保留。").arg(item->text(0),
                    clear ? QStringLiteral("全部工艺 BOM 节点") : QStringLiteral("节点及全部下级")),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) return;
    auto changed = m_processBom;
    if (clear) changed.groups.clear();
    else childrenAt(changed, item->parent()).removeAt(item->parent()->indexOfChild(item));
    saveBomTree(m_bomProductCombo->currentData().toLongLong(), changed, &m_processBom.originalPayload,
                   clear ? "PROCESS_BOM_CLEAR" : "PROCESS_BOM_REMOVE", item->text(0));
}

void MaterialPage::importBomJson(bool process)
{
    if (!m_session.canManageMaterials() || process != processView()) return;
    const QString target = process ? QStringLiteral("工艺 BOM") : QStringLiteral("成品 BOM");
    const auto path = QFileDialog::getOpenFileName(this, QStringLiteral("选择%1 JSON").arg(target), {},
                                                    QStringLiteral("JSON 文件 (*.json)"));
    if (path.isEmpty()) return;
    const auto warn = [this, target](const QString &message) {
        QMessageBox::warning(this, QStringLiteral("导入%1失败").arg(target), message);
    };
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) { warn(file.errorString()); return; }
    const auto json = file.readAll();
    ProcessBom bom;
    QString error;
    if (!ProcessBom::parse(json, bom, error)) { warn(error); return; }
    if (!bom.bomType.isEmpty() && bom.bomType != (process ? "process" : "material")) {
        warn(QStringLiteral("文件标记的 bomType 与当前%1页签不符，请选择对应的文件。").arg(target));
        return;
    }

    QSqlQuery product(m_database);
    product.prepare("SELECT m.id,m.name FROM materials m JOIN material_categories c ON c.id=m.category_id "
                    "WHERE m.code=? AND c.code='FINISHED'");
    product.addBindValue(bom.productCode);
    if (!product.exec()) { warn(product.lastError().text()); return; }
    if (!product.next()) { warn(QStringLiteral("找不到成品档案 %1。").arg(bom.productCode)); return; }
    const auto id = product.value(0);
    const auto name = product.value(1).toString();
    product.finish();
    if (!bom.resolveMaterials(m_database, error)) { warn(error); return; }
    QStringList unavailable;
    int rows = 0;
    std::function<void(const QList<ProcessBomItem> &)> inspect = [&](const QList<ProcessBomItem> &nodes) {
        for (const auto &node : nodes) {
            ++rows;
            inspect(node.items);
            if (!process && node.code.isEmpty())
                unavailable << node.label() + QStringLiteral("（成品 BOM 的每个节点都需要物料编码 code）");
            if (!node.issueError.isEmpty()) unavailable << node.label() + "（" + node.issueError + "）";
        }
    };
    inspect(bom.groups);
    unavailable.removeDuplicates();
    if (!process && !unavailable.isEmpty()) {
        warn(QStringLiteral("以下节点无法导入成品 BOM：\n%1").arg(unavailable.join('\n')));
        return;
    }
    auto summary = QStringLiteral("为 %1 %2 导入 %3 个节点，替换该成品的%4。")
                       .arg(bom.productCode, name).arg(rows).arg(target);
    if (!unavailable.isEmpty())
        summary += QStringLiteral("\n\n以下物料需核对后才能领用：\n") + unavailable.join('\n');
    if (QMessageBox::question(this, QStringLiteral("确认导入%1").arg(target), summary,
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) return;
    if (saveBomTree(id.toLongLong(), bom, nullptr, process ? "PROCESS_BOM_IMPORT" : "MATERIAL_BOM_IMPORT", summary)) {
        refreshBomProducts();
        m_bomProductCombo->setCurrentIndex(m_bomProductCombo->findData(id));
    }
}
