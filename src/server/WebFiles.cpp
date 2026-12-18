#include "server/WebData.h"

#include <QHttpServerResponse>
#include <QJsonArray>
#include <QSqlQuery>
#include <QUrl>

namespace {

// Resolve the owning business before applying filters, pagination or a file ID.
// In particular an attachment is not an independent copy of a restricted form.
const QString sources = R"SQL(
    WITH rights AS (SELECT CAST(? AS text[]) AS visible,CAST(? AS text[]) AS downloadable),
    sources AS (
        SELECT 'business_document' AS kind,d.id AS owner_id,d.document_no::text AS number,
               d.document_date AS day,d.status,d.handler_name AS handler,orig.id AS source_id,
               orig.document_type='XSCK' AS sales,
               CASE WHEN orig.document_type IN ('CGRK','SCWG','TLRK','QTRK','QC') THEN 'inbound'
                    WHEN orig.document_type IN ('XSCK','SHCK','YFCK') THEN 'outbound'
                    WHEN orig.document_type IN ('SCLL','SHLL','YFLL','QTLL') THEN 'issue'
                    WHEN orig.document_type IN ('QTCK','WXLY','YPLY') THEN
                        CASE WHEN orig.purpose LIKE '%领料%' OR EXISTS (
                            SELECT 1 FROM document_forms f WHERE f.document_id=orig.id AND f.form_kind='productionIssue'
                        ) THEN 'issue' ELSE 'outbound' END
                    WHEN orig.document_type='SCTL' THEN 'returns'
                    WHEN orig.document_type='CPRK' THEN 'finished'
                    WHEN orig.document_type='DB' THEN 'transfer'
                    WHEN orig.document_type='PD' THEN 'count'
                    WHEN orig.document_type='MATERIAL_LOAN_OUT' THEN 'loans' END AS module
        FROM business_documents d JOIN business_documents orig ON orig.id=
             CASE WHEN d.document_type IN ('CX','MATERIAL_LOAN_RETURN') THEN d.source_document_id ELSE d.id END
        UNION ALL
        SELECT 'inspection_notice',n.id,n.inspection_no::text,n.notification_date,n.status,
               n.entrusted_by,n.id,false,'inspection' FROM inspection_notices n
        UNION ALL
        SELECT 'inspection_result',h.id,n.inspection_no::text,h.inspection_date,n.status,
               h.inspector_name,n.id,false,'inspection'
        FROM inspection_results h JOIN inspection_notices n ON n.id=h.notice_id
    ),
)SQL";

const QString forms = R"SQL(
    records AS (
        SELECT s.*,'f'||f.id AS row_id,f.attachment_id,f.updated_at,false AS local_only,
               f.form_kind,
               CASE f.status WHEN 'COMPLETED' THEN '已生成' WHEN 'FAILED' THEN '生成失败' ELSE '待生成' END AS generation,
               CASE WHEN pg_input_is_valid(f.payload,'jsonb') THEN
                   CASE WHEN jsonb_typeof(f.payload::jsonb->'documentNumber')='string'
                        THEN f.payload::jsonb->>'documentNumber' END END AS form_no
        FROM document_forms f JOIN sources s ON s.kind='business_document' AND s.owner_id=f.document_id
        UNION ALL
        SELECT s.*,'n'||n.id,n.template_file_attachment_id,n.updated_at,
               n.template_file_attachment_id IS NULL AND n.archive_path<>'',
               'inspection',CASE WHEN n.template_file_attachment_id IS NOT NULL OR n.archive_path<>''
                                 THEN '已生成' ELSE '待生成' END,s.number
        FROM inspection_notices n JOIN sources s ON s.kind='inspection_notice' AND s.owner_id=n.id
        WHERE (n.template_file_attachment_id IS NOT NULL OR n.template_payload<>'' OR n.archive_path<>'')
          AND NOT EXISTS (SELECT 1 FROM document_forms f WHERE f.attachment_id=n.template_file_attachment_id)
    ),
)SQL";

const QString attachments = R"SQL(
    records AS (
        SELECT s.*,a.id::text AS row_id,a.id AS attachment_id,a.uploaded_at AS updated_at,
               false AS local_only,'' AS form_kind,'' AS generation,'' AS form_no
        FROM attachments a JOIN sources s ON s.kind=a.business_type AND s.owner_id=a.business_id
    ),
)SQL";

// Take the union of permissions required by *all* references. Recheck the same
// conditions on /web/file even when the client already holds an old URL.
const QString catalog = R"SQL(
    files AS (
        SELECT r.*,a.id AS file_id,a.file_size,a.uploaded_at,a.deleted_at,u.display_name AS uploader,
               regexp_replace(regexp_replace(replace(a.original_file_name,chr(92),'/'),'^.*/',''),'[[:cntrl:]]','','g') AS filename,
               CASE WHEN r.local_only THEN '仅保存在桌面'
                    WHEN r.attachment_id IS NULL THEN '无文件'
                    WHEN a.is_deleted=1 THEN '已删除'
                    WHEN a.id IS NULL OR octet_length(a.file_data)=0 THEN '文件缺失'
                    ELSE '可用' END AS file_state,
               CASE r.form_kind WHEN 'inspection' THEN '材料检验通知单' WHEN 'rawInbound' THEN '原材料入库单'
                    WHEN 'productionIssue' THEN '领料单' WHEN 'finishedInbound' THEN '成品入库单'
                    WHEN 'semiFinishedInbound' THEN '半成品入库单' WHEN 'stockOutbound' THEN '出库单'
                    WHEN 'deliveryConfirmation' THEN '送货确认单' ELSE '其他表单' END AS title,
               CASE r.status WHEN 'POSTED' THEN '正常' WHEN 'DRAFT' THEN '草稿'
                    WHEN 'PARTIALLY_REVERSED' THEN '部分撤销' WHEN 'REVERSED' THEN '已撤销'
                    WHEN 'PENDING' THEN '待检验' WHEN 'QUALIFIED' THEN '待入库' WHEN 'UNQUALIFIED' THEN '不合格'
                    WHEN 'USED' THEN '已入库' WHEN 'CANCELLED' THEN '已取消' END AS business_state,
               CASE WHEN r.form_no<>'' AND strpos(r.form_no,'/')=0 AND strpos(r.form_no,chr(92))=0
                    THEN r.form_no ELSE r.number END AS form_number,
               array_remove(ARRAY[r.module,
                   CASE WHEN r.sales OR r.form_kind='deliveryConfirmation'
                         OR EXISTS (SELECT 1 FROM sales_outbound_details sd WHERE sd.receipt_attachment_id=a.id)
                         OR EXISTS (SELECT 1 FROM document_forms f WHERE f.attachment_id=a.id AND f.form_kind='deliveryConfirmation')
                        THEN 'shipment' END,
                   CASE WHEN r.form_kind='inspection'
                         OR EXISTS (SELECT 1 FROM document_forms f WHERE f.attachment_id=a.id AND f.form_kind='inspection')
                         OR EXISTS (SELECT 1 FROM inbound_inspection_details ins WHERE ins.inspection_attachment_id=a.id)
                         OR EXISTS (SELECT 1 FROM inspection_results h WHERE h.attachment_id=a.id)
                         OR EXISTS (SELECT 1 FROM inspection_notices n WHERE n.inspection_attachment_id=a.id)
                        THEN 'inspection' END,
                   CASE WHEN r.form_kind<>''
                         OR EXISTS (SELECT 1 FROM document_forms f WHERE f.attachment_id=a.id)
                         OR EXISTS (SELECT 1 FROM inspection_notices n WHERE n.template_file_attachment_id=a.id)
                        THEN 'forms' END],NULL) AS required,
               NOT EXISTS (SELECT 1 FROM document_forms f WHERE f.attachment_id=a.id AND
                   (f.status<>'COMPLETED' OR r.kind<>'business_document' OR f.document_id<>r.owner_id))
               AND NOT EXISTS (SELECT 1 FROM inspection_notices n WHERE n.template_file_attachment_id=a.id AND
                   (r.kind<>'inspection_notice' OR n.id<>r.owner_id)) AS consistent
        FROM records r
        LEFT JOIN attachments a ON a.id=r.attachment_id AND a.business_type=r.kind AND a.business_id=r.owner_id
        LEFT JOIN users u ON u.id=a.uploaded_by
        WHERE r.module IS NOT NULL
    ),
    permitted AS (
        SELECT files.*,consistent AND file_state='可用' AND required <@ rights.downloadable
               AND 'attachments'=ANY(rights.downloadable) AS can_download
        FROM files CROSS JOIN rights WHERE required <@ rights.visible
    )
)SQL";

QVariantList rights(const WebRequest &r)
{
    QStringList visible, downloadable;
    for (const auto &key : QStringList{"inbound","outbound","shipment","inspection","finished","issue",
                                       "returns","transfer","count","loans","forms","attachments"}) {
        if (r.canView(key) && (!r.exporting || r.canExport(key))) visible << key;
        if (r.canDetail(key) && r.canExport(key)) downloadable << key;
    }
    return {"{" + visible.join(',') + "}", "{" + downloadable.join(',') + "}"};
}

QString businessName(const QString &module)
{
    static const QHash<QString,QString> labels = {
        {"inbound","入库记录"},{"outbound","出库记录"},{"inspection","材料送检"},{"finished","成品及半成品入库"},
        {"issue","生产领料"},{"returns","生产退料"},{"transfer","库存调拨"},{"count","库存盘点"},{"loans","借料管理"}
    };
    return labels.value(module);
}

void fileNavigation(const WebRequest &r, WebTable &table)
{
    if (r.exporting) {
        table.meta.clear();
        return;
    }
    for (auto &row : table.meta) {
        const QJsonObject fields = row;
        row = {};
        if (!r.canDetail(r.key)) continue;
        row["id"] = fields.value("id");
        if (r.id.isEmpty()) continue;
        const auto source = fields.value("module").toString();
        if (r.canDetail(source)) {
            row["links"] = QJsonArray{QJsonObject{{"key",source},{"label",businessName(source)},
                                                  {"id",fields.value("source")}}};
        }
        const auto file = fields.value("download").toString();
        if (!file.isEmpty()) row["file"] = "/web/file?key=attachments&id=" + file;
    }
}

QByteArray imageType(const QByteArray &data)
{
    if (data.startsWith(QByteArray::fromHex("89504e470d0a1a0a"))) return "image/png";
    if (data.startsWith(QByteArray::fromHex("ffd8ff"))) return "image/jpeg";
    if (data.startsWith("GIF87a") || data.startsWith("GIF89a")) return "image/gif";
    if (data.size() >= 12 && data.startsWith("RIFF") && data.mid(8,4) == "WEBP") return "image/webp";
    if (data.startsWith("BM") && data.size() >= 54) return "image/bmp";
    return {};
}

QHttpServerResponse fileError(QHttpServerResponse::StatusCode status, const QString &message)
{
    return QHttpServerResponse(QJsonObject{{"error",message}},status);
}
} // namespace

WebResult webFiles(const WebRequest &r)
{
    WebResult out;
    const bool isForm = r.key == "forms";
    if ((!isForm && r.key != "attachments") || !r.canView(r.key) ||
        (!r.id.isEmpty() && !r.canDetail(r.key)) || (r.exporting && !r.canExport(r.key))) {
        out.status = 403;
        out.error = "没有查看文件记录的权限。";
        return out;
    }
    WebTable table;
    table.name = isForm ? "历史表单" : "附件清单";
    auto args = rights(r);
    const bool detail = r.canDetail(r.key) && (!r.id.isEmpty() || r.exporting);
    const QString date = isForm ? "day" : "uploaded_at";
    QString sql = sources + (isForm ? forms : attachments) + catalog + R"SQL(
        SELECT row_id AS _id,source_id AS _source,module AS _module,
               CASE WHEN can_download THEN file_id END AS _download,
    )SQL";
    if (isForm)
        sql += "form_number AS 表单号,title AS 表单类型,number AS 来源业务单号,day AS 单据日期,"
               "business_state AS 业务状态,generation AS 表单状态,handler AS 经办人,updated_at AS 更新时间,";
    else
        sql += "uploaded_at AS 上传时间,number AS 来源业务单号,business_state AS 业务状态,uploader AS 上传人,";
    sql += "module AS 来源业务,filename AS 文件名,file_state AS 文件状态";
    if (detail) sql += ",file_size AS 文件字节数,deleted_at AS 删除时间";
    sql += " FROM permitted WHERE TRUE";
    const auto test = [&](const QString &expression, const QString &value) {
        sql += " AND (" + expression + ")";
        args.append(value);
    };
    if (!r.id.isEmpty()) {
        test("row_id=?", r.id);
    } else {
        if (!r.param("from").isEmpty()) test("left(" + date + ",10)>=?", r.param("from"));
        if (!r.param("to").isEmpty()) test("left(" + date + ",10)<=?", r.param("to"));
        if (!r.param("number").isEmpty()) test("concat_ws(' ',number,form_number) ILIKE ?", webPattern(r.param("number")));
        if (!r.param("exactNumber").isEmpty()) test("number=?", r.param("exactNumber"));
        if (!r.param("status").isEmpty()) test("? IN (file_state,business_state,generation)", r.param("status"));
        if (!r.param("q").isEmpty()) {
            const QString fields = isForm ? "title,form_number,handler,generation" : "uploader";
            test("concat_ws(' ',number,filename,file_state,business_state," + fields + ") ILIKE ?", webPattern(r.param("q")));
        }
    }
    sql += " ORDER BY updated_at DESC,row_id DESC";
    if (webQuery(r, sql, args, table, out, true)) {
        const auto column = table.headers.indexOf("来源业务");
        for (auto &row : table.rows) row[column] = businessName(row.at(column).toString());
        fileNavigation(r, table);
        out.tables.append(std::move(table));
    }
    return out;
}

QHttpServerResponse webDownload(const WebRequest &r)
{
    using Status = QHttpServerResponse::StatusCode;
    const bool image = r.key == "materials";
    if (!r.canDetail(r.key) || (!image && (r.key != "attachments" || !r.canExport("attachments"))))
        return fileError(Status::Forbidden, "没有查看原文件的权限。");
    if (r.id.toLongLong() <= 0) return fileError(Status::BadRequest, "文件编号无效。");
    QSqlQuery q(r.db);
    if (image) {
        q.prepare("SELECT image_data,'' FROM material_images WHERE material_id=?");
    } else {
        q.prepare(sources + attachments + catalog + R"SQL(
            SELECT CASE WHEN p.can_download THEN a.file_data END,p.filename,p.file_state
            FROM permitted p JOIN attachments a ON a.id=p.file_id WHERE p.file_id=?
        )SQL");
        const auto args = rights(r);
        for (const auto &value : args) q.addBindValue(value);
    }
    q.addBindValue(r.id.toLongLong());
    if (!q.exec()) return fileError(Status::ServiceUnavailable, "读取文件失败，请稍后重试。");
    if (!q.next()) return image ? fileError(Status::NotFound, "找不到物料图片。")
                                : fileError(Status::Forbidden, "文件不可用或没有下载权限。");
    if (!image && q.value(2).toString() != "可用") return fileError(Status::NotFound, "文件已删除或缺失。");
    if (q.value(0).isNull()) return fileError(Status::Forbidden, "没有下载原文件的权限。");
    auto bytes = q.value(0).toByteArray();
    const auto mime = imageType(bytes);
    if (image && mime.isEmpty()) return fileError(Status::UnsupportedMediaType, "图片格式不受支持。");
    QHttpServerResponse response(mime.isEmpty() ? QByteArray("application/octet-stream") : mime,
                                 std::move(bytes));
    const QString name = q.value(1).toString();
    QByteArray disposition = mime.isEmpty() ? "attachment" : "inline";
    if (!name.isEmpty()) disposition += "; filename*=UTF-8''" + QUrl::toPercentEncoding(name);
    response.setHeader("Content-Disposition", disposition);
    response.setHeader("Cache-Control", "private, no-store");
    response.setHeader("X-Content-Type-Options", "nosniff");
    response.setHeader("Content-Security-Policy", "default-src 'none'; sandbox");
    return response;
}
