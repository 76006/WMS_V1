#include "server/WebData.h"

#include <QDate>
#include <QJsonArray>
#include <QRegularExpression>
#include <utility>

namespace {
// Only the expressions come from the query definitions. All search values are bound.
struct Filters
{
    QString sql = " WHERE TRUE ";
    QVariantList args;

    void add(const QString &expression, const QVariant &value)
    {
        sql += " AND (" + expression + ") ";
        args.append(value);
    }

    void search(const QString &columns, const QString &value)
    {
        if (!value.isEmpty())
            add("concat_ws(' ', " + columns + ") ILIKE ?", webPattern(value));
    }

    void status(const QString &column, const WebRequest &r)
    {
        if (!r.param("status").isEmpty()) add(column + " = ?", r.param("status"));
    }

    void dates(const QString &column, const WebRequest &r)
    {
        if (!r.param("from").isEmpty()) add("left(" + column + ",10) >= ?", r.param("from"));
        if (!r.param("to").isEmpty()) add("left(" + column + ",10) <= ?", r.param("to"));
    }

    void position(const WebRequest &r)
    {
        search("w.code,w.name", r.param("warehouse"));
        search("loc.code,loc.name", r.param("location"));
    }
};

bool visible(const WebRequest &r, const QString &key)
{
    return r.canView(key) && (!r.exporting || r.canExport(key));
}

bool details(const WebRequest &r)
{
    return r.allowed(r.key) && (!r.id.isEmpty() || r.exporting);
}

WebResult invalid(const QString &reason)
{
    WebResult result;
    result.status = 400;
    result.error = reason;
    return result;
}

const QString materialFields = "m.code,m.name,m.specification";

// Keep all internal join keys out of the response, even when a target is disabled.
void navigation(const WebRequest &r, WebTable &table)
{
    if (r.exporting) {
        table.meta.clear();
        return;
    }
    for (QJsonObject &row : table.meta) {
        const QJsonObject fields = row;
        row = {};
        if (fields.contains("id")) row["id"] = fields.value("id");
        if (!r.canDetail(r.key)) continue;
        if (!fields.value("image").toString().isEmpty()) row["image"] = fields.value("image");
        QJsonArray links;
        const auto link = [&](const QString &key, const QString &label, const QString &value) {
            if (!key.isEmpty() && !value.isEmpty() && r.canDetail(key))
                links.append(QJsonObject{{"key",key},{"label",label},{"id",value}});
        };
        link("materials", "物料档案", fields.value("mid").toString());
        link("batches", "批次追溯", fields.value("bid").toString());
        link("ledger", "库存流水", fields.value("lid").toString());
        const QString doc = fields.value("doc").toString();
        const QString type = fields.value("type").toString();
        link(webDocumentKey(type), "查看原单", doc);
        if (type == "XSCK") link("shipment", "发货及签收", doc);
        const QString number = fields.value("number").toString();
        if (!number.isEmpty() && r.canView("ledger"))
            links.append(QJsonObject{{"key","ledger"},{"label","关联流水"},
                                     {"filters",QJsonObject{{"exactNumber",number}}}});
        if (r.canView("ledger") && (fields.contains("stock") || fields.contains("material"))) {
            QJsonObject filters;
            if (fields.contains("stock")) filters["stockId"] = fields.value("stock");
            else filters["materialId"] = fields.value("material");
            links.append(QJsonObject{{"key","ledger"},{"label","库存流水"},{"filters",filters}});
        }
        if (fields.contains("snledger") && r.canView("serials") && r.canDetail("ledger"))
            links.append(QJsonObject{{"key","serials"},{"label","SN 追溯"},
                                     {"filters",QJsonObject{{"ledgerId",fields.value("snledger")}}}});
        if (!links.isEmpty()) row["links"] = links;
    }
}

bool append(const WebRequest &r, WebResult &out, const QString &name, const QString &sql,
            const QVariantList &args, bool main = false)
{
    WebTable table;
    table.name = name;
    if (!webQuery(r, sql, args, table, out, main)) return false;
    navigation(r, table);
    out.tables.append(std::move(table));
    return !main || !out.tables.first().rows.isEmpty();
}

bool stockBreakdown(const WebRequest &r, WebResult &out, const QString &condition)
{
    if (!r.allowed("stock") || r.id.isEmpty() || r.exporting) return true;
    return append(r, out, "分仓库存", QStringLiteral(R"SQL(
        SELECT w.name AS 仓库,loc.code::text AS 库位,loc.name AS 库位名称,s.batch_no AS 批次,
               s.quantity AS 在库可用,s.loaned_quantity AS 借出未还,s.total_quantity AS 库存合计,
               m.unit AS 单位,s.updated_at AS 更新时间,b.id AS _bid,
               s.id AS _stock
        FROM stock_with_loans s JOIN materials m ON m.id=s.material_id
        JOIN warehouses w ON w.id=s.warehouse_id JOIN locations loc ON loc.id=s.location_id
        LEFT JOIN batches b ON b.material_id=s.material_id AND b.batch_no=s.batch_no
        WHERE )SQL") + condition + " ORDER BY w.code,loc.code,s.batch_no,s.id", {r.id});
}

WebResult materials(const WebRequest &r)
{
    Filters f;
    const QString status = "CASE m.is_active WHEN 1 THEN '启用' ELSE '停用' END";
    if (!r.id.isEmpty()) f.add("m.id=?", r.id);
    else {
        f.search(materialFields + ",c.name,m.processing_method,m.brand", r.param("q"));
        f.search(materialFields, r.param("material"));
        f.status(status, r);
    }
    const bool stock = visible(r, "stock");
    QString sql = QStringLiteral(R"SQL(
        SELECT m.id AS _id,m.id AS _material,m.code::text AS 物料编码,m.name AS 物料名称,m.specification AS 规格型号,
               m.unit AS 单位,coalesce(c.name,'未分类') AS 物料类别,m.processing_method AS 加工方式,
               m.brand AS "品牌/最新供应商",m.unit_usage AS 单台用量,
    )SQL") + status + " AS 物料状态";
    if (stock)
        sql += ",coalesce(s.available,0) AS 在库可用,coalesce(s.loaned,0) AS 借出未还,"
               "coalesce(s.total,0) AS 库存合计";
    if (details(r)) {
        sql += QStringLiteral(R"SQL(
            ,m.minimum_stock AS 最低库存,
            CASE m.require_batch WHEN 1 THEN '是' ELSE '否' END AS 批次管理,
            CASE m.require_serial WHEN 1 THEN '是' ELSE '否' END AS "SN管理",
            w.name AS 默认仓库,loc.code::text AS 默认库位,m.notes AS 备注,
            m.created_at AS 创建时间,m.updated_at AS 更新时间
        )SQL");
        if (!r.exporting)
            sql += ",CASE WHEN EXISTS(SELECT 1 FROM material_images WHERE material_id=m.id)"
                   " THEN '/web/file?key=materials&id='||m.id::text END AS _image";
    }
    sql += " FROM materials m LEFT JOIN material_categories c ON c.id=m.category_id ";
    if (details(r))
        sql += "LEFT JOIN warehouses w ON w.id=m.default_warehouse_id "
               "LEFT JOIN locations loc ON loc.id=m.default_location_id ";
    if (stock)
        sql += "LEFT JOIN (SELECT material_id,sum(quantity) available,sum(loaned_quantity) loaned,"
               "sum(total_quantity) total FROM stock_with_loans GROUP BY material_id) s ON s.material_id=m.id ";
    WebResult out;
    if (append(r, out, "物料档案", sql + f.sql + " ORDER BY m.code,m.id", f.args, true))
        stockBreakdown(r, out, "s.material_id=?");
    return out;
}

// Both formats become ordered component paths. JSON groups can be named stages
// without a material number, and their quantity defaults to one.
WebResult bom(const WebRequest &r)
{
    Filters f;
    if (!r.id.isEmpty()) f.add("t.id=?", r.id);
    else {
        const QString item = r.allowed("bom") ? ",t.code,t.name,t.module,cm.specification" : "";
        f.search(materialFields + ",t.kind" + item, r.param("q"));
        f.search(materialFields + item, r.param("material"));
        f.status("t.kind", r);
    }
    const QString tree = QStringLiteral(R"SQL(
        WITH RECURSIVE items AS (
            SELECT b.*,row_number() OVER (PARTITION BY product_material_id,parent_item_id
                                          ORDER BY sort_order,id) AS pos
            FROM material_bom_items b
        ), parts AS (
            SELECT i.id,i.product_material_id,i.component_material_id,i.quantity,
                   i.quantity AS total,ARRAY[i.pos] AS path
            FROM items i WHERE i.parent_item_id IS NULL
            UNION ALL
            SELECT i.id,i.product_material_id,i.component_material_id,i.quantity,
                   p.total*i.quantity,p.path||i.pos
            FROM parts p JOIN items i ON i.parent_item_id=p.id AND i.product_material_id=p.product_material_id
        ), stages AS (
            SELECT b.product_material_id,n.node,ARRAY[n.pos] AS path,
                   coalesce(nullif(trim(n.node->>'name'),''),trim(n.node->>'code')) AS module,
                   coalesce((n.node->>'quantity')::numeric,1) AS total
            FROM process_boms b
            CROSS JOIN LATERAL jsonb_array_elements(coalesce(b.payload::jsonb->'nodes',
                b.payload::jsonb->'groups')) WITH ORDINALITY n(node,pos)
            UNION ALL
            SELECT s.product_material_id,n.node,s.path||n.pos,s.module,
                   s.total*coalesce((n.node->>'quantity')::numeric,1)
            FROM stages s CROSS JOIN LATERAL jsonb_array_elements(s.node->'items')
                 WITH ORDINALITY n(node,pos)
        ), nodes AS (
            SELECT 'M'||p.product_material_id AS id,'成品 BOM' AS kind,p.product_material_id,
                   p.path,'' AS module,c.id AS mid,c.code::text AS code,c.name,p.quantity,p.total
            FROM parts p JOIN materials c ON c.id=p.component_material_id
            UNION ALL
            SELECT 'P'||s.product_material_id,'工艺 BOM',s.product_material_id,s.path,s.module,
                   c.id,trim(s.node->>'code'),coalesce(nullif(trim(s.node->>'name'),''),c.name),
                   coalesce((s.node->>'quantity')::numeric,1),s.total
            FROM stages s LEFT JOIN materials c ON c.code=trim(s.node->>'code')::public.citext
        ), matched AS (
            SELECT t.*,m.code::text AS product_code,m.name AS product,m.specification AS model,
                   cm.specification,cm.unit,cm.processing_method
            FROM nodes t JOIN materials m ON m.id=t.product_material_id
            LEFT JOIN materials cm ON cm.id=t.mid
    )SQL") + f.sql + ") ";
    WebResult out;
    if (!append(r, out, "BOM 清单", tree + QStringLiteral(R"SQL(
        SELECT id AS _id,product_material_id AS _mid,product_code AS 成品编码,product AS 成品名称,
               model AS 规格型号,kind AS 清单类型,count(*) AS 匹配节点数
        FROM matched GROUP BY id,product_material_id,product_code,product,model,kind
        ORDER BY product_code,id
    )SQL"), f.args, true) || !details(r)) return out;
    QString nodes = QStringLiteral(R"SQL(
        SELECT mid AS _mid,product_code AS 成品编码,product AS 成品名称,kind AS 清单类型,
               array_to_string(path,'.') AS 层级,module AS 所属模块,code AS 物料编码,
               name AS "物料/工艺组",specification AS 规格型号,unit AS 单位,
               quantity AS 本级用量,total AS 累计用量,processing_method AS 加工方式
    )SQL");
    if (visible(r, "stock"))
        nodes += ",CASE WHEN mid IS NOT NULL THEN coalesce((SELECT sum(s.quantity)"
                 " FROM stock_balances s WHERE s.material_id=mid),0) END AS 在库可用";
    append(r, out, "BOM 层级明细", tree + nodes + " FROM matched ORDER BY product_code,id,path", f.args);
    return out;
}

// Reversals and loan returns open the original document. Legacy issues share
// some type codes with ordinary outbound documents.
const QString originJoin = QStringLiteral(R"SQL(
    LEFT JOIN business_documents orig ON orig.id=CASE
        WHEN d.document_type IN ('CX','MATERIAL_LOAN_RETURN') THEN d.source_document_id ELSE d.id END
)SQL");
const QString originFields = QStringLiteral(R"SQL(
    orig.id AS _doc,CASE WHEN orig.document_type IN ('WXLY','YPLY','QTCK')
        AND (orig.purpose LIKE '%领料%' OR EXISTS(
            SELECT 1 FROM document_forms fm WHERE fm.document_id=orig.id AND fm.form_kind='productionIssue'))
        THEN 'SCLL' WHEN orig.document_type IN ('WXLY','YPLY') THEN 'QTCK'
        ELSE orig.document_type END AS _type
)SQL");
const QString ledgerType = QStringLiteral(R"SQL(
    CASE l.business_type WHEN 'CGRK' THEN '采购入库' WHEN 'QTRK' THEN '其他入库'
        WHEN 'QC' THEN '期初入库' WHEN 'SCWG' THEN '生产完工入库' WHEN 'TLRK' THEN '退料入库'
        WHEN 'SCLL' THEN '生产领料' WHEN 'SHLL' THEN '售后领料' WHEN 'YFLL' THEN '研发领料'
        WHEN 'QTLL' THEN '其他领料' WHEN 'SCTL' THEN '生产退料' WHEN 'CPRK' THEN '成品及半成品入库'
        WHEN 'XSCK' THEN '销售出库' WHEN 'SHCK' THEN '售后/维修出库' WHEN 'YFCK' THEN '研发出库'
        WHEN 'QTCK' THEN '其他出库' WHEN 'MATERIAL_LOAN_OUT' THEN '借料出库'
        WHEN 'MATERIAL_LOAN_RETURN' THEN '借料归还' WHEN 'CX' THEN '撤销'
        WHEN 'DB-OUT' THEN '调拨出库' WHEN 'DB-IN' THEN '调拨入库'
        WHEN 'CX-DB-OUT' THEN '撤销调拨出库' WHEN 'CX-DB-IN' THEN '撤销调拨入库'
        WHEN 'PD-PY' THEN '盘盈' WHEN 'PD-PK' THEN '盘亏' ELSE l.business_type END
)SQL");
const QString ledgerStatus = QStringLiteral(R"SQL(
    CASE WHEN d.document_type='CX' THEN '撤销流水' WHEN d.status='REVERSED' THEN '已撤销'
         WHEN d.status='PARTIALLY_REVERSED' THEN '部分撤销'
         WHEN d.status='DRAFT' THEN '草稿' ELSE '正常' END
)SQL");

// A movement with multiple serials must contribute its quantity just once.
const QString serialsForMovement = QStringLiteral(R"SQL(
    LEFT JOIN LATERAL (
        SELECT string_agg(sn.serial_no::text,'、' ORDER BY sn.serial_no) AS numbers
        FROM inventory_ledger_serials x JOIN serial_numbers sn ON sn.id=x.serial_id
        WHERE x.ledger_id=l.id
    ) sns ON TRUE
)SQL");

QString movementSql(const WebRequest &r, bool main)
{
    const QString id = main ? "l.id AS _id" : "l.id AS _lid";
    QString sql = "SELECT " + id + ",l.material_id AS _mid,b.id AS _bid," + originFields
        + ",d.document_date AS 业务日期,l.occurred_at AS 操作时间,d.document_no::text AS 单据号,"
        + ledgerType + " AS 业务类型," + ledgerStatus + QStringLiteral(R"SQL(
         AS 单据状态,m.code::text AS 物料编码,m.name AS 物料名称,m.specification AS 规格型号,
         l.batch_no AS 批次,coalesce(sns.numbers,l.serial_no) AS "SN",
         l.quantity_in AS 入库数量,l.quantity_out AS 出库数量,m.unit AS 单位,
         l.quantity_before AS 操作前库存,l.quantity_after AS 操作后库存,
         w.name AS 仓库,loc.code::text AS 库位,u.display_name AS 操作人,
         CASE WHEN orig.id<>d.id THEN orig.document_no::text END AS 原单号,
         CASE WHEN sns.numbers IS NOT NULL THEN l.id END AS _snledger
    )SQL");
    if (details(r) && r.allowed("ledger")) {
        sql += ",pr.batch_no::text AS 生产批次,d.handler_name AS 经办人,i.line_number AS 行号";
        if (r.allowed("inbound")) sql += ",coalesce(nullif(ps.supplier,''),orig.supplier) AS 供应商";
        if (r.allowed("shipment")) sql += ",sale.customer_company AS 客户";
        if (r.allowed("transfer"))
            sql += ",tw.name AS 对方仓库,tl.code::text AS 对方库位";
    }
    sql += QStringLiteral(R"SQL(
        FROM inventory_ledger l JOIN business_documents d ON d.id=l.document_id
        JOIN materials m ON m.id=l.material_id JOIN warehouses w ON w.id=l.warehouse_id
        JOIN locations loc ON loc.id=l.location_id JOIN users u ON u.id=l.operator_id
        LEFT JOIN batches b ON b.material_id=l.material_id AND b.batch_no=l.batch_no
    )SQL") + originJoin + serialsForMovement;
    if (details(r) && r.allowed("ledger")) {
        sql += " JOIN business_document_items i ON i.id=l.document_item_id "
               " LEFT JOIN production_runs pr ON pr.id=orig.production_run_id ";
        if (r.allowed("inbound"))
            sql += " LEFT JOIN purchase_item_suppliers ps ON ps.document_item_id="
                   "CASE WHEN d.document_type='CX' THEN i.source_item_id ELSE i.id END ";
        if (r.allowed("shipment"))
            sql += " LEFT JOIN sales_outbound_details sale ON sale.document_id=orig.id ";
        if (r.allowed("transfer"))
            sql += " LEFT JOIN inventory_ledger other ON other.document_item_id=l.document_item_id "
                   "AND other.id<>l.id AND d.stock_direction='TRANSFER' "
                   " LEFT JOIN warehouses tw ON tw.id=other.warehouse_id "
                   " LEFT JOIN locations tl ON tl.id=other.location_id ";
    }
    return sql;
}

WebResult ledger(const WebRequest &r)
{
    Filters f;
    if (!r.id.isEmpty()) f.add("l.id=?", r.id);
    else {
        if (!r.param("stockId").isEmpty()) {
            if (!r.allowed("stock")) return {{},false,"当前权限不允许关联库存，请取消关联。",403};
            f.add("EXISTS (SELECT 1 FROM stock_balances b0 WHERE b0.id=? AND b0.material_id=l.material_id "
                  "AND b0.warehouse_id=l.warehouse_id AND b0.location_id=l.location_id AND b0.batch_no=l.batch_no)",
                  r.param("stockId").toLongLong());
        }
        if (!r.param("materialId").isEmpty()) {
            if (!r.allowed("materials")) return {{},false,"当前权限不允许关联物料，请取消关联。",403};
            f.add("l.material_id=?",r.param("materialId").toLongLong());
        }
        if (!r.param("exactNumber").isEmpty()) f.add("d.document_no=?",r.param("exactNumber"));
        f.search("d.document_no," + materialFields + ",l.batch_no,sns.numbers,l.serial_no,"
                 "w.name,loc.code,u.display_name,l.business_type," + ledgerType, r.param("q"));
        f.search(materialFields, r.param("material"));
        f.search("d.document_no", r.param("number"));
        f.search("l.batch_no", r.param("batch"));
        f.search("sns.numbers,l.serial_no", r.param("sn"));
        f.dates("d.document_date", r);
        f.position(r);
        f.status(ledgerStatus, r);
    }
    WebResult out;
    if (!append(r, out, "库存流水", movementSql(r, true) + f.sql + " ORDER BY l.id DESC", f.args, true)
        || r.id.isEmpty() || r.exporting) return out;
    // The transfer service fills reversal_of_ledger_id. Other reversals record
    // the source on the document item instead.
    append(r, out, "原流水与撤销流水", movementSql(r, false) + QStringLiteral(R"SQL(
        WHERE EXISTS (
            SELECT 1 FROM inventory_ledger x
            JOIN business_documents xd ON xd.id=x.document_id
            JOIN business_document_items xi ON xi.id=x.document_item_id
            WHERE x.id=? AND (x.reversal_of_ledger_id=l.id OR l.reversal_of_ledger_id=x.id OR (
                x.warehouse_id=l.warehouse_id AND x.location_id=l.location_id AND
                ((xd.document_type='CX' AND xi.source_item_id=l.document_item_id) OR
                 (d.document_type='CX' AND i.source_item_id=x.document_item_id)))))
        ORDER BY l.id
    )SQL"), {r.id});
    return out;
}

WebResult batches(const WebRequest &r)
{
    const bool stock = visible(r, "stock");
    const bool ledger = visible(r, "ledger");
    const bool made = r.allowed("finished");
    const bool used = r.allowed("issue");
    const QString status = "CASE WHEN coalesce(s.available,0)>0.0000001 THEN '有库存' ELSE '已用完' END";
    Filters places;
    if (stock && r.id.isEmpty()) places.position(r);
    QString scope = "WITH places AS (SELECT loc.id FROM locations loc JOIN warehouses w "
                    "ON w.id=loc.warehouse_id " + places.sql + ") ";
    QString summary = "SELECT b.id AS _id,m.id AS _mid,m.code::text AS 物料编码,m.name AS 物料名称,"
                      "m.specification AS 规格型号,b.batch_no AS 库存批号,b.supplier AS 供应商,"
                      "b.first_in_at AS 首次入库,m.unit AS 单位";
    QString source = " FROM batches b JOIN materials m ON m.id=b.material_id ";
    if (stock) {
        summary += ",coalesce(s.available,0) AS 在库可用,coalesce(s.loaned,0) AS 借出未还,"
                   "coalesce(s.total,0) AS 库存合计,coalesce(s.bins,0) AS 库位数," + status + " AS 状态";
        source += QStringLiteral(R"SQL(
            LEFT JOIN (SELECT material_id,batch_no,sum(quantity) available,sum(loaned_quantity) loaned,
                              sum(total_quantity) total,count(*) FILTER (WHERE quantity>0) bins
                       FROM stock_with_loans WHERE location_id IN (SELECT id FROM places)
                       GROUP BY material_id,batch_no) s
                  ON s.material_id=b.material_id AND s.batch_no=b.batch_no
        )SQL");
    }
    if (ledger) {
        summary += ",h.last_at AS 最后变动";
        source += " LEFT JOIN (SELECT material_id,batch_no,max(occurred_at) last_at FROM inventory_ledger "
                  "WHERE location_id IN (SELECT id FROM places) GROUP BY material_id,batch_no) h "
                  "ON h.material_id=b.material_id AND h.batch_no=b.batch_no ";
    }
    QString search = materialFields + ",b.batch_no,b.supplier";
    if (made || used) {
        if (made) {
            summary += ",p.produced AS 入库所属生产批次";
            search += ",p.produced";
        }
        if (used) {
            summary += ",p.consumed AS 使用生产批次";
            search += ",p.consumed";
        }
        source += QStringLiteral(R"SQL(
            LEFT JOIN (
                SELECT material_id,batch_no,
                    string_agg(plan || CASE WHEN active THEN '' ELSE '（入库已撤销）' END,'、' ORDER BY plan)
                        FILTER (WHERE document_type='CPRK') AS produced,
                    string_agg(plan || CASE WHEN active THEN '' ELSE '（无净领用量）' END,'、' ORDER BY plan)
                        FILTER (WHERE document_type='SCLL') AS consumed
                FROM (
                    SELECT i.material_id,i.batch_no,d.document_type,pr.batch_no::text AS plan,
                           bool_or(d.status<>'REVERSED' AND i.quantity-i.reversed_quantity-i.returned_quantity>0.0000001) AS active
                    FROM business_document_items i JOIN business_documents d ON d.id=i.document_id
                    JOIN production_runs pr ON pr.id=d.production_run_id
                    WHERE d.document_type IN ('CPRK','SCLL') AND d.status<>'DRAFT'
                      AND i.location_id IN (SELECT id FROM places)
                    GROUP BY i.material_id,i.batch_no,d.document_type,pr.batch_no
                ) lots GROUP BY material_id,batch_no
            ) p ON p.material_id=b.material_id AND p.batch_no=b.batch_no
        )SQL");
    }
    Filters f;
    if (!r.id.isEmpty()) f.add("b.id=?", r.id);
    else {
        f.search(search, r.param("q"));
        f.search(materialFields, r.param("material"));
        f.search("b.batch_no", r.param("batch"));
        f.search("b.supplier", r.param("supplier"));
        if (stock) f.status(status, r);
        if (!places.args.isEmpty())
            f.sql += ledger ? " AND (s.material_id IS NOT NULL OR h.material_id IS NOT NULL) "
                            : " AND s.material_id IS NOT NULL ";
    }
    const auto args = places.args + f.args;
    WebResult out;
    if (!append(r, out, "批次追溯", scope + summary + source + f.sql + " ORDER BY m.code,b.batch_no,b.id",
                args, true) || !details(r) || !stockBreakdown(r, out, "b.id=?")) return out;
    if (ledger)
        append(r, out, "批次流水", scope + ", selected AS (SELECT b.material_id,b.batch_no " + source
               + f.sql + ") " + movementSql(r, false) + " JOIN selected t ON t.material_id=l.material_id "
                 "AND t.batch_no=l.batch_no WHERE l.location_id IN (SELECT id FROM places) ORDER BY l.id", args);
    return out;
}

WebResult serials(const WebRequest &r)
{
    const bool stock = visible(r, "stock");
    const QString status = QStringLiteral(R"SQL(
        CASE sn.status WHEN 'IN_STOCK' THEN '在库' WHEN 'OUTBOUND' THEN '已出库'
                       WHEN 'CONSUMED' THEN '已消耗' WHEN 'SCRAPPED' THEN '已报废'
                       WHEN 'VOIDED' THEN '已作废' END
    )SQL");
    QString summary = "SELECT sn.id AS _id,m.id AS _mid,b.id AS _bid," + originFields
        + ",sn.serial_no::text AS \"SN\",m.code::text AS 物料编码,m.name AS 物料名称,"
          "m.specification AS 规格型号,sn.batch_no AS 批次,sn.production_batch AS 生产批次,"
        + status + " AS 状态,sn.inbound_at AS 入库时间,sn.outbound_at AS 出库时间,"
          "d.document_no::text AS 最近单据";
    QString source = " FROM serial_numbers sn JOIN materials m ON m.id=sn.material_id "
                     " LEFT JOIN batches b ON b.material_id=m.id AND b.batch_no=sn.batch_no "
                     " LEFT JOIN business_documents d ON d.id=sn.last_document_id " + originJoin;
    if (stock) {
        summary += ",w.name AS 仓库,loc.code::text AS 库位";
        source += " LEFT JOIN warehouses w ON w.id=sn.warehouse_id LEFT JOIN locations loc ON loc.id=sn.location_id ";
    }
    Filters f;
    if (!r.id.isEmpty()) f.add("sn.id=?", r.id);
    else {
        if (!r.param("ledgerId").isEmpty()) {
            if (!r.allowed("ledger")) return {{},false,"当前权限不允许关联流水，请取消关联。",403};
            f.add("EXISTS(SELECT 1 FROM inventory_ledger_serials x WHERE x.serial_id=sn.id AND x.ledger_id=?)",
                  r.param("ledgerId").toLongLong());
        }
        f.search(materialFields + ",sn.serial_no,sn.batch_no,sn.production_batch,d.document_no", r.param("q"));
        f.search("sn.serial_no", r.param("sn"));
        f.search(materialFields, r.param("material"));
        f.search("sn.batch_no,sn.production_batch", r.param("batch"));
        const QString number = r.param("number");
        if (!number.isEmpty() && visible(r, "ledger"))
            f.add("EXISTS(SELECT 1 FROM inventory_ledger_serials x JOIN inventory_ledger il ON il.id=x.ledger_id "
                  "JOIN business_documents h ON h.id=il.document_id "
                  "WHERE x.serial_id=sn.id AND h.document_no::text ILIKE ?)", webPattern(number));
        else
            f.search("d.document_no", number);
        f.status(status, r);
        if (stock) f.position(r);
    }
    WebResult out;
    if (!append(r, out, "SN 追溯", summary + source + f.sql + " ORDER BY sn.id DESC", f.args, true)
        || !details(r)) return out;
    if (visible(r, "ledger")) {
        const QString selected = "WITH selected AS (SELECT sn.id " + source + f.sql + ") ";
        if (!append(r, out, "SN 生命周期", selected + movementSql(r, false) + QStringLiteral(R"SQL(
            WHERE EXISTS(SELECT 1 FROM inventory_ledger_serials x JOIN selected t ON t.id=x.serial_id
                         WHERE x.ledger_id=l.id) ORDER BY l.id
        )SQL"), f.args)) return out;
    }
    if (!r.id.isEmpty() && !r.exporting && r.allowed("issue"))
        append(r, out, "生产关联", QStringLiteral(R"SQL(
            SELECT d.id AS _doc,d.document_type AS _type,d.document_no::text AS 领料单号,
                   pr.batch_no::text AS 生产批次,pr.product_name AS 成品名称,m.code::text AS 物料编码,
                   m.name AS 物料名称,i.batch_no AS 领用批次,
                   CASE WHEN d.status='REVERSED' THEN 0 ELSE greatest(0,i.quantity-i.reversed_quantity-i.returned_quantity)
                   END AS 净领用量,m.unit AS 单位
            FROM production_runs pr JOIN business_documents d ON d.production_run_id=pr.id
            JOIN business_document_items i ON i.document_id=d.id JOIN materials m ON m.id=i.material_id
            WHERE d.document_type='SCLL' AND d.status<>'DRAFT' AND pr.id IN (
                SELECT doc.production_run_id FROM serial_numbers sn
                JOIN inventory_ledger_serials x ON x.serial_id=sn.id
                JOIN inventory_ledger l ON l.id=x.ledger_id JOIN business_documents doc ON doc.id=l.document_id
                WHERE sn.id=? AND sn.production_batch=pr.batch_no::text)
            ORDER BY d.id,i.line_number
        )SQL"), {r.id});
    return out;
}

WebResult loans(const WebRequest &r)
{
    Filters f;
    const bool lines = r.allowed("loans");
    const QString status = "CASE WHEN ml.return_document_id IS NOT NULL THEN '已归还' "
                           "WHEN ml.due_date<=current_date::text THEN '到期待还' ELSE '借出未还' END";
    if (!r.id.isEmpty()) {
        f.add("ml.id=?", r.id);
    } else {
        QString search = "d.document_no,ml.department,ml.borrower,ret.document_no,ml.returner";
        if (lines) {
            search += "," + materialFields + ",i.batch_no,sns.numbers";
            f.search(materialFields, r.param("material"));
            f.search("i.batch_no", r.param("batch"));
            f.search("sns.numbers", r.param("sn"));
            f.position(r);
        }
        f.search(search, r.param("q"));
        f.search("d.document_no,ret.document_no", r.param("number"));
        f.dates("d.document_date", r);
        // Outstanding includes overdue loans on the desktop.
        if (r.param("status") == "借出未还") f.sql += " AND ml.return_document_id IS NULL ";
        else f.status(status, r);
    }
    QString source = QStringLiteral(R"SQL(
        FROM material_loans ml JOIN business_documents d ON d.id=ml.id
        LEFT JOIN business_documents ret ON ret.id=ml.return_document_id
        JOIN business_document_items i ON i.document_id=ml.id
    )SQL");
    if (lines)
        source += QStringLiteral(R"SQL(
            JOIN materials m ON m.id=i.material_id
            LEFT JOIN warehouses w ON w.id=i.warehouse_id LEFT JOIN locations loc ON loc.id=i.location_id
            LEFT JOIN LATERAL (
                SELECT string_agg(sn.serial_no::text,'、' ORDER BY sn.serial_no) AS numbers
                FROM inventory_ledger l JOIN inventory_ledger_serials x ON x.ledger_id=l.id
                JOIN serial_numbers sn ON sn.id=x.serial_id WHERE l.document_item_id=i.id
            ) sns ON TRUE
        )SQL");
    const QString scope = "WITH matched AS (SELECT ml.id AS loan_id,i.id AS item_id " + source + f.sql + ") ";
    QString summary = "SELECT ml.id AS _id,d.document_no::text AS _number,d.document_date AS 借料日期,"
                      "d.document_no::text AS 单号," + status + QStringLiteral(R"SQL(
        AS 状态,ml.department AS 借料部门,ml.borrower AS 借料人,ml.initial_due_date AS 初始到期日,
        ml.due_date AS 预计归还日期,coalesce(ren.days,0) AS 累计续借天数,
        ret.document_no::text AS 归还单号,ml.returner AS 归还人,ml.returned_at AS 归还时间,
        t.n AS 匹配明细行数
    )SQL");
    if (details(r)) summary += ",ml.reason AS 借料原因,d.notes AS 备注,ren.history AS 续借记录";
    summary += QStringLiteral(R"SQL(
        FROM (SELECT loan_id,count(*) AS n FROM matched GROUP BY loan_id) t
        JOIN material_loans ml ON ml.id=t.loan_id JOIN business_documents d ON d.id=ml.id
        LEFT JOIN business_documents ret ON ret.id=ml.return_document_id
        LEFT JOIN LATERAL (
            SELECT sum(r.days) AS days,
                   string_agg(concat(r.created_at,' ',u.display_name,' 续借 ',r.days,' 天，',
                       r.previous_due_date,' → ',r.new_due_date),chr(10) ORDER BY r.id) AS history
            FROM material_loan_renewals r JOIN users u ON u.id=r.operator_id WHERE r.loan_id=ml.id
        ) ren ON TRUE ORDER BY ml.id DESC
    )SQL");
    WebResult out;
    if (!append(r, out, "单据汇总", scope + summary, f.args, true) || !details(r)) return out;
    append(r, out, "物料明细", QStringLiteral(R"SQL(
        SELECT m.id AS _mid,ret.document_no::text AS _number,d.document_date AS 借料日期,
               d.document_no::text AS 单号,i.line_number AS 行号,m.code::text AS 物料编码,
               m.name AS 物料名称,m.specification AS 规格型号,i.batch_no AS 批次,
               w.name AS 仓库,loc.code::text AS 库位,sns.numbers AS "SN",
               i.quantity AS 借出数量,CASE WHEN ml.return_document_id IS NULL THEN 0 ELSE i.quantity END AS 归还数量,
               CASE WHEN ml.return_document_id IS NULL THEN i.quantity ELSE 0 END AS 未还数量,
               m.unit AS 单位,ret.document_no::text AS 归还单号,ml.returned_at AS 归还时间
    )SQL") + source + f.sql + " ORDER BY ml.id DESC,i.line_number", f.args);
    return out;
}

WebResult audit(const WebRequest &r)
{
    Filters f;
    if (!r.id.isEmpty()) f.add("a.id=?", r.id);
    else {
        f.search("coalesce(u.display_name,'系统'),a.action,a.entity_type,a.entity_id", r.param("q"));
        f.dates("a.created_at", r);
    }
    // Revision payloads include complete documents and delivery contacts.
    // Only expose the audit identity and a permission-checked source link.
    QString sql = QStringLiteral(R"SQL(
        SELECT a.id AS _id,a.created_at AS 操作时间,coalesce(u.display_name,'系统') AS 操作人,
               a.action AS 动作,a.entity_type AS 对象类型,a.entity_id::text AS "对象ID"
    )SQL");
    if (details(r)) sql += ",a.id::text AS 日志编号,u.username::text AS 操作账号," + originFields;
    sql += " FROM audit_logs a LEFT JOIN users u ON u.id=a.user_id ";
    if (details(r))
        sql += " LEFT JOIN inventory_counts ic ON a.entity_type='inventory_count' AND a.entity_id=ic.id "
               " LEFT JOIN business_documents d ON d.id=CASE WHEN a.entity_type='business_document' "
               " THEN a.entity_id ELSE ic.document_id END " + originJoin;
    WebResult out;
    append(r, out, "操作日志", sql + f.sql + " ORDER BY a.id DESC", f.args, true);
    return out;
}

// Monthly opening/closing amounts use the same dated movements as the
// desktop report. A later CX affects only the month the CX was recorded in.
WebResult statistics(const WebRequest &r)
{
    int year = r.param("year").isEmpty() ? QDate::currentDate().year() : r.param("year").toInt();
    bool ok = true;
    int month = r.param("month").isEmpty() ? 0 : r.param("month").toInt(&ok);
    bool annual = month == 0;
    QString keyword = r.param("q"), material = r.param("material");
    Filters f;
    if (!r.id.isEmpty()) {
        // Detail requests carry no query parameters. Preserve the exact search
        // scope of a monthly total in the annual table, including its unit.
        static const QRegularExpression annualId(
            "^A([0-9]{4})-([0-9]{2}):([a-f0-9]{32}):([-_A-Za-z0-9]*):([-_A-Za-z0-9]*)$");
        static const QRegularExpression monthlyId("^M([0-9]{4})-([0-9]{2}):([0-9]{1,18})$");
        annual = r.id.startsWith('A');
        const auto match = (annual ? annualId : monthlyId).match(r.id);
        if (!match.hasMatch()) return invalid("统计行编号无效");
        year = match.captured(1).toInt();
        month = match.captured(2).toInt();
        if (month < 1 || month > 12) return invalid("统计月份无效");
        if (annual) {
            f.add("md5(m.unit)=?", match.captured(3));
            const auto decode = [](const QString &encoded) {
                return QString::fromUtf8(QByteArray::fromBase64(encoded.toLatin1(), QByteArray::Base64UrlEncoding));
            };
            keyword = decode(match.captured(4));
            material = decode(match.captured(5));
        } else {
            f.add("m.id=?", match.captured(3));
            keyword.clear();
            material.clear();
        }
    }
    if (!ok || year < 1900 || year > 9999 || month < 0 || month > 12)
        return invalid("统计年份或月份无效");
    f.search(materialFields, keyword);
    f.search(materialFields, material);
    const QDate start(year, annual ? 1 : month, 1);
    const QDate end = annual ? QDate(year, 12, 31) : QDate(year, month, start.daysInMonth());
    QVariantList args{start.toString(Qt::ISODate),end.toString(Qt::ISODate)};
    args += f.args;
    const QString base = QStringLiteral(R"SQL(
        WITH period AS (SELECT ?::text AS first_day,?::text AS last_day), flow AS (
            SELECT l.id,l.material_id,m.code::text AS code,m.name,m.specification,m.unit,
                   left(d.document_date,7) AS mon,d.document_date>=first_day AS in_period,
                   CASE WHEN d.document_type='CGRK' THEN i.ordered_quantity ELSE 0 END AS ordered,
                   CASE WHEN d.document_type='CGRK' THEN l.quantity_in ELSE 0 END AS gross,
                   CASE WHEN d.document_type='CGRK' THEN l.quantity_in
                        WHEN d.document_type='CX' AND sd.document_type='CGRK' THEN -l.quantity_out
                        ELSE 0 END AS received,
                   CASE WHEN d.document_type='CGRK' THEN i.gift_quantity
                        WHEN d.document_type='CX' AND sd.document_type='CGRK' THEN -i.gift_quantity
                        ELSE 0 END AS gift,
                   l.quantity_in AS incoming,l.quantity_out AS outgoing
            FROM inventory_ledger l JOIN business_documents d ON d.id=l.document_id
            JOIN business_document_items i ON i.id=l.document_item_id JOIN materials m ON m.id=l.material_id
            LEFT JOIN business_documents sd ON sd.id=d.source_document_id CROSS JOIN period
    )SQL") + f.sql + " AND d.document_date<=last_day AND d.stock_direction<>'TRANSFER' "
           + (annual ? " AND d.document_date>=first_day " : "") + ") ";
    WebResult out;
    if (annual) {
        const auto encode = [](const QString &s) {
            return QString::fromLatin1(s.toUtf8().toBase64(QByteArray::Base64UrlEncoding
                                                         | QByteArray::OmitTrailingEquals));
        };
        const QString suffix = ":" + encode(keyword) + ":" + encode(material);
        QVariantList summaryArgs = args;
        summaryArgs.append(suffix);
        QString sql = QStringLiteral(R"SQL(
            , months AS (
                SELECT left(first_day,5)||lpad(n::text,2,'0') AS mon
                FROM period CROSS JOIN generate_series(1,12) n
            ), units AS (SELECT DISTINCT unit FROM flow)
            SELECT 'A'||months.mon||':'||md5(units.unit)||?::text AS _id,
                   months.mon AS 月份,units.unit AS 单位,
                   coalesce(sum(ordered),0) AS 采购数量,coalesce(sum(received),0) AS 采购实收净量,
                   coalesce(sum(gift),0) AS 赠送净量,coalesce(sum(received-gift),0) AS 对账净量,
                   coalesce(sum(incoming),0) AS 入库总量,coalesce(sum(outgoing),0) AS 出库总量
            FROM months CROSS JOIN units LEFT JOIN flow
                ON flow.mon=months.mon AND flow.unit=units.unit
        )SQL");
        if (!r.id.isEmpty()) {
            sql += " WHERE months.mon=? ";
            summaryArgs.append(r.id.mid(1,7));
        }
        sql += " GROUP BY months.mon,units.unit ORDER BY months.mon,units.unit";
        if (!append(r, out, "年度统计", base + sql, summaryArgs, true)) return out;
    } else {
        const QString summary = QStringLiteral(R"SQL(
            , totals AS (
                SELECT material_id,code,name,specification,unit,
                       sum(CASE WHEN NOT in_period THEN incoming-outgoing ELSE 0 END) AS opening,
                       sum(CASE WHEN in_period THEN ordered ELSE 0 END) AS ordered,
                       sum(CASE WHEN in_period THEN received ELSE 0 END) AS received,
                       sum(CASE WHEN in_period THEN gift ELSE 0 END) AS gift,
                       sum(CASE WHEN in_period THEN incoming-gross ELSE 0 END) AS other,
                       sum(CASE WHEN in_period THEN incoming ELSE 0 END) AS incoming,
                       sum(CASE WHEN in_period THEN outgoing ELSE 0 END) AS outgoing
                FROM flow GROUP BY material_id,code,name,specification,unit
            )
            SELECT 'M'||left(first_day,7)||':'||material_id AS _id,material_id AS _mid,
                   left(first_day,7) AS 月份,code AS 物料编码,name AS 物料名称,specification AS 规格型号,
                   unit AS 单位,opening AS 期初库存,ordered AS 采购数量,received AS 采购实收净量,
                   gift AS 赠送净量,received-gift AS 对账净量,other AS 其他入库,
                   incoming AS 入库总量,outgoing AS 出库总量,opening+incoming-outgoing AS 期末库存
            FROM totals CROSS JOIN period
            WHERE greatest(abs(opening),abs(ordered),abs(received),abs(gift),abs(incoming),abs(outgoing))>0.0000001
            ORDER BY code,material_id
        )SQL");
        if (!append(r, out, "月度汇总", base + summary, args, true)) return out;
    }
    if (!details(r) || !visible(r, "ledger")) return out;
    QString rows = "SELECT l.id AS _lid," + originFields + ",d.document_date AS 业务日期,"
                   "d.document_no::text AS 单据号," + ledgerType + QStringLiteral(R"SQL(
        AS 业务类型,i.line_number AS 行号,f.code AS 物料编码,f.name AS 物料名称,
        f.specification AS 规格型号,f.unit AS 单位,w.name AS 仓库,loc.code::text AS 库位,
        l.batch_no AS 批次,f.ordered AS 采购数量,f.received AS 采购实收变动,
        f.gift AS 赠送变动,f.received-f.gift AS 对账变动,f.incoming AS 入库数量,
        f.outgoing AS 出库数量,u.display_name AS 操作人
    )SQL");
    if (r.allowed("inbound"))
        rows += ",coalesce(nullif(orig.supplier,''),b.supplier) AS 供应商";
    rows += QStringLiteral(R"SQL(
        FROM flow f JOIN inventory_ledger l ON l.id=f.id
        JOIN business_documents d ON d.id=l.document_id JOIN business_document_items i ON i.id=l.document_item_id
        JOIN warehouses w ON w.id=l.warehouse_id JOIN locations loc ON loc.id=l.location_id
        JOIN users u ON u.id=l.operator_id LEFT JOIN batches b ON b.material_id=f.material_id AND b.batch_no=l.batch_no
    )SQL") + originJoin + " WHERE f.in_period ";
    if (annual && !r.id.isEmpty()) {
        rows += " AND f.mon=? ";
        args.append(r.id.mid(1,7));
    }
    append(r, out, "出入库明细", base + rows + " ORDER BY d.document_date,l.id", args);
    return out;
}
} // namespace

WebResult webCatalog(const WebRequest &r)
{
    if (r.key == "statistics") return statistics(r);
    if (r.key == "bom") return bom(r);
    if (!r.id.isEmpty() && r.id.toLongLong() <= 0) return invalid("记录编号无效");
    if ((r.key == "batches" || r.key == "serials") && !visible(r, "stock") &&
        (!r.param("warehouse").isEmpty() || !r.param("location").isEmpty()
         || (r.key == "batches" && !r.param("status").isEmpty()))) {
        WebResult denied;
        denied.status = 403;
        denied.error = "当前权限不允许使用库存条件，请清除库存筛选后重试";
        return denied;
    }
    if (r.key == "materials") return materials(r);
    if (r.key == "ledger") return ledger(r);
    if (r.key == "batches") return batches(r);
    if (r.key == "serials") return serials(r);
    if (r.key == "loans") return loans(r);
    if (r.key == "audit") return audit(r);
    return invalid("查询模块无效");
}
