#pragma once

#include <QJsonObject>
#include <QSqlDatabase>
#include <QUrlQuery>
#include <QVariant>

struct WebRequest {
    QSqlDatabase db;
    QString key;
    QString id;
    bool exporting = false;
    int offset = 0;
    QUrlQuery query;
    QJsonObject permissions;

    QString param(const QString &name) const
    {
        return query.queryItemValue(name, QUrl::FullyDecoded).trimmed();
    }
    bool canView(const QString &module) const
    {
        return permissions.value(module).toObject().value("view").toBool();
    }
    bool canDetail(const QString &module) const
    {
        return canView(module) && permissions.value(module).toObject().value("detail").toBool();
    }
    bool canExport(const QString &module) const
    {
        return canView(module) && permissions.value(module).toObject().value("export").toBool();
    }
    bool allowed(const QString &module) const
    {
        return canDetail(module) && (!exporting || canExport(module));
    }
};

struct WebTable {
    QString name;
    QStringList headers;
    QList<QVariantList> rows;
    QList<QJsonObject> meta;
};

struct WebResult {
    QList<WebTable> tables;
    bool hasMore = false;
    QString error;
    int status = 200;
};

constexpr int WebPageSize = 40;

class QHttpServerResponse;
QHttpServerResponse webDownload(const WebRequest &r);
bool webQuery(const WebRequest &r, const QString &sql, const QVariantList &args,
              WebTable &table, WebResult &result, bool paginate = false);
QString webPattern(QString term);
QString webDocumentKey(const QString &type);
WebResult webDocuments(const WebRequest &r);
WebResult webCatalog(const WebRequest &r);
WebResult webStock(const WebRequest &r);
WebResult webFiles(const WebRequest &r);
