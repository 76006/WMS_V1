#include "server/WebData.h"
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QDebug>

QString webPattern(QString term)
{
    term.replace("\\", "\\\\").replace("%", "\\%").replace("_", "\\_");
    return '%' + term + '%';
}

QString webDocumentKey(const QString &type)
{
    static const QHash<QString,QString> keys = {
        {"CGRK","inbound"},{"SCWG","inbound"},{"TLRK","inbound"},{"QTRK","inbound"},{"QC","inbound"},
        {"XSCK","outbound"},{"SHCK","outbound"},{"YFCK","outbound"},{"QTCK","outbound"},
        {"SCLL","issue"},{"SHLL","issue"},{"YFLL","issue"},{"QTLL","issue"},
        {"WXLY","issue"},{"YPLY","issue"},{"SCTL","returns"},{"CPRK","finished"},
        {"DB","transfer"},{"PD","count"},{"MATERIAL_LOAN_OUT","loans"},{"MATERIAL_LOAN_RETURN","loans"}
    };
    return keys.value(type);
}

bool webQuery(const WebRequest &r, const QString &sql, const QVariantList &args,
              WebTable &table, WebResult &result, bool paginate)
{
    const bool page = paginate && !r.exporting && r.id.isEmpty();
    QSqlQuery q(r.db);
    q.setForwardOnly(true);
    auto failed = [&] {
        qWarning().noquote() << "Web query" << r.key << table.name << q.lastError().text();
        result.status = 503;
        result.error = "读取记录失败，请稍后重试。";
        return false;
    };
    if (!q.prepare(page ? sql + " LIMIT ? OFFSET ?" : sql)) return failed();
    for (const auto &value : args) q.addBindValue(value);
    if (page) {
        q.addBindValue(WebPageSize + 1);
        q.addBindValue(r.offset);
    }
    if (!q.exec()) return failed();
    const auto record = q.record();
    QList<int> visible;
    QList<int> hidden;
    for (int col = 0; col < record.count(); ++col) {
        const auto name = record.fieldName(col);
        if (name.startsWith('_')) {
            hidden.append(col);
        } else {
            visible.append(col);
            table.headers.append(name);
        }
    }
    while (q.next()) {
        if (page && table.rows.size() == WebPageSize) {
            result.hasMore = true;
            break;
        }
        if (table.rows.size() >= 1048575) {
            result.error = "已超过 Excel 工作表容量，请缩小筛选范围。";
            result.status = 413;
            return false;
        }
        QVariantList row;
        row.reserve(visible.size());
        for (const int col : visible) {
            auto cell = q.value(col);
            if (r.exporting && cell.typeId() == QMetaType::QString && cell.toString().size() > 32767) {
                result.error = "“" + record.fieldName(col) + "”超过 Excel 单元格的 32767 字符限制，请缩小筛选范围或在网页查看。";
                result.status = 413;
                return false;
            }
            row.append(std::move(cell));
        }
        table.rows.append(std::move(row));
        if (r.exporting) continue;
        QJsonObject meta;
        for (const int col : hidden) {
            if (!q.value(col).isNull())
                meta.insert(record.fieldName(col).mid(1), q.value(col).toString());
        }
        table.meta.append(std::move(meta));
    }
    return !q.lastError().isValid() || failed();
}
