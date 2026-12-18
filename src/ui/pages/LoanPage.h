#pragma once

#include "core/Session.h"
#include <QSqlDatabase>
#include <QWidget>

class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSqlQueryModel;
class QTableView;

class LoanPage final : public QWidget
{
    Q_OBJECT
public:
    LoanPage(QSqlDatabase database, Session session, QWidget *parent = nullptr);
    void refresh();
    void showDueLoans();
signals:
    void stockChanged();
private:
    void createLoan();
    void renewLoan();
    void returnLoan();
    void updateActions();
    QModelIndex selectedLoan() const;

    QSqlDatabase m_database;
    Session m_session;
    QLineEdit *m_search;
    QComboBox *m_filter;
    QPushButton *m_renew;
    QPushButton *m_return;
    QTableView *m_table;
    QSqlQueryModel *m_model;
    QLabel *m_message;
};
