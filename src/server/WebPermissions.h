#pragma once

#include <QJsonObject>
#include <QSqlDatabase>

struct WebPermissions {
    QString version;
    QJsonObject flags;

    static bool initialize(QSqlDatabase db, QString *error);
    static WebPermissions read(QSqlDatabase db);
    static QJsonObject save(QSqlDatabase db, const QJsonObject &args);
    QJsonObject menu() const;
};
