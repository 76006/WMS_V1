#pragma once

#include "core/Session.h"
#include "services/ProductionTask.h"

#include <QSqlDatabase>
#include <QWidget>

class QComboBox;
class QDateEdit;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTableWidget;
class QTextEdit;

class FinishedGoodsInPage final : public QWidget
{
    Q_OBJECT

public:
    FinishedGoodsInPage(QSqlDatabase database, Session session, QWidget *parent = nullptr);

public slots:
    void refreshReferenceData();

signals:
    void stockChanged();

private slots:
    void loadRunDetails();
    void loadStageDetails();
    void loadLocations();
    void generateSerialNumbers();
    void submit();

private:
    QStringList enteredSerialNumbers() const;
    void refreshRecentDocuments();
    void resetSubmissionToken();
    void refreshInspectionChoices();
    void selectInspection();
    void loadReceiptMaterial(qlonglong materialId);

    QSqlDatabase m_database;
    Session m_session;
    QComboBox *m_runCombo = nullptr;
    QComboBox *m_stageCombo = nullptr;
    ProductionTask m_task;
    QComboBox *m_inspectionCombo = nullptr;
    QString m_currentStageKey;
    QString m_bomFingerprint;
    QLineEdit *m_batchEdit = nullptr;
    QLabel *m_productLabel = nullptr;
    QLabel *m_progressLabel = nullptr;
    QDateEdit *m_dateEdit = nullptr;
    QDoubleSpinBox *m_quantitySpin = nullptr;
    QComboBox *m_warehouseCombo = nullptr;
    QComboBox *m_locationCombo = nullptr;
    QLineEdit *m_handlerEdit = nullptr;
    QTextEdit *m_serialEdit = nullptr;
    QPushButton *m_generateButton = nullptr;
    QTextEdit *m_notesEdit = nullptr;
    QPushButton *m_submitButton = nullptr;
    QTableWidget *m_recentTable = nullptr;
    QLabel *m_recentHeading = nullptr;
    QString m_submissionToken;
    qlonglong m_productMaterialId = 0;
    bool m_newComponentMaterial = false;
    double m_plannedQuantity = 0.0;
    double m_receivedQuantity = 0.0;
    bool m_requireSerial = false;
    bool m_requireBatch = false;
    QString m_productCode;
    qlonglong m_currentSourceKey = 0;
};
