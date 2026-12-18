#include "server/WebData.h"

#include <QJsonArray>

namespace {

bool canReadItems(const WebRequest &r)
{
    return r.allowed(r.key) && (r.key != "shipment" || r.allowed("outbound"));
}

bool shipmentOnly(const WebRequest &r)
{
    return r.key == "shipment" && (!r.canView("outbound") || (r.exporting && !r.canExport("outbound")));
}

// The two SELECTs share the same line relation and predicates. No EXISTS on a
// second item can satisfy a condition which the selected item did not meet.
struct DocumentQuery
{
    QString date = "d.document_date";
    QString number = "d.document_no";
    QString handler = "d.handler_name";
    QString type;
    QString status = "CASE d.status WHEN 'POSTED' THEN '正常' WHEN 'PARTIALLY_REVERSED' THEN '部分撤销' "
                     "WHEN 'REVERSED' THEN '已撤销' WHEN 'DRAFT' THEN '草稿' END";
    QString from = " FROM business_documents d ";
    QString group = " GROUP BY d.id";
    QString where = " WHERE TRUE";
    QString summary;
    QString lines;
    QString search;
    QString supplier;
    QString batch = "i.batch_no";
    QString secondStatus;
    QVariantList args;

    void condition(const QString &expression, const QVariant &value)
    {
        where += " AND (" + expression + ")";
        args.append(value);
    }

    void find(const QString &fields, const QString &value)
    {
        if (!fields.isEmpty() && !value.isEmpty())
            condition("concat_ws(' '," + fields + ") ILIKE ?", webPattern(value));
    }

    void position(const WebRequest &r)
    {
        // For transfers the warehouse and location must be on the same end.
        QStringList ends;
        for (const QString &prefix : QStringList{"", "target_"}) {
            QStringList terms;
            if (!r.param("warehouse").isEmpty()) {
                terms << "concat_ws(' '," + prefix + "w.code," + prefix + "w.name) ILIKE ?";
                args.append(webPattern(r.param("warehouse")));
            }
            if (!r.param("location").isEmpty()) {
                terms << "concat_ws(' '," + prefix + "loc.code," + prefix + "loc.name) ILIKE ?";
                args.append(webPattern(r.param("location")));
            }
            if (!terms.isEmpty()) ends << "(" + terms.join(" AND ") + ")";
            if (r.key != "transfer") break;
        }
        if (!ends.isEmpty()) where += " AND (" + ends.join(" OR ") + ")";
    }

    void filter(const WebRequest &r, bool shipping)
    {
        if (!r.id.isEmpty()) {
            condition("d.id=?", r.id.toLongLong());
            return;
        }
        if (!r.param("from").isEmpty()) condition("left(" + date + ",10)>=?", r.param("from"));
        if (!r.param("to").isEmpty()) condition("left(" + date + ",10)<=?", r.param("to"));
        if (!r.param("status").isEmpty()) {
            QString test = status + "=?";
            if (!secondStatus.isEmpty()) {
                test += " OR " + secondStatus + "=?";
                args.append(r.param("status"));
            }
            condition(test, r.param("status"));
        }
        find(number, r.param("number"));
        QString fields = number + "," + type + "," + handler + "," + status;
        if (!secondStatus.isEmpty()) fields += "," + secondStatus;
        if (shipping) find("s.customer_company", r.param("customer"));
        if (canReadItems(r)) {
            const QString material = "m.code,m.name,m.specification";
            fields += "," + material + "," + batch + search;
            find(material, r.param("material"));
            find(batch, r.param("batch"));
            find(supplier, r.param("supplier"));
            if (r.key != "inspection") {
                position(r);
                find("serials.numbers", r.param("sn"));
                fields += ",w.code,w.name,loc.code,loc.name,serials.numbers";
                if (r.key == "transfer") fields += ",target_w.code,target_w.name,target_loc.code,target_loc.name";
            }
        } else if (shipping) fields += search;
        find(fields, r.param("q"));
    }
};

bool wantsLines(const WebRequest &r)
{
    return r.allowed(r.key) && (r.exporting || !r.id.isEmpty());
}

// Legacy QTCK, WXLY and YPLY numbers were shared with production issues.
// Use the saved form and purpose, just as the two desktop history views do.
void businessType(DocumentQuery &q, const QString &key)
{
    const QString legacy = "d.document_type IN ('QTCK','WXLY','YPLY')";
    const QString issue = "(d.purpose LIKE '%领料%' OR EXISTS (SELECT 1 FROM document_forms f "
                          "WHERE f.document_id=d.id AND f.form_kind='productionIssue'))";
    if (key == "inbound") {
        q.where += " AND d.stock_direction='IN' AND d.document_type IN ('CGRK','SCWG','TLRK','QTRK','QC')";
        q.type = "CASE d.document_type WHEN 'CGRK' THEN '采购入库' WHEN 'SCWG' THEN '生产完工入库' "
                 "WHEN 'TLRK' THEN '退料入库' WHEN 'QC' THEN '期初入库' ELSE '其他入库' END";
    } else if (key == "outbound") {
        q.where += " AND d.stock_direction='OUT' AND (d.document_type IN ('XSCK','SHCK','YFCK') OR (" +
                   legacy + " AND (NOT " + issue + " OR EXISTS (SELECT 1 FROM document_forms f "
                   "WHERE f.document_id=d.id AND f.form_kind='stockOutbound'))))";
        q.type = "CASE d.document_type WHEN 'XSCK' THEN '销售出库' WHEN 'SHCK' THEN '售后/维修出库' "
                 "WHEN 'YFCK' THEN '研发出库' WHEN 'WXLY' THEN '维修出库（历史）' "
                 "WHEN 'YPLY' THEN '研发出库（历史）' ELSE '其他出库' END";
    } else if (key == "shipment") {
        q.where += " AND d.document_type='XSCK'";
        q.type = "'销售发货'";
    } else if (key == "issue") {
        q.where += " AND d.stock_direction='OUT' AND (d.document_type IN ('SCLL','SHLL','YFLL','QTLL') OR ("
                   + legacy + " AND " + issue + "))";
        q.type = "CASE WHEN d.document_type='SCLL' THEN '生产领料' WHEN d.document_type IN ('SHLL','WXLY') "
                 "THEN '售后领料' WHEN d.document_type IN ('YFLL','YPLY') THEN '研发领料' ELSE '其他领料' END";
    } else if (key == "returns") {
        q.where += " AND d.document_type='SCTL'";
        q.type = "'生产退料'";
    } else if (key == "finished") {
        q.where += " AND d.document_type='CPRK'";
        q.type = "'成品及半成品入库'";
    } else if (key == "transfer") {
        q.where += " AND d.document_type='DB' AND d.stock_direction='TRANSFER'";
        q.type = "'库存调拨'";
    } else if (key == "count") {
        q.where += " AND d.document_type='PD'";
        q.type = "'库存盘点'";
    }
}

void shipmentFields(DocumentQuery &q, const WebRequest &r, bool shipping)
{
    if (r.key != "shipment" && !shipping) return;
    q.from += " LEFT JOIN sales_outbound_details s ON s.document_id=d.id AND d.document_type='XSCK' ";
    q.group += ",s.document_id";
    const QString receipt = "CASE WHEN s.receipt_status='SIGNED' THEN '已签收' ELSE '待签收' END";
    if (shipmentOnly(r)) {
        q.date = "s.delivery_date";
        q.status = receipt;
        q.number = "''";
        q.handler = "''";
    } else if (r.key == "shipment") {
        q.secondStatus = receipt;
        q.summary += "," + receipt + " AS 签收状态";
    }
    if (!shipping) return;
    q.search += ",s.customer_company,s.sales_order_no,s.contact_name,s.contact_phone,s.destination,"
                "s.logistics_company,s.tracking_no";
    q.summary += ",s.customer_company AS 客户,s.sales_order_no AS 销售订单号";
    if (!wantsLines(r)) return;
    if (r.key != "shipment")
        q.summary += ",CASE WHEN d.document_type='XSCK' THEN " + receipt + " END AS 签收状态";
    q.from += " LEFT JOIN users signer ON signer.id=s.receipt_confirmed_by ";
    q.group += ",signer.id";
    if (!shipmentOnly(r))
        q.summary += ",CASE WHEN d.document_type='XSCK' THEN coalesce(nullif(s.delivery_date,''),d.document_date) END AS 发货日期";
    q.summary += R"SQL(
        ,s.destination AS 收货地址,s.contact_name AS 联系人,s.contact_phone AS 联系电话,
        s.logistics_company AS 物流公司,s.tracking_no AS 物流单号,s.receipt_date AS 签收日期,
        signer.display_name AS 签收登记人,s.receipt_confirmed_at AS 签收登记时间
    )SQL";
}

void productionFields(DocumentQuery &q, const WebRequest &r)
{
    const bool source = r.key == "returns" && r.allowed("issue");
    q.from += " LEFT JOIN production_runs p ON p.id=d.production_run_id ";
    q.group += ",p.id";
    q.batch += ",p.batch_no";
    q.search += ",p.product_name,p.product_model";
    q.summary += ",p.batch_no::text AS 生产批次,p.product_name AS 成品名称,p.product_model AS 成品型号";
    if (source) {
        q.from += " LEFT JOIN business_documents src ON src.id=d.source_document_id AND src.document_type='SCLL' ";
        q.group += ",src.id";
        q.search += ",src.document_no";
        q.summary += ",src.document_no::text AS 原领料单号,src.id AS _issue";
    }
    if (r.key == "issue") {
        const QString department = "CASE WHEN d.document_type='SCLL' THEN '生产部' WHEN d.document_type IN "
            "('SHLL','WXLY') THEN '售后部' WHEN d.document_type IN ('YFLL','YPLY') THEN '研发部' ELSE '其他' END";
        q.summary += "," + department + " AS 领料部门";
        q.search += "," + department;
    }
    if (!wantsLines(r)) return;
    q.lines += ",p.batch_no::text AS 生产批次,p.product_name AS 成品名称";
    if (r.key != "returns" || source) {
        q.from += " LEFT JOIN production_document_stages ds ON ds.document_id=" +
                  QString(source ? "src.id " : "d.id ");
        q.group += ",ds.document_id";
        // Use the task's original stage names even if the current BOM changed.
        const QString stage = R"SQL(CASE WHEN ds.stage_key='0' THEN '整机'
            WHEN ds.stage_key IS NOT NULL THEN coalesce((
                SELECT node->>'name' FROM production_task_boms tb
                CROSS JOIN LATERAL jsonb_array_elements(
                    CASE WHEN tb.payload IS JSON ARRAY THEN tb.payload::jsonb ELSE '[]'::jsonb END) node
                WHERE tb.production_run_id=ds.production_run_id AND node->>'key'=ds.stage_key LIMIT 1
            ),ds.stage_key) END)SQL";
        q.summary += "," + stage + " AS 生产阶段";
        if (r.key != "finished")
            q.summary += source ? ",src.issue_unit_count AS 领料参考数量" : ",d.issue_unit_count AS 领料参考数量";
    }
    if (source) {
        q.from += " LEFT JOIN business_document_items orig ON orig.id=i.source_item_id AND orig.document_id=src.id ";
        q.lines += ",src.document_no::text AS 原领料单号,orig.line_number AS 原领料行号,orig.quantity AS 原领料数量";
    }
    if (r.key == "issue") {
        q.from += " LEFT JOIN issue_line_options opts ON opts.document_item_id=i.id "
                  "LEFT JOIN issue_line_usage usage ON usage.document_item_id=i.id ";
        q.lines += R"SQL(
            ,nullif(usage.unit_usage,-1) AS 单台用量,
            CASE WHEN opts.external_dispatch=1 THEN '是' ELSE '否' END AS 外发,
            CASE WHEN opts.secondary_dispatch=1 THEN '是' ELSE '否' END AS 二次发料,
            CASE WHEN opts.loss_marked=1 THEN '是' ELSE '否' END AS 损耗,
            CASE WHEN opts.return_to_stock=1 THEN '是' ELSE '否' END AS 退库
        )SQL";
        if (r.allowed("returns"))
            q.lines += ",i.returned_quantity AS 累计退料数量,"
                       "CASE WHEN d.status IN ('DRAFT','REVERSED') THEN 0 ELSE "
                       "greatest(0,i.quantity-i.reversed_quantity-i.returned_quantity) END AS 实领净数量";
    }
    if (r.key == "finished") {
        q.from += " LEFT JOIN material_categories cat ON cat.id=m.category_id ";
        q.lines += ",CASE cat.code WHEN 'SEMI' THEN '半成品' WHEN 'FINISHED' THEN '成品' ELSE cat.name END AS 入库类别";
    }
}

void receiptFields(DocumentQuery &q, const WebRequest &r)
{
    if (r.key == "inbound") {
        q.from += " LEFT JOIN purchase_item_suppliers ps ON ps.document_item_id=i.id ";
        q.supplier = "coalesce(nullif(ps.supplier,''),d.supplier)";
        q.search += "," + q.supplier;
        q.summary += ",string_agg(DISTINCT nullif(" + q.supplier + ",''),'、' ORDER BY nullif(" +
                     q.supplier + ",'')) AS 供应商";
        q.lines += "," + q.supplier + " AS 供应商,i.ordered_quantity AS 采购数量,i.gift_quantity AS 赠送数量,"
                   "CASE WHEN d.status='REVERSED' THEN i.gift_quantity ELSE i.reversed_gift_quantity END AS 赠送撤销量,"
                   "CASE WHEN d.status IN ('DRAFT','REVERSED') THEN 0 ELSE "
                   "greatest(0,i.gift_quantity-i.reversed_gift_quantity) END AS 有效赠送数量";
    }
    if (!r.allowed("inspection")) return;
    q.from += " LEFT JOIN inbound_inspection_details ins ON ins.document_id=d.id ";
    q.group += ",ins.document_id";
    q.search += ",ins.inspection_no,ins.inspector_name";
    if (wantsLines(r))
        q.summary += R"SQL(
            ,ins.inspection_notice_id AS _inspection,ins.inspection_no AS 送检单号,
            ins.inspection_date AS 检验日期,ins.inspector_name AS 检验人,
            CASE ins.inspection_result WHEN 'QUALIFIED' THEN '合格' WHEN 'UNQUALIFIED' THEN '不合格'
                 WHEN 'PENDING' THEN '待检验' ELSE '无需送检' END AS 检验结果,ins.conclusion AS 检验结论
        )SQL";
}

void businessFields(DocumentQuery &q, const WebRequest &r)
{
    if (shipmentOnly(r)) return;
    if (r.key == "count") {
        // No ledger or movement item is created for unchanged count lines.
        // Assign numbers before filtering, preserving the original line order.
        q.from += R"SQL(
            LEFT JOIN inventory_counts c ON c.document_id=d.id
            LEFT JOIN (SELECT ci.*, row_number() OVER (PARTITION BY ci.inventory_count_id ORDER BY ci.id)
                       AS line_number FROM inventory_count_items ci) i ON i.inventory_count_id=c.id
        )SQL";
        q.group += ",c.id";
        q.secondStatus = "CASE c.status WHEN 'CONFIRMED' THEN '已确认' WHEN 'CANCELLED' THEN '已取消' "
                         "WHEN 'DRAFT' THEN '草稿' END";
        q.summary += "," + q.secondStatus + " AS 盘点状态,c.confirmed_at AS 确认时间";
    } else {
        q.from += " LEFT JOIN business_document_items i ON i.document_id=d.id ";
    }
    if (!canReadItems(r)) return;
    q.from += " LEFT JOIN materials m ON m.id=i.material_id LEFT JOIN warehouses w ON w.id=i.warehouse_id "
              "LEFT JOIN locations loc ON loc.id=i.location_id ";
    q.search += ",d.purpose,d.notes";
    if (r.key == "transfer") {
        q.from += " LEFT JOIN warehouses target_w ON target_w.id=i.target_warehouse_id "
                  "LEFT JOIN locations target_loc ON target_loc.id=i.target_location_id ";
        q.lines += ",w.code::text AS 调出仓库编码,w.name AS 调出仓库,loc.code::text AS 调出库位,loc.name AS 调出库位名称,"
                   "target_w.code::text AS 调入仓库编码,target_w.name AS 调入仓库,"
                   "target_loc.code::text AS 调入库位,target_loc.name AS 调入库位名称";
    } else {
        q.lines += ",w.code::text AS 仓库编码,w.name AS 仓库,loc.code::text AS 库位,loc.name AS 库位名称";
    }
    if (r.key == "count") {
        q.lines += ",i.system_quantity AS 账面数量,i.actual_quantity AS 实盘数量,"
                   "i.difference_quantity AS 差异数量,i.difference_reason AS 差异原因";
        q.search += ",i.difference_reason";
    } else {
        // A whole-document cancellation may set REVERSED without creating a CX
        // item. Production returns are separate from cancelled issue quantities.
        const QString whole = "(d.status='REVERSED' AND i.reversed_quantity=0 AND i.returned_quantity=0)";
        q.lines += ",i.quantity AS 原单数量,CASE WHEN " + whole + " THEN i.quantity ELSE i.reversed_quantity END AS 累计撤销量,"
                   "CASE WHEN d.status='DRAFT' OR " + whole + " THEN 0 "
                   "ELSE greatest(0,i.quantity-i.reversed_quantity) END AS 撤销后数量,i.notes AS 行备注";
        q.search += ",i.notes";
    }
    if (wantsLines(r)) q.summary += ",d.purpose AS 用途,d.notes AS 备注";
    if (r.key == "issue" || r.key == "returns" || r.key == "finished") productionFields(q, r);
    if (r.key == "inbound" || r.key == "finished") receiptFields(q, r);

    // A transfer records both movements for each SN. Aggregate within one
    // original line before joining, never across equal material numbers.
    if (wantsLines(r) || !r.param("sn").isEmpty() || !r.param("q").isEmpty()) {
        const QString matchItem = r.key == "count"
            ? "l.material_id=i.material_id AND l.batch_no=i.batch_no AND l.warehouse_id=i.warehouse_id AND l.location_id=i.location_id"
            : "l.document_item_id=i.id";
        q.from += R"SQL(
            LEFT JOIN LATERAL (
                SELECT string_agg(DISTINCT sn_value,', ' ORDER BY sn_value) AS numbers FROM (
                    SELECT coalesce(sn.serial_no::text,nullif(l.serial_no,'')) AS sn_value
                    FROM inventory_ledger l
                    LEFT JOIN inventory_ledger_serials map ON map.ledger_id=l.id
                    LEFT JOIN serial_numbers sn ON sn.id=map.serial_id
                    WHERE l.document_id=d.id AND )SQL" + matchItem + ") sn_list) serials ON TRUE ";
        q.lines += r.key == "count" ? ",serials.numbers AS \"变动SN\"" : ",serials.numbers AS \"SN\"";
    }
}

QString inspectionTargets(const WebRequest &r)
{
    QStringList types;
    if (r.allowed("inbound")) types << "'CGRK'" << "'SCWG'" << "'TLRK'" << "'QTRK'" << "'QC'";
    if (r.allowed("finished")) types << "'CPRK'";
    if (types.isEmpty()) return {};
    return " FROM business_documents b LEFT JOIN inbound_inspection_details ins ON ins.document_id=b.id "
           "WHERE b.stock_direction='IN' AND b.document_type IN (" + types.join(',') + ") "
           "AND (ins.inspection_notice_id=d.id OR b.id=d.linked_document_id)";
}

void inspectionFields(DocumentQuery &q, const WebRequest &r)
{
    q.date = "d.notification_date";
    q.number = "d.inspection_no";
    q.handler = "d.entrusted_by";
    q.type = "'材料送检'";
    q.status = "CASE d.status WHEN 'PENDING' THEN '待检验' WHEN 'QUALIFIED' THEN '待入库' "
               "WHEN 'USED' THEN '已入库' WHEN 'UNQUALIFIED' THEN '不合格' WHEN 'CANCELLED' THEN '已取消' END";
    q.from = " FROM inspection_notices d LEFT JOIN inspection_notice_items i ON i.notice_id=d.id ";
    q.summary += ",d.arrival_date AS 到货日期,d.notification_department AS 送检部门";
    if (!r.allowed(r.key)) return;
    q.from += " LEFT JOIN materials m ON m.id=i.material_id ";
    q.supplier = "coalesce(nullif(i.supplier,''),d.supplier)";
    q.search += ",d.notification_department,d.inspector_name,i.purchase_order_no,d.purchase_order_no," + q.supplier;
    q.summary += ",d.purchase_order_no AS 采购订单号,string_agg(DISTINCT nullif(" + q.supplier +
                 ",''),'、' ORDER BY nullif(" + q.supplier + ",'')) AS 供应商";
    if (!wantsLines(r)) return;
    q.summary += R"SQL(
        ,CASE d.urgency WHEN 'EXPEDITED' THEN '加急' WHEN 'URGENT' THEN '急' ELSE '普通' END AS 紧急程度,
        d.inspection_date AS 最近检验日期,d.inspector_name AS 检验人,d.conclusion AS 检验结论
    )SQL";
    const auto targets = inspectionTargets(r);
    if (!targets.isEmpty())
        q.summary += ",(SELECT string_agg(b.document_no::text,'、' ORDER BY b.id)" + targets + ") AS 关联入库单号";
    q.lines += "," + q.supplier + R"SQL( AS 供应商,
        coalesce(nullif(i.purchase_order_no,''),d.purchase_order_no) AS 采购订单号,
        i.quantity AS 送检数量,i.qualified_quantity AS 合格数量,
        greatest(0,i.quantity-i.qualified_quantity-i.unqualified_quantity) AS 待初检数量,
        greatest(0,i.unqualified_quantity-i.refund_quantity) AS 返修待复检数量,
        i.refund_quantity AS 退款数量,i.inbound_quantity AS 已入库数量,
        CASE WHEN d.status='CANCELLED' THEN 0 ELSE greatest(0,i.qualified_quantity-i.inbound_quantity) END AS 待入库数量
    )SQL";
    if (r.exporting) {
        // Keep one row per notice line even if there were several rechecks.
        q.lines += R"SQL(
            ,(SELECT string_agg(concat('第',h.sequence_no,'次 ',h.inspection_date,' ',h.inspector_name,
                 ' 合格 ',v.qualified_quantity,CASE WHEN v.refund_quantity IS NULL
                   THEN concat(' 待处理 ',v.unqualified_quantity)
                   ELSE concat(' 返修 ',v.unqualified_quantity-v.refund_quantity,' 退款 ',v.refund_quantity) END,
                 ' ',h.conclusion),' / ' ORDER BY h.sequence_no)
              FROM inspection_results h JOIN inspection_result_items v ON v.result_id=h.id
              WHERE h.notice_id=d.id AND v.notice_item_id=i.id) AS 历次检验
        )SQL";
    }
}

void navigation(const WebRequest &r, WebTable &table)
{
    if (r.exporting) {
        table.meta.clear();
        return;
    }
    for (auto &row : table.meta) {
        const QJsonObject fields = row;
        row = {};
        const auto id = fields.value("id").toString();
        if (!id.isEmpty() && (r.canDetail(r.key) || r.canExport(r.key))) row["id"] = id;
        if (r.id.isEmpty() || !r.canDetail(r.key)) continue;
        QJsonArray links;
        const auto detail = [&](const QString &key, const QString &label, const QString &target) {
            if (r.canDetail(key) && !target.isEmpty())
                links.append(QJsonObject{{"key",key},{"label",label},{"id",target}});
        };
        const auto number = fields.value("number").toString();
        const auto byNumber = [&](const QString &key, const QString &label) {
            if (r.canView(key) && !number.isEmpty())
                links.append(QJsonObject{{"key",key},{"label",label},{"filters",QJsonObject{{"exactNumber",number}}}});
        };
        detail("materials", "物料档案", fields.value("material").toString());
        detail("batches", "批次追溯", fields.value("batch").toString());
        detail("issue", "原领料单", fields.value("issue").toString());
        detail("returns", "退料单", fields.value("returns").toString());
        detail("inspection", "送检通知", fields.value("inspection").toString());
        detail("inbound", "入库单", fields.value("inbound").toString());
        detail("finished", "完工入库单", fields.value("finished").toString());
        if (r.key == "outbound" && fields.value("type") == "XSCK") detail("shipment", "发货及签收", id);
        if (r.key == "shipment") detail("outbound", "销售出库单", id);
        if (r.key != "inspection") byNumber("ledger", "关联流水");
        if (!id.isEmpty()) {
            byNumber("forms", "历史表单");
            byNumber("attachments", "关联附件");
        }
        if (!links.isEmpty()) row["links"] = links;
    }
}

bool appendTable(const WebRequest &r, WebResult &out, const QString &name,
                 const QString &sql, const QVariantList &args, bool summary = false)
{
    WebTable table;
    table.name = name;
    if (!webQuery(r, sql, args, table, out, summary && r.id.isEmpty() && !r.exporting)) return false;
    if (summary || name == "物料明细" || !table.rows.isEmpty()) {
        navigation(r, table);
        out.tables.append(std::move(table));
    }
    return true;
}

// Additional histories are displayed only when opening a known, permitted
// original. They never multiply a quantity or become extra workbook sheets.
void histories(const WebRequest &r, WebResult &out)
{
    const QVariantList id{r.id.toLongLong()};
    if (r.key == "inspection") {
        if (!appendTable(r, out, "历次检验", R"SQL(
            SELECT h.sequence_no AS 检验次数,h.inspection_date AS 检验日期,h.inspector_name AS 检验人,
                   v.line_number AS 行号,v.material_code AS 物料编码,v.material_name AS 物料名称,
                   v.specification AS 规格型号,v.batch_no AS 批次,v.inspected_quantity AS 检验数量,
                   v.qualified_quantity AS 合格数量,v.unqualified_quantity-v.refund_quantity AS 返修数量,
                   v.refund_quantity AS 退款数量,
                   CASE WHEN v.refund_quantity IS NULL THEN v.unqualified_quantity ELSE 0 END AS 未登记处理数量,
                   h.conclusion AS 检验结论
            FROM inspection_results h LEFT JOIN inspection_result_items v ON v.result_id=h.id
            WHERE h.notice_id=? ORDER BY h.sequence_no,v.line_number
        )SQL", id)) return;
        const auto targets = inspectionTargets(r);
        if (!targets.isEmpty())
            appendTable(r, out, "关联入库", R"SQL(
                SELECT b.document_date AS 入库日期,b.document_no::text AS 单号,
                       CASE WHEN b.document_type='CPRK' THEN b.id END AS _finished,
                       CASE WHEN b.document_type<>'CPRK' THEN b.id END AS _inbound,
                       CASE b.status WHEN 'REVERSED' THEN '已撤销' WHEN 'PARTIALLY_REVERSED' THEN '部分撤销'
                            WHEN 'POSTED' THEN '正常' ELSE '草稿' END AS 状态
                FROM inspection_notices d JOIN LATERAL (SELECT b.* )SQL" + targets +
                ") b ON TRUE WHERE d.id=? ORDER BY b.document_date,b.id", id);
        return;
    }
    if (!appendTable(r, out, "撤销记录", R"SQL(
        SELECT b.document_date AS 撤销日期,b.document_no::text AS 撤销单号,b.document_no AS _number,
               orig.line_number AS 原单行号,m.code::text AS 物料编码,m.name AS 物料名称,i.batch_no AS 批次,
               i.quantity AS 撤销数量,i.gift_quantity AS 其中赠送数量,m.unit AS 单位,b.handler_name AS 经办人,
               CASE b.status WHEN 'REVERSED' THEN '已撤销' WHEN 'DRAFT' THEN '草稿' ELSE '正常' END AS 撤销单状态,
               b.notes AS 备注
        FROM business_documents b JOIN business_document_items i ON i.document_id=b.id
        LEFT JOIN business_document_items orig ON orig.id=i.source_item_id AND orig.document_id=b.source_document_id
        LEFT JOIN materials m ON m.id=i.material_id
        WHERE b.document_type='CX' AND b.source_document_id=? ORDER BY b.document_date,b.id,i.line_number
    )SQL", id)) return;
    if (r.key == "issue" && r.canDetail("returns"))
        appendTable(r, out, "关联退料", R"SQL(
            SELECT b.document_date AS 退料日期,b.document_no::text AS 退料单号,b.id AS _returns,
                   b.document_no AS _number,b.handler_name AS 经办人,
                   CASE b.status WHEN 'REVERSED' THEN '已撤销' WHEN 'PARTIALLY_REVERSED' THEN '部分撤销'
                        WHEN 'POSTED' THEN '正常' ELSE '草稿' END AS 状态
            FROM business_documents b
            WHERE b.document_type='SCTL' AND b.source_document_id=? ORDER BY b.document_date,b.id
        )SQL", id);
}

} // namespace

WebResult webDocuments(const WebRequest &r)
{
    WebResult out;
    const bool shipping = (r.key == "shipment" || r.key == "outbound") &&
                          r.allowed(r.key) && r.allowed("shipment");
    if (r.key == "shipment" && r.id.isEmpty() && !canReadItems(r)) {
        for (const QString &field : QStringList{"material","batch","sn","warehouse","location"}) {
            if (!r.param(field).isEmpty())
                return {{},false,"当前权限不允许按出库明细筛选，请清除相关条件。",403};
        }
        if (shipmentOnly(r) && !r.param("number").isEmpty())
            return {{},false,"当前权限不允许按出库单号筛选，请清除单号。",403};
    }
    if ((!r.id.isEmpty() && !(r.exporting ? r.canExport(r.key) : r.canDetail(r.key))) ||
        (r.id.isEmpty() && !r.param("customer").isEmpty() && !shipping)) {
        out.status = 403;
        out.error = "当前权限不允许查询这些详情。";
        return out;
    }
    DocumentQuery q;
    if (r.key == "inspection") {
        inspectionFields(q, r);
    } else {
        businessType(q, r.key);
        businessFields(q, r);
        shipmentFields(q, r, shipping);
    }
    if (q.type.isEmpty() || (!r.id.isEmpty() && r.id.toLongLong() <= 0)) {
        out.status = 400;
        out.error = "单据类型或编号无效。";
        return out;
    }
    q.filter(r, shipping);
    const QString common = q.date + " AS 日期," + q.number + "::text AS 单号";
    const QString order = " ORDER BY " + q.date + " DESC,d.id DESC";
    if (shipmentOnly(r)) {
        const QString sql = "SELECT d.id AS _id,s.delivery_date AS 发货日期," + q.status + " AS 签收状态"
                            + q.summary + q.from + q.where + q.group + order;
        appendTable(r, out, "单据汇总", sql, q.args, true);
        return out;
    }
    if (r.key == "outbound") q.summary += ",d.document_type AS _type";
    const QString summary = "SELECT d.id AS _id," + q.number + " AS _number," + common + "," +
                            q.type + " AS 业务类型," + q.status + " AS 状态," + q.handler +
                            " AS 经办人,count(i.id) AS 匹配明细行数" + q.summary +
                            q.from + q.where + q.group + order;
    if (!appendTable(r, out, "单据汇总", summary, q.args, true) ||
        out.tables.first().rows.isEmpty() || !wantsLines(r) || !canReadItems(r)) return out;

    QString lines = "SELECT " + common + ",i.line_number AS 行号,m.code::text AS 物料编码,m.name AS 物料名称,"
                    "m.specification AS 规格型号,i.batch_no AS 批次,m.unit AS 单位" + q.lines;
    if (!r.exporting) {
        lines += ",m.id AS _material";
        if (r.canDetail("batches"))
            lines += ",(SELECT b.id FROM batches b WHERE b.material_id=i.material_id AND b.batch_no=i.batch_no) AS _batch";
    }
    lines += q.from + q.where + " AND i.id IS NOT NULL" + order + ",i.line_number";
    if (appendTable(r, out, "物料明细", lines, q.args) && !r.exporting)
        histories(r, out);
    return out;
}
