#include "services/ProductionTask.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QStringList>
#include <QVariant>
#include <cmath>
#include <algorithm>
#include <functional>

namespace {
bool fail(QString *error, const QString &text) { if (error) *error = text; return false; }

QString normalizedStageNote(const QString &text)
{
    static const QRegularExpression slashSpaces(QStringLiteral("\\s*/\\s*"));
    return text.normalized(QString::NormalizationForm_KC).toCaseFolded().simplified()
        .replace(slashSpaces, QStringLiteral("/"));
}

QString assemblyLabel(QString value)
{
    static const QRegularExpression whitespace(QStringLiteral("\\s+"));
    return value.normalized(QString::NormalizationForm_KC).toCaseFolded().remove(whitespace);
}

QString stageLineage(const ProductionStage &stage)
{
    return stage.lineage.isEmpty() ? stage.key : stage.lineage;
}

struct StageAlias {
    QString key;
    QString label;
};

bool asciiWord(QChar ch)
{
    return ch.unicode() < 128 && (ch.isLetterOrNumber() || ch == u'_');
}

QString stageFromNote(const QString &note, const QList<StageAlias> &aliases)
{
    struct Match { qsizetype start, end; QString key; };
    QList<Match> matches;
    for (const auto &alias : aliases) {
        qsizetype start = 0;
        while ((start = note.indexOf(alias.label, start)) >= 0) {
            const qsizetype end = start + alias.label.size();
            // A code such as W01 cannot identify W010 or XW01.
            if (!(start > 0 && asciiWord(alias.label.front()) && asciiWord(note.at(start - 1)))
                && !(end < note.size() && asciiWord(alias.label.back()) && asciiWord(note.at(end))))
                matches.append({start, end, alias.key});
            start = end;
        }
    }
    QString key;
    for (const auto &match : matches) {
        // A qualified component path includes the names of its parent and leaf.
        // A separate mention elsewhere in the note still counts as a second stage.
        const bool contained = std::any_of(matches.cbegin(), matches.cend(), [&](const Match &other) {
            return other.start <= match.start && other.end >= match.end
                && (other.start < match.start || other.end > match.end);
        });
        if (contained) continue;
        if (!key.isEmpty() && key != match.key) return {};
        key = match.key;
    }
    return key;
}
}

bool ProductionTask::loadCurrentProcessBom(QSqlDatabase db, qlonglong productId,
                                          ProductionTask &task, QString *error)
{
    task = {};
    QSqlQuery root(db);
    root.prepare(QStringLiteral("SELECT m.code,m.name,m.specification,c.code FROM materials m "
                                "JOIN material_categories c ON c.id=m.category_id WHERE m.id=?"));
    root.addBindValue(productId);
    if (!root.exec() || !root.next()) return fail(error, QStringLiteral("找不到生产成品。"));
    ProductionStage n;
    n.key = QStringLiteral("0"); n.materialId = productId;
    n.code = root.value(0).toString(); n.name = root.value(1).toString();
    n.model = root.value(2).toString(); n.category = root.value(3).toString();
    task.m_nodes.append(n);
    QString detail;
    ProcessBom processBom;
    if (!ProcessBom::load(db, productId, processBom, detail)) return fail(error, detail);
    task.m_usesProcessBom = true;
    task.m_processIssuesOnly = true;
    for (const auto &group : processBom.issueGroups()) {
        ProductionStage stage;
        stage.key = QStringLiteral("process:%1").arg(task.m_processStages.size() + 1);
        stage.parent = QStringLiteral("0");
        stage.materialId = group.materialId;
        stage.code = group.code;
        stage.name = group.name.isEmpty() ? group.code : group.name;
        stage.model = group.specification;
        stage.perMachine = group.quantity;
        if (!std::isfinite(stage.perMachine) || stage.perMachine <= 0)
            return fail(error, QStringLiteral("%1 的累计组件数量超出范围。").arg(stage.name));
        group.issueMaterials(1, stage.processMaterials, stage.issueError);
        task.m_processStages.append(stage);
    }
    return true;
}

bool ProductionTask::load(QSqlDatabase db, qlonglong runId, qlonglong productId,
                          ProductionTask &task, QString *error)
{
    task = ProductionTask{};
    QSqlQuery saved(db);
    saved.prepare(QStringLiteral("SELECT b.payload,r.status FROM production_task_boms b "
                                 "JOIN production_runs r ON r.id=b.production_run_id WHERE r.id=?"));
    saved.addBindValue(runId);
    if (!saved.exec()) return fail(error, saved.lastError().text());
    if (saved.next()) {
        task.m_savedPayload = saved.value(0).toString();
        task.m_completed = saved.value(1).toString() == QStringLiteral("COMPLETED");
        const auto json = QJsonDocument::fromJson(task.m_savedPayload.toUtf8());
        if (!json.isArray() || json.array().isEmpty())
            return fail(error, QStringLiteral("生产任务的BOM快照损坏，不能重新套用当前BOM。"));
        for (const auto &value : json.array()) {
            const auto o = value.toObject();
            const QString kind = o.value("kind").toString();
            if (kind == QStringLiteral("processMaterial")) {
                const auto materialId = o.value("material").toString().toLongLong();
                const double quantity = o.value("quantity").toDouble();
                if (task.m_processStages.isEmpty() || o.value("parent").toString() != task.m_processStages.last().key
                    || materialId <= 0 || !std::isfinite(quantity) || quantity <= 0)
                    return fail(error, QStringLiteral("任务快照中的工艺用料无效。"));
                task.m_processStages.last().processMaterials.append({materialId, o.value("code").toString(),
                    o.value("name").toString(), quantity});
                continue;
            }
            ProductionStage n;
            n.key = o.value("key").toString(); n.parent = o.value("parent").toString();
            n.materialId = o.value("material").toString().toLongLong();
            n.code = o.value("code").toString(); n.name = o.value("name").toString();
            n.model = o.value("model").toString(); n.category = o.value("category").toString();
            n.quantity = o.value("quantity").toDouble(); n.perMachine = o.value("perMachine").toDouble();
            if (kind == QStringLiteral("processGroup")) {
                if (n.key != QStringLiteral("process:%1").arg(task.m_processStages.size() + 1)
                    || n.parent != QStringLiteral("0") || !std::isfinite(n.perMachine) || n.perMachine <= 0)
                    return fail(error, QStringLiteral("任务快照中的工艺组无效。"));
                n.issueError = o.value("issueError").toString();
                n.lineage = o.value("lineage").toString();
                n.outputCode = o.value("outputCode").toString();
                task.m_processStages.append(n);
            } else {
                if (n.key == QStringLiteral("0")) {
                    task.m_usesProcessBom = o.value("processBom").toBool();
                    task.m_processIssuesOnly = o.value("processIssuesOnly").toBool();
                    task.m_hasRevision = o.contains("activeProcessKeys");
                    for (const auto &key : o.value("activeProcessKeys").toArray())
                        task.m_activeKeys.append(key.toString());
                }
                task.m_nodes.append(n);
            }
        }
    } else {
        if (!loadCurrentProcessBom(db, productId, task, error)) return false;
        QSqlQuery nodes(db);
        nodes.prepare(QStringLiteral("SELECT b.id,COALESCE(b.parent_item_id,0),b.component_material_id,"
            "b.quantity,m.code,m.name,m.specification,c.code FROM material_bom_items b "
            "JOIN materials m ON m.id=b.component_material_id JOIN material_categories c ON c.id=m.category_id "
            "WHERE b.product_material_id=? ORDER BY b.id"));
        nodes.addBindValue(productId);
        if (!nodes.exec()) return fail(error, nodes.lastError().text());
        while (nodes.next()) {
            ProductionStage child;
            child.key = nodes.value(0).toString(); child.parent = nodes.value(1).toString();
            child.materialId = nodes.value(2).toLongLong(); child.quantity = nodes.value(3).toDouble();
            child.code = nodes.value(4).toString(); child.name = nodes.value(5).toString();
            child.model = nodes.value(6).toString(); child.category = nodes.value(7).toString();
            task.m_nodes.append(child);
        }

    }
    QMap<QString, int> indexes;
    for (int i = 0; i < task.m_nodes.size(); ++i) {
        const auto &n = task.m_nodes.at(i);
        if (n.key.isEmpty() || indexes.contains(n.key) || n.materialId <= 0 || !std::isfinite(n.quantity)
            || n.quantity <= 0 || (n.key != QStringLiteral("0") && n.parent.isEmpty()))
            return fail(error, QStringLiteral("BOM节点或用量无效。"));
        indexes.insert(n.key, i);
    }
    if (!indexes.contains(QStringLiteral("0")) || task.stage(QStringLiteral("0"))->materialId != productId)
        return fail(error, QStringLiteral("生产任务与BOM成品不一致。"));
    // Resolve parents explicitly; reject cycles and orphaned nodes instead of silently dropping demand.
    for (auto &n : task.m_nodes) {
        QSet<QString> visited;
        double total = n.quantity;
        QString parent = n.parent;
        visited.insert(n.key);
        while (!parent.isEmpty()) {
            if (visited.contains(parent) || !indexes.contains(parent))
                return fail(error, QStringLiteral("BOM存在循环或缺失的上级节点。"));
            visited.insert(parent);
            const auto &p = task.m_nodes.at(indexes.value(parent));
            total *= p.quantity;
            parent = p.parent;
        }
        if (!std::isfinite(total) || total <= 0) return fail(error, QStringLiteral("BOM累计用量无效。"));
        n.perMachine = total;
    }
    return true;
}

bool ProductionTask::loadForPosting(QSqlDatabase db, qlonglong runId, qlonglong productId,
                                    ProductionTask &task, QString *error)
{
    if (!load(db, runId, productId, task, error)) return false;
    if (task.m_savedPayload.isEmpty() || task.m_completed) return true;
    ProductionTask current;
    if (!loadCurrentProcessBom(db, productId, current, error)) return false;
    task.applyCurrentProcessBom(current);
    return true;
}

bool ProductionTask::saveForPosting(QSqlDatabase db, qlonglong runId, QString *error) const
{
    const QString next = payload();
    if (next == m_savedPayload) return true;
    QSqlQuery query(db);
    query.prepare(QStringLiteral("INSERT INTO production_task_boms(production_run_id,payload) VALUES(?,?) "
        "ON CONFLICT(production_run_id) DO UPDATE SET payload=excluded.payload WHERE production_task_boms.payload=?"));
    query.addBindValue(runId);
    query.addBindValue(next);
    query.addBindValue(m_savedPayload);
    if (!query.exec()) return fail(error, query.lastError().text());
    return query.numRowsAffected() == 1 || fail(error, QStringLiteral("批次 BOM 已更新，请刷新后重新开单。"));
}

QList<ProductionStage> ProductionTask::activeProcessStages() const
{
    if (!m_hasRevision) return m_processStages;
    QList<ProductionStage> result;
    for (const auto &key : m_activeKeys)
        if (const auto *s = stage(key)) result.append(*s);
    return result;
}

QString ProductionTask::lineageOf(const QString &key) const
{
    const auto *s = stage(key);
    return s ? stageLineage(*s) : key;
}

namespace {
bool sameRecipe(const ProductionStage &a, const ProductionStage &b)
{
    return a.code == b.code && a.name == b.name && a.model == b.model && a.materialId == b.materialId
        && a.perMachine == b.perMachine && a.issueError == b.issueError && a.processMaterials == b.processMaterials;
}

// Older exports identify named groups only by their label. Recognize a shortened
// component name when its parts agree; never match two groups by list position.
bool relatedGroup(const ProductionStage &a, const ProductionStage &b)
{
    if (!a.code.isEmpty() || !b.code.isEmpty()) return false;
    auto stem = [](QString name) {
        name = assemblyLabel(name);
        if (name.endsWith(QStringLiteral("组件"))) name.chop(2);
        return name;
    };
    const auto left = stem(a.name), right = stem(b.name);
    if (qMin(left.size(), right.size()) < 2 || !(left.startsWith(right) || right.startsWith(left))) return false;
    if (left == right) return true;
    if (a.processMaterials.isEmpty()) return false;
    QSet<QString> oldParts, newParts;
    for (const auto &p : a.processMaterials) oldParts.insert(p.code.toUpper());
    for (const auto &p : b.processMaterials) newParts.insert(p.code.toUpper());
    return oldParts == newParts;
}
}

void ProductionTask::applyCurrentProcessBom(const ProductionTask &current)
{
    const auto previous = activeProcessStages();
    const auto &incoming = current.m_processStages;
    if (previous.size() == incoming.size()
        && std::equal(previous.cbegin(), previous.cend(), incoming.cbegin(), sameRecipe)
        && (m_hasRevision || m_processIssuesOnly || incoming.isEmpty())) return;

    // The most recent definition of each component can identify a returning component.
    // Match in both directions so ambiguous names or codes never inherit stock.
    QMap<QString, ProductionStage> candidates;
    for (const auto &s : m_processStages) candidates.insert(stageLineage(s), s);
    for (const auto &s : previous) candidates.insert(stageLineage(s), s);
    QList<QString> matches(incoming.size());
    // Indistinguishable occurrences that still exist in equal numbers retain their relative order.
    for (int i = 0; i < incoming.size(); ++i) {
        if (!matches[i].isEmpty()) continue;
        QList<int> positions;
        QStringList oldKeys;
        for (int j = i; j < incoming.size(); ++j)
            if (sameRecipe(incoming[i], incoming[j])) positions.append(j);
        if (positions.size() < 2) continue;
        for (const auto &s : previous)
            if (sameRecipe(s, incoming[i])) oldKeys.append(stageLineage(s));
        if (positions.size() != oldKeys.size()) continue;
        for (int j = 0; j < positions.size(); ++j) {
            matches[positions[j]] = oldKeys[j];
            candidates.remove(oldKeys[j]);
        }
    }
    auto pairUnique = [&](auto agrees) {
        QMap<int, QStringList> options;
        QMap<QString, int> uses;
        for (int i = 0; i < incoming.size(); ++i) {
            if (!matches[i].isEmpty()) continue;
            for (auto it = candidates.cbegin(); it != candidates.cend(); ++it)
                if (agrees(it.value(), incoming[i])) { options[i].append(it.key()); ++uses[it.key()]; }
        }
        for (auto it = options.cbegin(); it != options.cend(); ++it) {
            if (it.value().size() != 1 || uses.value(it.value().first()) != 1) continue;
            matches[it.key()] = it.value().first();
            candidates.remove(it.value().first());
        }
    };
    pairUnique(sameRecipe);
    pairUnique([](const auto &a, const auto &b) {
        return a.code.compare(b.code, Qt::CaseInsensitive) == 0 && assemblyLabel(a.name) == assemblyLabel(b.name);
    });
    pairUnique([](const auto &a, const auto &b) {
        return !a.code.isEmpty() && a.code.compare(b.code, Qt::CaseInsensitive) == 0;
    });
    pairUnique(relatedGroup);
    // Preserve the original generated stock codes before adding more versions with the same name.
    for (auto &s : m_processStages)
        if (s.outputCode.isEmpty()) s.outputCode = receiptMaterialCode(s.key);

    QStringList active;
    for (int i = 0; i < incoming.size(); ++i) {
        auto next = incoming[i];
        QString key;
        if (!matches[i].isEmpty()) {
            for (const auto &s : m_processStages)
                if (stageLineage(s) == matches[i] && sameRecipe(s, next)) { key = s.key; break; }
        }
        if (key.isEmpty()) {
            next.outputCode = current.receiptMaterialCode(next.key);
            key = QStringLiteral("process:%1").arg(m_processStages.size() + 1);
            next.key = key;
            next.lineage = matches[i];
            m_processStages.append(next);
        }
        active.append(key);
    }
    m_activeKeys = active;
    m_hasRevision = true;
}

QString ProductionTask::payload() const
{
    QJsonArray rows;
    for (const auto &n : m_nodes) {
        QJsonObject row{
        {"key",n.key},{"parent",n.parent},{"material",QString::number(n.materialId)},
        {"code",n.code},{"name",n.name},{"model",n.model},{"category",n.category},
        {"quantity",n.quantity},{"perMachine",n.perMachine}};
        if (m_usesProcessBom && n.key == QStringLiteral("0"))
            row.insert("processBom", true);
        if (m_processIssuesOnly && n.key == QStringLiteral("0"))
            row.insert("processIssuesOnly", true);
        if (m_hasRevision && n.key == QStringLiteral("0"))
            row.insert("activeProcessKeys", QJsonArray::fromStringList(m_activeKeys));
        rows.append(row);
    }
    // Material IDs remain top-level fields so legacy database merges can remap them.
    for (const auto &group : m_processStages) {
        QJsonObject row{{"kind","processGroup"},{"key",group.key},{"parent",group.parent},
            {"code",group.code},{"name",group.name},{"model",group.model},
            {"perMachine",group.perMachine},{"issueError",group.issueError}};
        if (group.materialId > 0) row.insert("material", QString::number(group.materialId));
        if (!group.lineage.isEmpty()) row.insert("lineage", group.lineage);
        if (!group.outputCode.isEmpty()) row.insert("outputCode", group.outputCode);
        rows.append(row);
        for (const auto &line : group.processMaterials)
            rows.append(QJsonObject{{"kind","processMaterial"},{"parent",group.key},{"material",QString::number(line.materialId)},
                {"code",line.code},{"name",line.name},{"quantity",line.quantity}});
    }
    return QString::fromUtf8(QJsonDocument(rows).toJson(QJsonDocument::Compact));
}

QString ProductionTask::fingerprint() const
{
    return QString::fromLatin1(QCryptographicHash::hash(payload().toUtf8(), QCryptographicHash::Sha256).toHex());
}

const ProductionStage *ProductionTask::stage(const QString &key) const
{
    for (const auto &n : m_nodes) if (n.key == key) return &n;
    for (const auto &group : m_processStages) if (group.key == key) return &group;
    return nullptr;
}

QList<ProductionStage> ProductionTask::issueStages() const
{
    if (m_hasRevision) return activeProcessStages();
    if (!m_usesProcessBom) return receiptStages();
    if (m_processIssuesOnly) return m_processStages;
    auto stages = m_processStages;
    if (const auto *assembly = stage(QStringLiteral("0"))) stages.append(*assembly);
    return stages;
}

QList<ProductionStage> ProductionTask::receiptStages() const
{
    QList<ProductionStage> result;
    if (m_hasRevision || (m_usesProcessBom && !m_processStages.isEmpty())) {
        if (const auto *product = stage(QStringLiteral("0"))) result.append(*product);
        for (const auto &group : activeProcessStages())
            if (!isFinalAssembly(group)) result.append(group);
    } else {
        QSet<QString> parents;
        for (const auto &n : m_nodes) parents.insert(n.parent);
        for (const auto &n : m_nodes)
            if (n.key == QStringLiteral("0") || (n.category == QStringLiteral("SEMI") && parents.contains(n.key)))
                result.append(n);
    }
    return result;
}

bool ProductionTask::isFinalAssembly(const ProductionStage &group) const
{
    // A coded component can itself be named "总装". It has its own stock identity.
    if (!group.code.isEmpty() || group.materialId > 0) return false;
    const auto *product = stage(QStringLiteral("0"));
    if (!product) return false;
    const auto label = assemblyLabel(group.name);
    const QStringList suffixes{QStringLiteral("总装"), QStringLiteral("整机装配"), QStringLiteral("整机总装")};
    const QStringList prefixes{QString(), product->name, product->code, product->model,
                               product->name + product->model};
    for (const auto &prefix : prefixes)
        for (const auto &suffix : suffixes)
            if (label == assemblyLabel(prefix) + suffix) return true;
    return false;
}

bool ProductionTask::isLegacyReceiptStage(const QString &key) const
{
    const auto *node = stage(key);
    if (!node) return false;
    if (key == QStringLiteral("0")) return true;
    return node->category == QStringLiteral("SEMI") &&
        std::any_of(m_nodes.cbegin(), m_nodes.cend(), [&](const auto &child) { return child.parent == key; });
}

QString ProductionTask::receiptMaterialCode(const QString &key) const
{
    const auto *group = stage(key);
    const auto *product = stage(QStringLiteral("0"));
    if (!group || !product || !isReceiptStage(key)) return {};
    if (!group->outputCode.isEmpty()) return group->outputCode;
    if (isLegacyReceiptStage(key)) return group->code;
    // Keys such as process:2 change when operators reorder their BOM. If a
    // qualified label repeats, order its occurrences by their recipe contents.
    // Only indistinguishable recipes need the ordinal from the snapshot.
    int occurrence = 0;
    auto recipeIdentity = [](const ProductionStage &stage) {
        QJsonObject usage;
        for (const auto &line : stage.processMaterials) usage.insert(line.code.toUpper(), line.quantity);
        return QJsonDocument(QJsonArray{stage.perMachine, usage}).toJson(QJsonDocument::Compact);
    };
    QByteArray identityOfGroup;
    bool beforeGroup = true;
    for (const auto &other : m_processStages) {
        if (other.key == key) { beforeGroup = false; continue; }
        if (other.name != group->name || other.code.compare(group->code, Qt::CaseInsensitive) != 0)
            continue;
        if (identityOfGroup.isEmpty()) identityOfGroup = recipeIdentity(*group);
        const auto identityOfOther = recipeIdentity(other);
        if (identityOfOther < identityOfGroup || (identityOfOther == identityOfGroup && beforeGroup))
            ++occurrence;
    }
    const QJsonArray identity{product->code.toUpper(), group->name, group->code.toUpper(), occurrence};
    const auto digest = QCryptographicHash::hash(QJsonDocument(identity).toJson(QJsonDocument::Compact),
                                                  QCryptographicHash::Sha256);
    return QStringLiteral("WMS-SEMI-") + QString::fromLatin1(digest.toHex().left(24).toUpper());
}

QString ProductionTask::receiptMaterialName(const QString &key, const QString &stockName) const
{
    const auto *s = stage(key);
    const auto *original = s && !s->lineage.isEmpty() ? stage(s->lineage) : nullptr;
    return original && original->name != s->name ? s->name : stockName;
}

bool ProductionTask::receiptMaterial(QSqlDatabase db, qlonglong runId, const QString &key,
                                     qlonglong &materialId, QString *error, bool includeInactive) const
{
    materialId = 0;
    const auto *node = stage(key);
    if (!node) return fail(error, QStringLiteral("找不到完工入库阶段。"));
    if (isLegacyReceiptStage(key)) {
        materialId = node->materialId;
        return true;
    }
    if (!isReceiptStage(key)) return fail(error, QStringLiteral("请选择可完工入库的组件。"));

    // A posted plan retains its inventory identity when the catalog changes.
    if (runId > 0) {
        QStringList keys{key};
        if (m_hasRevision) {
            const QString lineage = lineageOf(key);
            for (const auto &s : m_processStages)
                if (s.key != key && stageLineage(s) == lineage) keys.append(s.key);
        }
        QSqlQuery posted(db);
        posted.prepare(QStringLiteral("SELECT DISTINCT i.material_id FROM production_document_stages s "
            "JOIN business_documents d ON d.id=s.document_id AND d.production_run_id=s.production_run_id "
            "JOIN business_document_items i ON i.document_id=d.id "
            "WHERE s.production_run_id=? AND s.stage_key IN (%1) AND d.document_type='CPRK' "
            "AND d.status IN ('POSTED','PARTIALLY_REVERSED','REVERSED')")
            .arg(QStringList(keys.size(), QStringLiteral("?")).join(',')));
        posted.addBindValue(runId);
        for (const auto &k : keys) posted.addBindValue(k);
        if (!posted.exec()) return fail(error, posted.lastError().text());
        if (posted.next()) {
            materialId = posted.value(0).toLongLong();
            if (posted.next()) return fail(error, QStringLiteral("此组件的历史入库单关联了多个物料档案。"));
            return true;
        }
    }
    // A coded process group may describe a raw-material operation. Only its
    // explicit semi-finished article is an inventory output for this stage.
    if (node->materialId > 0 || !node->code.isEmpty()) {
        QSqlQuery archive(db);
        archive.prepare(QStringLiteral("SELECT m.id,m.is_active FROM materials m "
            "JOIN material_categories c ON c.id=m.category_id WHERE c.code='SEMI' AND ")
            + (node->materialId > 0 ? QStringLiteral("m.id=?") : QStringLiteral("m.code=?")));
        archive.addBindValue(node->materialId > 0 ? QVariant(node->materialId) : QVariant(node->code));
        if (!archive.exec()) return fail(error, archive.lastError().text());
        if (archive.next()) {
            if (!includeInactive && !archive.value(1).toBool())
                return fail(error, QStringLiteral("组件对应的半成品物料已停用。"));
            materialId = archive.value(0).toLongLong();
            return true;
        }
    }
    QSqlQuery generated(db);
    generated.prepare(QStringLiteral("SELECT m.id,m.name,m.is_active,c.code FROM materials m "
        "LEFT JOIN material_categories c ON c.id=m.category_id WHERE m.code=?"));
    generated.addBindValue(receiptMaterialCode(key));
    if (!generated.exec()) return fail(error, generated.lastError().text());
    if (generated.next()) {
        if (generated.value(1).toString() != node->name || (!includeInactive && !generated.value(2).toBool())
            || generated.value(3).toString() != QStringLiteral("SEMI"))
            return fail(error, QStringLiteral("组件自动编码已被其他档案占用，或对应的半成品已停用。"));
        materialId = generated.value(0).toLongLong();
        return true;
    }
    QSqlQuery matched(db);
    matched.prepare(QStringLiteral("SELECT m.id FROM materials m JOIN material_categories c ON c.id=m.category_id "
        "WHERE c.code='SEMI' AND m.is_active=1 AND m.name=? AND m.code NOT LIKE 'WMS-SEMI-%' LIMIT 2"));
    matched.addBindValue(node->name);
    if (!matched.exec()) return fail(error, matched.lastError().text());
    if (matched.next()) {
        const auto first = matched.value(0).toLongLong();
        if (!matched.next()) materialId = first;
    }
    return true;
}

QString ProductionTask::stagePath(const QString &key) const
{
    QStringList parts;
    const auto *node = stage(key);
    while (node) {
        parts.prepend(node->name);
        node = node->parent.isEmpty() ? nullptr : stage(node->parent);
    }
    return parts.join(QStringLiteral(" / "));
}

bool ProductionTask::isReceiptStage(const QString &key) const
{
    if ((!m_usesProcessBom && !m_hasRevision) || m_processStages.isEmpty()) return isLegacyReceiptStage(key);
    if (key == QStringLiteral("0")) return stage(key) != nullptr;
    for (const auto &s : m_processStages) if (s.key == key) return !isFinalAssembly(s);
    return false;
}

bool ProductionTask::issueHistory(QSqlDatabase db, qlonglong runId, ProductionIssueHistory &history,
                                  QString *error) const
{
    history = {};
    if (runId <= 0) return true;
    QList<StageAlias> aliases;
    const auto stages = issueStages();
    QMap<QString, QString> activeByLineage;
    QMap<qlonglong, QSet<QString>> stagesUsingMaterial;
    for (const auto &s : stages) {
        activeByLineage.insert(stageLineage(s), s.key);
        for (const auto &part : s.processMaterials) stagesUsingMaterial[part.materialId].insert(s.key);
    }
    const auto aliasStages = m_hasRevision ? m_processStages : stages;
    for (const auto &s : aliasStages) {
        const QString name = normalizedStageNote(s.name);
        const QSet<QString> labels{name, name.section(u'/', -1), normalizedStageNote(s.code)};
        for (const auto &label : labels)
            if (!label.isEmpty()) aliases.append({stageLineage(s), label});
    }

    // Some old forms kept edits made in the print confirmation dialog. Fetch
    // their payload once per slip and only for slips that need a fallback.
    QSqlQuery forms(db);
    forms.prepare(QStringLiteral("SELECT f.document_id,f.payload FROM document_forms f "
        "JOIN business_documents d ON d.id=f.document_id WHERE d.production_run_id=? "
        "AND d.document_type='SCLL' AND d.status IN ('POSTED','PARTIALLY_REVERSED','REVERSED') "
        "AND f.form_kind='productionIssue' "
        "AND NOT EXISTS(SELECT 1 FROM production_document_stages s WHERE s.document_id=d.id) "
        "AND EXISTS(SELECT 1 FROM business_document_items i WHERE i.document_id=d.id AND TRIM(i.notes)='')"));
    forms.addBindValue(runId);
    if (!forms.exec()) return fail(error, forms.lastError().text());
    QMap<qlonglong, QJsonObject> formByDocument;
    while (forms.next())
        formByDocument.insert(forms.value(0).toLongLong(),
            QJsonDocument::fromJson(forms.value(1).toString().toUtf8()).object());

    QSqlQuery items(db);
    items.prepare(QStringLiteral("SELECT i.id,i.material_id,i.quantity-i.returned_quantity-i.reversed_quantity,"
        "s.stage_key,i.notes,d.notes,d.id,i.line_number,m.code FROM business_documents d "
        "JOIN business_document_items i ON i.document_id=d.id JOIN materials m ON m.id=i.material_id "
        "LEFT JOIN production_document_stages s ON s.document_id=d.id AND s.production_run_id=d.production_run_id "
        "WHERE d.production_run_id=? AND d.document_type='SCLL' "
        "AND d.status IN ('POSTED','PARTIALLY_REVERSED','REVERSED') "
        "AND EXISTS(SELECT 1 FROM inventory_ledger l WHERE l.document_item_id=i.id AND l.business_type='SCLL')"));
    items.addBindValue(runId);
    if (!items.exec()) return fail(error, items.lastError().text());
    QMap<QString, QString> matchedNotes;
    while (items.next()) {
        QString key = items.value(3).toString();
        if (key.isEmpty()) {
            QString note = items.value(4).toString().trimmed();
            if (note.isEmpty()) {
                const auto form = formByDocument.value(items.value(6).toLongLong());
                const auto lines = form.value("lines").toArray();
                const int index = items.value(7).toInt() - 1;
                if (index >= 0 && index < lines.size()) {
                    const auto line = lines.at(index).toObject();
                    if (line.value("code").toString() == items.value(8).toString())
                        note = line.value("notes").toString().trimmed();
                }
                if (note.isEmpty()) {
                    const auto fields = form.value("fields").toObject();
                    note = fields.value("notes").toString().trimmed();
                    if (note.isEmpty()) note = items.value(5).toString();
                }
            }
            const QString normalized = normalizedStageNote(note);
            if (!matchedNotes.contains(normalized))
                matchedNotes.insert(normalized, stageFromNote(normalized, aliases));
            key = matchedNotes.value(normalized);
        }
        const double quantity = items.value(2).toDouble();
        const auto materialId = items.value(1).toLongLong();
        history.stageByItem.insert(items.value(0).toLongLong(), key);
        QString progressKey = activeByLineage.value(lineageOf(key), key);
        if (m_hasRevision && !key.isEmpty()) {
            const auto destinations = stagesUsingMaterial.value(materialId);
            if (!destinations.isEmpty() && !destinations.contains(progressKey))
                progressKey = destinations.size() == 1 ? *destinations.cbegin() : QString();
        }
        history.issuedByStage[progressKey][materialId] += quantity;
        if (progressKey.isEmpty() && quantity > 0.0000001) history.hasUnassignedIssues = true;
    }
    return true;
}

bool ProductionTask::demand(QSqlDatabase db, qlonglong runId, const QString &key, double count,
                            QList<ProductionDemand> &result, QString *error) const
{
    ProductionIssueHistory history;
    return issueHistory(db, runId, history, error) && demand(history, key, count, result, error);
}

bool ProductionTask::demand(const ProductionIssueHistory &history, const QString &key, double count,
                            QList<ProductionDemand> &result, QString *error) const
{
    result.clear();
    const auto *target = stage(key);
    if (!target || !std::isfinite(count) || count <= 0)
        return fail(error, QStringLiteral("请选择有效的整机装配或半成品工序。"));
    QMap<qlonglong, ProductionDemand> grouped;
    if (key.startsWith(QStringLiteral("process:")) || (m_usesProcessBom && (m_processIssuesOnly || key != QStringLiteral("0")))) {
        if (!key.startsWith(QStringLiteral("process:"))) return fail(error, QStringLiteral("请选择工艺 BOM 中的工艺组。"));
        if (!target->issueError.isEmpty()) return fail(error, target->issueError);
        for (const auto &usage : target->processMaterials) {
            if (usage.quantity * count > 999999999999.0)
                return fail(error, QStringLiteral("工艺组累计用量超出领料数量范围。"));
            ProductionDemand d;
            d.materialId = usage.materialId; d.code = usage.code; d.name = usage.name;
            d.unitUsage = usage.quantity;
            grouped.insert(d.materialId, d);
        }
    } else {
        if (!isReceiptStage(key))
            return fail(error, QStringLiteral("请选择有效的整机装配或半成品工序。"));
        expandMaterialDemand(key, target->perMachine, grouped);
    }
    const auto totals = history.issuedByStage.value(key);
    for (auto d : grouped) {
        d.required = d.unitUsage * count;
        d.issued = totals.value(d.materialId);
        if (!std::isfinite(d.required)) return fail(error, QStringLiteral("生产计划用量超出范围。"));
        result.append(d);
    }
    return true;
}

bool ProductionTask::batchDemand(QSqlDatabase db, qlonglong runId, double count,
                                 QList<ProductionDemand> &result, QString *error) const
{
    QMap<qlonglong, ProductionDemand> byMaterial;
    for (const auto &stage : issueStages()) {
        QList<ProductionDemand> planned;
        if (!demand(db, 0, stage.key, count, planned, error)) return false;
        for (const auto &line : planned) {
            auto &total = byMaterial[line.materialId];
            total.materialId = line.materialId;
            total.name = line.name;
            total.code = line.code;
            total.unitUsage += line.unitUsage;
            total.required += line.required;
        }
    }
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT m.id,m.code,m.name,SUM(i.quantity-i.returned_quantity-i.reversed_quantity) "
        "FROM business_documents d JOIN business_document_items i ON i.document_id=d.id "
        "JOIN materials m ON m.id=i.material_id WHERE d.production_run_id=? AND d.document_type='SCLL' "
        "AND d.status IN ('POSTED','PARTIALLY_REVERSED','REVERSED') "
        "AND EXISTS(SELECT 1 FROM inventory_ledger l WHERE l.document_item_id=i.id AND l.business_type='SCLL') "
        "GROUP BY m.id,m.code,m.name"));
    q.addBindValue(runId);
    if (!q.exec()) return fail(error, q.lastError().text());
    while (q.next()) {
        auto &total = byMaterial[q.value(0).toLongLong()];
        total.materialId = q.value(0).toLongLong();
        total.code = q.value(1).toString();
        total.name = q.value(2).toString();
        total.issued = q.value(3).toDouble();
    }
    result = byMaterial.values();
    return true;
}

void ProductionTask::expandMaterialDemand(const QString &parent, double multiplier,
                                         QMap<qlonglong, ProductionDemand> &grouped) const
{
    for (const auto &n : m_nodes) {
        if (n.parent != parent) continue;
        const double usage = multiplier * n.quantity;
        const bool hasChildren = std::any_of(m_nodes.cbegin(), m_nodes.cend(),
            [&](const ProductionStage &child) { return child.parent == n.key; });
        if (hasChildren && n.category != QStringLiteral("SEMI")) {
            expandMaterialDemand(n.key, usage, grouped);
        } else {
            auto &d = grouped[n.materialId];
            d.materialId = n.materialId; d.code = n.code; d.name = n.name;
            d.unitUsage += usage;
        }
    }
}

double ProductionTask::stageReceived(QSqlDatabase db, qlonglong runId, const QString &key, QString *error) const
{
    if (!key.startsWith(QStringLiteral("process:")) || !isReceiptStage(key))
        return received(db, runId, key, error);

    QSqlQuery totals(db);
    totals.prepare(QStringLiteral("SELECT s.stage_key,i.material_id,m.code,m.name,"
        "SUM(CASE WHEN d.status='REVERSED' THEN 0 ELSE i.quantity-i.reversed_quantity END) "
        "FROM production_document_stages s "
        "JOIN business_documents d ON d.id=s.document_id AND d.production_run_id=s.production_run_id "
        "JOIN business_document_items i ON i.document_id=d.id JOIN materials m ON m.id=i.material_id "
        "WHERE s.production_run_id=? AND d.document_type='CPRK' AND d.status IN ('POSTED','PARTIALLY_REVERSED','REVERSED') "
        "GROUP BY s.stage_key,i.material_id,m.code,m.name"));
    totals.addBindValue(runId);
    if (!totals.exec()) { fail(error, totals.lastError().text()); return -1; }
    double receivedHere = 0;
    QMap<qlonglong, double> legacyByMaterial;
    QMap<qlonglong, QString> codes, names;
    QMap<QString, QSet<qlonglong>> postedMaterials;
    while (totals.next()) {
        const auto postedKey = totals.value(0).toString();
        const auto id = totals.value(1).toLongLong();
        const double quantity = totals.value(4).toDouble();
        postedMaterials[lineageOf(postedKey)].insert(id);
        if (lineageOf(postedKey) == lineageOf(key)) receivedHere += quantity;
        else if (quantity > 0 && postedKey != QStringLiteral("0") && isLegacyReceiptStage(postedKey)) {
            legacyByMaterial[id] += quantity;
            codes.insert(id, totals.value(2).toString());
            names.insert(id, totals.value(3).toString());
        }
    }
    if (legacyByMaterial.isEmpty()) return receivedHere;

    // Older clients tagged receipts with material-BOM occurrence keys. Credit
    // their stock to a process group only when exactly one group makes it.
    qlonglong materialId = 0;
    if (!receiptMaterial(db, runId, key, materialId, error)) return -1;
    if (!legacyByMaterial.contains(materialId)) return receivedHere;
    for (const auto &other : receiptStages()) {
        if (other.key == key || other.key == QStringLiteral("0")) continue;
        if (postedMaterials.contains(lineageOf(other.key))) {
            if (postedMaterials.value(lineageOf(other.key)).contains(materialId)) return receivedHere;
            continue;
        }
        if (other.materialId != materialId && other.code.compare(codes.value(materialId), Qt::CaseInsensitive) != 0
            && other.name != names.value(materialId)) continue;
        qlonglong otherId = 0;
        if (!receiptMaterial(db, 0, other.key, otherId, error)) return -1;
        if (otherId == materialId) return receivedHere;
    }
    return receivedHere + legacyByMaterial.value(materialId);
}

double ProductionTask::received(QSqlDatabase db, qlonglong runId, const QString &key, QString *error)
{
    QSqlQuery q(db);
    // Untagged receipts on legacy tasks are for the finished product. Keep
    // counting those units when the same run begins posting component issues.
    const bool finishedProduct = key == QStringLiteral("0");
    const QString condition = finishedProduct
        ? QStringLiteral("i.material_id=r.product_material_id AND (s.document_id IS NULL OR s.stage_key='0')")
        : QStringLiteral("s.stage_key=?");
    q.prepare(QStringLiteral("SELECT COALESCE(SUM(i.quantity-i.reversed_quantity),0) "
        "FROM business_documents d JOIN production_runs r ON r.id=d.production_run_id "
        "JOIN business_document_items i ON i.document_id=d.id "
        "LEFT JOIN production_document_stages s ON s.document_id=d.id AND s.production_run_id=r.id "
        "WHERE r.id=? AND d.document_type='CPRK' AND d.status IN ('POSTED','PARTIALLY_REVERSED') AND ") + condition);
    q.addBindValue(runId);
    if (!finishedProduct) q.addBindValue(key);
    if (!q.exec() || !q.next()) { fail(error, q.lastError().text()); return -1; }
    return q.value(0).toDouble();
}
