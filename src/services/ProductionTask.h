#pragma once

#include "services/ProcessBom.h"

#include <QMap>
#include <QSqlDatabase>
#include <QString>
#include <QList>

// Document stage keys keep their original recipe, including after a batch adopts a new BOM.
struct ProductionStage {
    QString key;
    QString parent;
    qlonglong materialId = 0;
    QString code, name, model, category;
    double quantity = 1;
    double perMachine = 1;
    QList<ProcessBomUsage> processMaterials;
    QString issueError;
    QString lineage, outputCode;
};

struct ProductionDemand {
    qlonglong materialId = 0;
    QString code, name;
    double unitUsage = 0;
    double required = 0;
    double issued = 0;
    double remaining() const { return qMax(0.0, required - issued); }
};

struct ProductionIssueHistory {
    QMap<qlonglong, QString> stageByItem;
    QMap<QString, QMap<qlonglong, double>> issuedByStage;
    bool hasUnassignedIssues = false;
};

class ProductionTask {
public:
    static bool loadCurrentProcessBom(QSqlDatabase db, qlonglong productId,
                                      ProductionTask &task, QString *error);
    static bool load(QSqlDatabase db, qlonglong runId, qlonglong productId,
                     ProductionTask &task, QString *error);
    static bool loadForPosting(QSqlDatabase db, qlonglong runId, qlonglong productId,
                               ProductionTask &task, QString *error);
    bool saveForPosting(QSqlDatabase db, qlonglong runId, QString *error) const;
    QString payload() const;
    QString fingerprint() const;
    QList<ProductionStage> issueStages() const;
    QList<ProductionStage> receiptStages() const;
    bool isReceiptStage(const QString &key) const;
    bool isLegacyReceiptStage(const QString &key) const;
    // Zero means the posting transaction must create the stage's own inventory material.
    bool receiptMaterial(QSqlDatabase db, qlonglong runId, const QString &key,
                         qlonglong &materialId, QString *error, bool includeInactive = false) const;
    QString receiptMaterialCode(const QString &key) const;
    QString receiptMaterialName(const QString &key, const QString &stockName) const;
    double stageReceived(QSqlDatabase db, qlonglong runId, const QString &key, QString *error) const;
    bool usesProcessBom() const { return m_usesProcessBom || m_hasRevision; }
    const ProductionStage *stage(const QString &key) const;
    QString stagePath(const QString &key) const;
    bool issueHistory(QSqlDatabase db, qlonglong runId, ProductionIssueHistory &history,
                      QString *error) const;
    bool demand(const ProductionIssueHistory &history, const QString &key, double count,
                QList<ProductionDemand> &result, QString *error) const;
    bool demand(QSqlDatabase db, qlonglong runId, const QString &key, double count,
                QList<ProductionDemand> &result, QString *error) const;
    bool batchDemand(QSqlDatabase db, qlonglong runId, double count,
                     QList<ProductionDemand> &result, QString *error) const;
    static double received(QSqlDatabase db, qlonglong runId, const QString &key, QString *error);
private:
    void applyCurrentProcessBom(const ProductionTask &current);
    QList<ProductionStage> activeProcessStages() const;
    QString lineageOf(const QString &key) const;
    bool isFinalAssembly(const ProductionStage &group) const;
    void expandMaterialDemand(const QString &parent, double multiplier,
                              QMap<qlonglong, ProductionDemand> &grouped) const;
    QList<ProductionStage> m_nodes;
    bool m_usesProcessBom = false;
    bool m_processIssuesOnly = false;
    QList<ProductionStage> m_processStages;
    QStringList m_activeKeys;
    bool m_hasRevision = false;
    QString m_savedPayload;
    bool m_completed = false;
};
