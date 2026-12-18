#include "server/WebApi.h"
#include "server/LanDatabase.h"
#include "server/WebData.h"
#include "server/WebPermissions.h"
#include "core/SystemProfile.h"
#include "import/XlsxExporter.h"

#include <QDateTime>
#include <QFile>
#include <QHttpServer>
#include <QJsonArray>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

namespace {
using Status = QHttpServerResponder::StatusCode;
enum class Action { List, Detail, Export, File };

const QSet<QString> documents = {"inspection","inbound","outbound","shipment","issue",
                                  "returns","finished","transfer","count"};

QHttpServerResponse failure(int code, const QString &error)
{
    return QHttpServerResponse(QJsonObject{{"error", error}}, static_cast<Status>(code));
}

QHttpServerResponse unavailable()
{
    return failure(503, "仓库数据暂时不可用，请稍后重试。");
}

WebResult records(const WebRequest &request)
{
    if (request.key == "stock") return webStock(request);
    if (request.key == "forms" || request.key == "attachments") return webFiles(request);
    if (documents.contains(request.key)) return webDocuments(request);
    return webCatalog(request);
}

QHttpServerResponse jsonPage(const WebResult &result, bool detail)
{
    QJsonArray tables;
    for (const auto &table : result.tables) {
        QJsonArray rows, meta;
        for (const auto &row : table.rows) rows.append(QJsonArray::fromVariantList(row));
        for (const auto &item : table.meta) meta.append(detail ? item : QJsonObject{});
        tables.append(QJsonObject{{"name",table.name},{"headers",QJsonArray::fromStringList(table.headers)},
                                  {"rows",rows},{"meta",meta}});
    }
    return QHttpServerResponse(QJsonObject{{"tables",tables},{"hasMore",result.hasMore},
        {"pageSize",WebPageSize},{"fetchedAt",QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}});
}

QHttpServerResponse workbook(WebResult result, const WebRequest &r, const QString &name,
                             const QString &version)
{
    QTemporaryDir temp;
    if (!temp.isValid()) return failure(503, "无法创建导出临时目录。");
    auto &headers = result.tables.first().headers;
    const auto number = headers.indexOf("单号");
    QString filename = SystemProfile::displayName() + "_" + name + "_";
    if (!r.id.isEmpty() && number >= 0)
        filename += result.tables.first().rows.first().at(number).toString() + "_";
    filename += QDate::currentDate().toString("yyyyMMdd") + ".xlsx";
    filename.replace(QRegularExpression(R"([\\/:*?"<>|\x00-\x1f])"), "_");
    const auto path = temp.filePath("export.xlsx");
    QList<XlsxExporter::SheetData> sheets;
    for (auto &table : result.tables)
        sheets.append({table.name, std::move(table.headers), std::move(table.rows)});
    QString error;
    if (!XlsxExporter::writeWorkbook(path, sheets, &error)) {
        qWarning().noquote() << "Web export" << r.key << error;
        return failure(503, "生成 Excel 失败，请稍后重试或缩小筛选范围。");
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return unavailable();
    const auto data = file.readAll();
    if (data.isEmpty() || file.error() != QFile::NoError) return unavailable();
    if (WebPermissions::read(r.db).version != version)
        return failure(403, "网页权限已变更，请刷新后重新导出。");
    QHttpServerResponse response("application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", data);
    response.setHeader("Content-Disposition", "attachment; filename*=UTF-8''" + QUrl::toPercentEncoding(filename));
    return response;
}

bool validParams(const WebRequest &r, const QJsonObject &module)
{
    const auto filters = module.value("filters").toArray();
    QSet<QString> seen;
    for (const auto &pair : r.query.queryItems(QUrl::FullyDecoded)) {
        const auto &key = pair.first;
        if (seen.contains(key) || pair.second.contains(QChar::Null)) return false;
        seen.insert(key);
        if (key == "id" || key == "offset" || key == "key") continue;
        if (key == "exactNumber" && (r.key == "ledger" || r.key == "forms" || r.key == "attachments")
            && !pair.second.trimmed().isEmpty() && pair.second.size() <= 200) continue;
        if (((r.key == "ledger" && (key == "stockId" || key == "materialId")) ||
             (r.key == "serials" && key == "ledgerId")) && pair.second.toLongLong() > 0) continue;
        if (pair.second.size() > 200 || !filters.contains(key)) return false;
        if ((key == "from" || key == "to") && !QDate::fromString(pair.second, Qt::ISODate).isValid())
            return false;
    }
    if (!r.param("to").isEmpty() && r.param("from") > r.param("to")) return false;
    return r.id.size() <= (r.key == "statistics" ? 2400 : 100);
}

QHttpServerResponse handle(QSqlDatabase db, const QUrlQuery &query, Action action)
{
    WebRequest r;
    r.db = db;
    r.query = query;
    r.key = r.param("key");
    r.id = r.param("id");
    r.exporting = action == Action::Export;
    bool ok = true;
    if (query.hasQueryItem("offset")) r.offset = r.param("offset").toInt(&ok);
    if (!ok || r.offset < 0 || (r.id.isEmpty() && (action == Action::Detail || action == Action::File)) ||
        (!r.id.isEmpty() && action == Action::List))
        return failure(400, "记录编号或页码无效。");

    QSqlQuery setup(db);
    if (!setup.exec("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) return unavailable();
    auto rollback = qScopeGuard([&] { db.rollback(); });
    if (!setup.exec("SET LOCAL search_path=wms_business,public,pg_catalog") ||
        !setup.exec("SET LOCAL TIME ZONE 'Asia/Shanghai'") ||
        !setup.exec("SET LOCAL statement_timeout='30s'")) return unavailable();
    const auto access = WebPermissions::read(db);
    if (access.version.isEmpty()) return unavailable();
    r.permissions = access.flags;
    const bool singleSummary = (documents.contains(r.key) || r.key == "loans") && r.canExport(r.key);
    if (!r.canView(r.key) || (r.exporting && !r.canExport(r.key)) ||
        (!r.id.isEmpty() && !r.canDetail(r.key) && !(r.exporting && singleSummary)))
        return failure(403, "管理员已关闭此项权限，请刷新网页。");
    QJsonObject module;
    const auto modules = access.menu().value("modules").toArray();
    for (const auto &item : modules) {
        if (item.toObject().value("key") == r.key) {
            module = item.toObject();
            break;
        }
    }
    if (!validParams(r, module)) return failure(400, "查询条件无效，请重置后重试。");
    if (action == Action::File) return webDownload(r);
    if (!r.id.isEmpty()) r.query = {};
    auto result = records(r);
    if (!result.error.isEmpty()) return failure(result.status, result.error);
    if (result.tables.isEmpty()) return unavailable();
    if (result.tables.first().rows.isEmpty() && (r.exporting || !r.id.isEmpty()))
        return failure(404, r.id.isEmpty() ? "没有符合条件的记录。" : "记录不存在或已不可用。");
    if (!db.commit()) return unavailable();
    rollback.dismiss();
    if (r.exporting) return workbook(std::move(result), r, module.value("name").toString(), access.version);
    const bool detail = r.canDetail(r.key);
    if (!detail && singleSummary) {
        for (auto &row : result.tables.first().meta)
            row = QJsonObject{{"id",row.value("id")}};
        return jsonPage(result, true);
    }
    return jsonPage(result, detail);
}

// Export queries and PowerShell's ZIP writer run outside the HTTP event loop.
// A cloned connection belongs to exactly one worker and is closed on every exit.
QFuture<QHttpServerResponse> exportAsync(LanDatabase &database, const QUrlQuery &query)
{
    static QSemaphore capacity(2);
    if (!database.ready()) return QtFuture::makeReadyFuture(unavailable());
    if (!capacity.tryAcquire())
        return QtFuture::makeReadyFuture(failure(429, "当前导出任务较多，请稍后重试。"));
    const auto source = database.connection().connectionName();
    const auto product = database.product();
    return QtConcurrent::run([source, product, query]() -> QHttpServerResponse {
        const auto name = QUuid::createUuid().toString();
        const auto cleanup = qScopeGuard([&] { QSqlDatabase::removeDatabase(name); capacity.release(); });
        auto db = QSqlDatabase::cloneDatabase(source, name);
        if (!db.open()) return unavailable();
        QSqlQuery identity(db);
        if (!identity.exec("SELECT product FROM wms_lan.system_identity WHERE id=1") ||
            !identity.next() || identity.value(0).toString() != product) return unavailable();
        identity.finish();
        return handle(db, query, Action::Export);
    });
}
}

void registerWebApi(QHttpServer &http, LanDatabase &database)
{
    const auto get = QHttpServerRequest::Method::Get;
    http.route("/web/menu", get, [&database] {
        if (!database.ready()) return unavailable();
        const auto access = WebPermissions::read(database.connection());
        if (access.version.isEmpty()) return unavailable();
        return QHttpServerResponse(access.menu());
    });
    const auto add = [&](const QString &path, Action action) {
        http.route(path, get, [&database, action](const QHttpServerRequest &request) {
            if (!database.ready()) return unavailable();
            return handle(database.connection(), request.query(), action);
        });
    };
    add("/web/list", Action::List);
    add("/web/detail", Action::Detail);
    add("/web/file", Action::File);
    http.route("/web/export", get, [&database](const QHttpServerRequest &request) {
        return exportAsync(database, request.query());
    });
}
