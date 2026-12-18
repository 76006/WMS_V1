#include "server/WebPermissions.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QSqlError>
#include <QSqlQuery>

namespace {
struct Module {
    QString key;
    QString name;
    QString group;
    QString filters;
    QString detailFilters;
    bool defaultOpen = true;
};

const QList<Module> modules = {
    {"stock", "库存查询", "库存管理", "q category module warehouse location", {}},
    {"ledger", "库存流水", "库存管理", "q from to number material batch sn warehouse location status", {}},
    {"transfer", "库存调拨", "库存管理", "q from to number status", "material batch sn warehouse location"},
    {"count", "库存盘点", "库存管理", "q from to number status", "material batch sn warehouse location"},
    {"materials", "物料档案", "基础资料", "q material status", {}},
    {"bom", "BOM 清单", "基础资料", "q material status", {}},
    {"inspection", "材料送检", "出入库", "q from to number status", "material batch supplier"},
    {"inbound", "入库记录", "出入库", "q from to number status", "material batch sn warehouse location supplier"},
    {"outbound", "出库记录", "出入库", "q from to number status", "material batch sn warehouse location"},
    {"shipment", "发货及签收", "出入库", "q from to status", "customer"},
    {"issue", "生产领料", "生产与借料", "q from to number status", "material batch sn warehouse location"},
    {"returns", "生产退料", "生产与借料", "q from to number status", "material batch sn warehouse location"},
    {"finished", "成品及半成品入库", "生产与借料", "q from to number status", "material batch sn warehouse location"},
    {"loans", "借料管理", "生产与借料", "q from to number status", "material batch sn warehouse location"},
    {"batches", "批次追溯", "追溯与统计", "q material batch supplier", {}},
    {"serials", "SN 追溯", "追溯与统计", "q sn material batch number status", {}},
    {"statistics", "出入库统计", "追溯与统计", "q year month material", {}},
    {"forms", "历史表单", "表单与附件", "q from to number status", {}},
    {"attachments", "附件查看", "表单与附件", "q from to number status", {}, false},
    {"audit", "操作日志", "系统", "q from to", {}, false}
};

bool valid(const QJsonObject &flags)
{
    if (flags.size() != modules.size()) return false;
    for (const auto &module : modules) {
        const auto p = flags.value(module.key).toObject();
        if (p.size() != 3 || !p.value("view").isBool() || !p.value("detail").isBool()
            || !p.value("export").isBool()) return false;
        if (!p.value("view").toBool() && (p.value("detail").toBool() || p.value("export").toBool()))
            return false;
    }
    return true;
}

QString encode(const QJsonObject &flags)
{
    return QString::fromUtf8(QJsonDocument(flags).toJson(QJsonDocument::Compact));
}
}

bool WebPermissions::initialize(QSqlDatabase db, QString *error)
{
    // Keep the policy outside the set of legacy business tables replaced during imports.
    QSqlQuery q(db);
    if (!db.transaction()) { *error = db.lastError().text(); return false; }
    const auto fail = [&] {
        *error = q.lastError().text();
        db.rollback();
        return false;
    };
    if (!q.exec("SELECT pg_advisory_xact_lock(1977011603)") ||
        !q.exec("SELECT to_regclass('wms_lan.web_permissions')") || !q.next()) return fail();
    if (q.value(0).isNull()) {
        if (!q.exec("CREATE TABLE wms_lan.web_permissions (id int PRIMARY KEY CHECK (id=1),"
                    "version bigint NOT NULL, permissions jsonb NOT NULL)")) return fail();
        QJsonObject defaults;
        for (const auto &module : modules) {
            const bool enabled = module.defaultOpen;
            defaults.insert(module.key, QJsonObject{{"view", enabled}, {"detail", enabled}, {"export", enabled}});
        }
        q.prepare("INSERT INTO wms_lan.web_permissions VALUES (1,1,?::jsonb)");
        q.addBindValue(encode(defaults));
        if (!q.exec()) return fail();
    }
    q.finish();
    if (db.commit()) return true;
    *error = db.lastError().text();
    db.rollback();
    return false;
}

WebPermissions WebPermissions::read(QSqlDatabase db)
{
    QSqlQuery q(db);
    if (!q.exec("SELECT version,permissions::text FROM wms_lan.web_permissions WHERE id=1") || !q.next())
        return {};
    const auto p = QJsonDocument::fromJson(q.value(1).toByteArray()).object();
    if (!valid(p)) return {};
    return {q.value(0).toString(), p};
}

QJsonObject WebPermissions::save(QSqlDatabase db, const QJsonObject &args)
{
    const auto p = args.value("permissions").toObject();
    const auto version = args.value("version").toString().toLongLong();
    if (!valid(p) || version <= 0) return {{"error", "网页权限配置无效，请重新加载。"}};
    QSqlQuery q(db);
    q.prepare("UPDATE wms_lan.web_permissions SET permissions=?::jsonb,version=version+1 "
              "WHERE id=1 AND version=? RETURNING version");
    q.addBindValue(encode(p));
    q.addBindValue(version);
    if (!q.exec()) return {{"error", "保存网页权限失败。"}};
    if (!q.next()) return {{"error", "网页权限已被其他管理员修改，请重新打开网页权限管理。"}};
    return {{"version", q.value(0).toString()}};
}

QJsonObject WebPermissions::menu() const
{
    if (version.isEmpty()) return {{"error", "网页权限暂时无法读取，请稍后重试。"}};
    QJsonArray items;
    for (const auto &module : modules) {
        auto item = flags.value(module.key).toObject();
        QStringList filters = module.filters.split(' ', Qt::SkipEmptyParts);
        if (module.key == "shipment") {
            const auto outbound = flags.value("outbound").toObject();
            if (outbound.value("view").toBool()) filters << "number";
            if (item.value("detail").toBool() && outbound.value("detail").toBool())
                filters << "material" << "batch" << "sn" << "warehouse" << "location";
        }
        if (item.value("detail").toBool()) {
            filters += module.detailFilters.split(' ', Qt::SkipEmptyParts);
            if (module.key == "outbound" && flags.value("shipment").toObject().value("detail").toBool())
                filters << "customer";
        }
        if ((module.key == "batches" || module.key == "serials") &&
            flags.value("stock").toObject().value("view").toBool()) {
            filters << "warehouse" << "location";
            if (module.key == "batches") filters << "status";
        }
        item.insert("key", module.key);
        item.insert("name", module.name);
        item.insert("group", module.group);
        item.insert("defaultOpen", module.defaultOpen);
        item.insert("filters", QJsonArray::fromStringList(filters));
        items.append(item);
    }
    return {{"modules", items}, {"version", version}};
}
