#pragma once

#include <QString>

inline QString receivingDepartment(const QString &issueType)
{
    if (issueType == QStringLiteral("SCLL") || issueType == QStringLiteral("SCTL"))
        return QStringLiteral("生产部");
    if (issueType == QStringLiteral("SHLL") || issueType == QStringLiteral("WXLY"))
        return QStringLiteral("售后部");
    if (issueType == QStringLiteral("YFLL") || issueType == QStringLiteral("YPLY"))
        return QStringLiteral("研发部");
    return QStringLiteral("其他");
}
