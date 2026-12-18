#pragma once
#include "core/Session.h"
#include <QSqlDatabase>
#include <QWidget>
class QLineEdit;
class QTableWidget;
class SystemSettingsPage final : public QWidget
{
    Q_OBJECT
public:
    SystemSettingsPage(QSqlDatabase database, Session session,
                       const QString &databaseFilePath, QWidget *parent = nullptr);
signals:
    void businessDataCleared();
private slots:
    void changePassword();
    void loadNumberRules();
    void saveNumberRules();
    void clearBusinessData();
private:
    void editWebPermissions();
    QSqlDatabase m_database;
    Session m_session;
    QString m_databaseFilePath;
    QLineEdit *m_currentPassword = nullptr;
    QLineEdit *m_newPassword = nullptr;
    QLineEdit *m_confirmPassword = nullptr;
    QTableWidget *m_numberRulesTable = nullptr;
};
