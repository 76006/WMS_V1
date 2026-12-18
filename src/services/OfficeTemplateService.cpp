#include "services/OfficeTemplateService.h"
#include "services/ProductionTask.h"

#include "core/SystemProfile.h"
#include "core/IssueDepartment.h"
#include "import/JsonFormRenderer.h"

#include "services/AttachmentService.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QPair>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUrl>
#include <QUuid>
#include <QVariant>

#include <algorithm>
#include <utility>

namespace {
void setError(QString *target, const QString &message)
{
    if (target) *target = message;
}

bool isSpreadsheetFile(const QString &path)
{
    static const QSet<QString> suffixes = {
        QStringLiteral("xls"), QStringLiteral("xlsx"), QStringLiteral("xlsm"),
        QStringLiteral("xlsb"), QStringLiteral("csv"), QStringLiteral("ods")};
    return suffixes.contains(QFileInfo(path).suffix().trimmed().toLower());
}

QString powerShellLiteral(QString value)
{
    value.replace(QLatin1Char('\''), QStringLiteral("''"));
    return QLatin1Char('\'') + value + QLatin1Char('\'');
}

bool launchSpreadsheetEngine(const QStringList &programmaticIds,
                             const QString &executableName,
                             const QString &filePath,
                             QString *errorMessage)
{
    QStringList quotedIds;
    for (const QString &id : programmaticIds) quotedIds.append(powerShellLiteral(id));
    const QString script = QStringLiteral(
        "$ErrorActionPreference='Stop';$exeName=%2;$target=%3;$exe=$null;$messages=@();"
        "$keys=@('Registry::HKEY_CURRENT_USER\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\'+$exeName,"
        "'Registry::HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\'+$exeName,"
        "'Registry::HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\App Paths\\'+$exeName);"
        "foreach($key in $keys){try{$candidate=(Get-Item -LiteralPath $key).GetValue('');"
        "if(Test-Path -LiteralPath $candidate){$exe=$candidate;break}}catch{}};"
        "if($null -eq $exe){$command=Get-Command $exeName -ErrorAction SilentlyContinue;"
        "if($null -ne $command){$exe=$command.Source}};"
        "if($null -eq $exe){foreach($id in @(%1)){$app=$null;try{"
        "$app=New-Object -ComObject $id;$candidate='';"
        "try{$candidate=[string]$app.FullName}catch{};"
        "if([string]::IsNullOrWhiteSpace($candidate) -or -not (Test-Path -LiteralPath $candidate)){"
        "try{$candidate=Join-Path ([string]$app.Path) $exeName}catch{}};"
        "try{$app.Quit()}catch{};if(Test-Path -LiteralPath $candidate){$exe=$candidate;break}}"
        "catch{$messages+=($id+'：'+$_.Exception.Message);if($null -ne $app){try{$app.Quit()}catch{}}}}};"
        "if($null -eq $exe){throw (($messages -join [Environment]::NewLine)+' 未找到 '+$exeName)};"
        "Start-Process -FilePath $exe -ArgumentList ('\"'+$target+'\"')")
                               .arg(quotedIds.join(QLatin1Char(',')),
                                    powerShellLiteral(executableName),
                                    powerShellLiteral(QDir::toNativeSeparators(filePath)));
    QProcess process;
    process.setProgram(QStringLiteral("powershell.exe"));
    process.setArguments({QStringLiteral("-NoLogo"), QStringLiteral("-NoProfile"),
                          QStringLiteral("-STA"), QStringLiteral("-NonInteractive"),
                          QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                          QStringLiteral("-Command"), script});
    process.start();
    if (!process.waitForStarted(10000)) {
        setError(errorMessage, QStringLiteral("无法启动 Windows 表格打开组件：%1")
                                   .arg(process.errorString()));
        return false;
    }
    if (!process.waitForFinished(30000)) {
        process.kill();
        process.waitForFinished();
        setError(errorMessage, QStringLiteral("打开表格超时，请关闭软件中的弹窗后重试。"));
        return false;
    }
    if (process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0) return true;
    const QString details = QString::fromLocal8Bit(process.readAllStandardError()).trimmed();
    setError(errorMessage, details.isEmpty() ? QStringLiteral("所选表格软件没有安装或无法启动。")
                                             : details);
    return false;
}

QString formCode(OfficeFormKind kind)
{
    switch (kind) {
    case OfficeFormKind::Inspection: return QStringLiteral("inspection");
    case OfficeFormKind::RawMaterialInbound: return QStringLiteral("rawInbound");
    case OfficeFormKind::ProductionIssue: return QStringLiteral("productionIssue");
    case OfficeFormKind::FinishedGoodsInbound: return QStringLiteral("finishedInbound");
    case OfficeFormKind::SemiFinishedInbound: return QStringLiteral("semiFinishedInbound");
    case OfficeFormKind::StockOutbound: return QStringLiteral("stockOutbound");
    case OfficeFormKind::DeliveryConfirmation: return QStringLiteral("deliveryConfirmation");
    }
    return {};
}

bool formKindFromCode(const QString &code, OfficeFormKind *kind)
{
    static const QMap<QString, OfficeFormKind> kinds = {
        {QStringLiteral("inspection"), OfficeFormKind::Inspection},
        {QStringLiteral("rawInbound"), OfficeFormKind::RawMaterialInbound},
        {QStringLiteral("productionIssue"), OfficeFormKind::ProductionIssue},
        {QStringLiteral("finishedInbound"), OfficeFormKind::FinishedGoodsInbound},
        {QStringLiteral("semiFinishedInbound"), OfficeFormKind::SemiFinishedInbound},
        {QStringLiteral("stockOutbound"), OfficeFormKind::StockOutbound},
        {QStringLiteral("deliveryConfirmation"), OfficeFormKind::DeliveryConfirmation}
    };
    const auto it = kinds.constFind(code);
    if (it == kinds.cend()) return false;
    if (kind) *kind = it.value();
    return true;
}

bool postedReceiptKind(QSqlDatabase database, qlonglong documentId,
                       OfficeFormKind *kind, QString *error)
{
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
        "SELECT s.stage_key,MIN(CASE WHEN c.code='SEMI' THEN 1 ELSE 0 END) "
        "FROM business_document_items i JOIN materials m ON m.id=i.material_id "
        "LEFT JOIN material_categories c ON c.id=m.category_id "
        "LEFT JOIN production_document_stages s ON s.document_id=i.document_id "
        "WHERE i.document_id=? GROUP BY s.stage_key"));
    query.addBindValue(documentId);
    if (!query.exec() || !query.next()) {
        setError(error, QStringLiteral("无法识别入库物料或完工阶段。%1").arg(query.lastError().text()));
        return false;
    }
    *kind = OfficeTemplateService::productionInboundKind(query.value(0).toString(), query.value(1).toBool());
    return true;
}

// Keep the original form and attachment IDs when regenerating a receipt created under the old kind.
bool changeReceiptKind(QSqlDatabase database, qlonglong documentId, const QString &oldCode,
                       const QString &newCode, QString &payload, QString *error)
{
    auto snapshot = QJsonDocument::fromJson(payload.toUtf8()).object();
    snapshot.insert(QStringLiteral("kind"), newCode);
    const QString updated = QString::fromUtf8(QJsonDocument(snapshot).toJson(QJsonDocument::Compact));
    QSqlQuery query(database);
    query.prepare(QStringLiteral("UPDATE document_forms SET form_kind=?,payload=?,status='PENDING' "
                                 "WHERE document_id=? AND form_kind=?"));
    query.addBindValue(newCode);
    query.addBindValue(updated);
    query.addBindValue(documentId);
    query.addBindValue(oldCode);
    if (!query.exec() || query.numRowsAffected() != 1) {
        setError(error, QStringLiteral("更新入库表单类型失败，请刷新后重试。%1").arg(query.lastError().text()));
        return false;
    }
    payload = updated;
    return true;
}

QString safeFilePart(QString value)
{
    value = value.trimmed();
    value.replace(QRegularExpression(QStringLiteral("[\\\\/:*?\"<>|]+")), QStringLiteral("_"));
    return value.isEmpty() ? QStringLiteral("未编号") : value;
}

bool isHandwrittenSignatureField(const QString &key)
{
    static const QSet<QString> fields = {
        QStringLiteral("warehouseKeeper"),
        QStringLiteral("departmentManager"),
        QStringLiteral("firstIssuer"),
        QStringLiteral("firstApprover"),
        QStringLiteral("secondIssuer"),
        QStringLiteral("secondApprover"),
        QStringLiteral("returner"),
        QStringLiteral("returnApprover"),
        QStringLiteral("reviewer"),
        QStringLiteral("qualityManager"),
        QStringLiteral("generalManager"),
        QStringLiteral("receiver"),
        QStringLiteral("inspector")
    };
    return fields.contains(key);
}
}

QString OfficeTemplateService::formTitle(OfficeFormKind kind)
{
    switch (kind) {
    case OfficeFormKind::Inspection: return QStringLiteral("材料检验通知单");
    case OfficeFormKind::RawMaterialInbound: return QStringLiteral("原材料入库单");
    case OfficeFormKind::ProductionIssue: return QStringLiteral("领料单");
    case OfficeFormKind::FinishedGoodsInbound: return QStringLiteral("成品入库单");
    case OfficeFormKind::SemiFinishedInbound: return QStringLiteral("半成品入库单");
    case OfficeFormKind::StockOutbound: return QStringLiteral("出库单");
    case OfficeFormKind::DeliveryConfirmation: return QStringLiteral("送货确认单");
    }
    return QStringLiteral("业务单据");
}

OfficeFormKind OfficeTemplateService::productionInboundKind(const QString &stageKey, bool allSemiFinished)
{
    if ((!stageKey.isEmpty() && stageKey != QStringLiteral("0")) || allSemiFinished)
        return OfficeFormKind::SemiFinishedInbound;
    return OfficeFormKind::FinishedGoodsInbound;
}

OfficeFormKind OfficeTemplateService::productionInboundKind(const QString &stageKey,
                                                           const QList<OfficeTemplateLine> &lines)
{
    return productionInboundKind(stageKey, !lines.isEmpty()
        && std::all_of(lines.cbegin(), lines.cend(),
                       [](const OfficeTemplateLine &line) { return line.semiFinishedMaterial; }));
}

QString OfficeTemplateService::templateFileName(OfficeFormKind kind)
{
    return formTitle(kind) + QStringLiteral(".json");
}

QString OfficeTemplateService::outputFileName(const OfficeTemplateDocument &document)
{
    return QStringLiteral("%1_%2.xlsx")
        .arg(formTitle(document.kind), safeFilePart(document.documentNumber));
}

QString OfficeTemplateService::archiveRootPath()
{
    const QString documentsPath =
        QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    return documentsPath.isEmpty()
        ? QString()
        : QDir(documentsPath).filePath(SystemProfile::archiveDirectoryName());
}

QString OfficeTemplateService::archiveFilePath(const OfficeTemplateDocument &document)
{
    const QString rootPath = archiveRootPath();
    const QString number = document.documentNumber.trimmed();
    if (rootPath.isEmpty() || number.isEmpty()) return {};
    const QString base = QDir(QDir(rootPath).filePath(formTitle(document.kind))).filePath(safeFilePart(number));
    const QString current = base + QStringLiteral(".xlsx");
    const QString legacy = base + QStringLiteral(".xls");
    if (!QFileInfo::exists(current) && QFileInfo::exists(legacy)) return legacy;
    return current;
}

bool OfficeTemplateService::archiveReversedDocumentForms(QSqlDatabase database,
                                                         qlonglong documentId,
                                                         QStringList *archivedPaths,
                                                         QStringList *errors)
{
    if (documentId <= 0 || !database.isOpen()) {
        if (errors) errors->append(QStringLiteral("单据编号无效或数据库未打开。"));
        return false;
    }
    QSqlQuery forms(database);
    forms.prepare(QStringLiteral(
        "SELECT payload FROM document_forms WHERE document_id=? ORDER BY id"));
    forms.addBindValue(documentId);
    if (!forms.exec()) {
        if (errors) errors->append(QStringLiteral("读取撤销单据的表单记录失败：%1")
                                       .arg(forms.lastError().text()));
        return false;
    }
    bool allOk = true;
    while (forms.next()) {
        OfficeTemplateDocument document;
        QString parseError;
        if (!documentFromPayload(forms.value(0).toString(), &document, &parseError)) {
            allOk = false;
            if (errors) errors->append(QStringLiteral("读取表单归档地址失败：%1").arg(parseError));
            continue;
        }
        const QString sourcePath = archiveFilePath(document);
        if (sourcePath.isEmpty()) {
            allOk = false;
            if (errors) errors->append(QStringLiteral("%1没有可用的本地归档地址。")
                                           .arg(formTitle(document.kind)));
            continue;
        }
        const QFileInfo sourceInfo(sourcePath);
        const QDir directory = sourceInfo.dir();
        QDir cancelledDir(directory.filePath(QStringLiteral("已撤销")));
        if (!directory.mkpath(QStringLiteral("已撤销"))) {
            allOk = false;
            if (errors) errors->append(QStringLiteral("无法创建撤销归档目录：%1")
                                           .arg(QDir::toNativeSeparators(cancelledDir.path())));
            continue;
        }
        // A document regenerated after upgrading can have both a historical .xls
        // and a current .xlsx. Retrying reversal must also find already moved files.
        bool found = false;
        for (const auto &suffix : {QStringLiteral(".xlsx"), QStringLiteral(".xls")}) {
            const QString fileName = sourceInfo.completeBaseName() + suffix;
            const QString original = directory.filePath(fileName);
            QString target = cancelledDir.filePath(QStringLiteral("已撤销-") + fileName);
            const bool previouslyMoved = QFileInfo::exists(target);
            if (!QFileInfo::exists(original) && !previouslyMoved) continue;
            found = true;
            if (QFileInfo::exists(original)) {
                if (previouslyMoved) {
                    target = cancelledDir.filePath(QStringLiteral("已撤销-%1-%2%3").arg(
                        sourceInfo.completeBaseName(), QUuid::createUuid().toString(QUuid::Id128), suffix));
                }
                if (!QFile::rename(original, target)) {
                    allOk = false;
                    if (errors) errors->append(QStringLiteral("无法移动表单文件（文件可能正被占用）：%1")
                                                   .arg(QDir::toNativeSeparators(original)));
                    continue;
                }
            }
            if (archivedPaths) archivedPaths->append(QDir::toNativeSeparators(target));
        }
        if (!found) {
            allOk = false;
            if (errors) errors->append(QStringLiteral("未找到需要归档的表单文件：%1")
                                           .arg(QDir::toNativeSeparators(sourcePath)));
        }
    }
    return allOk;
}

QList<OfficeTemplateLine> OfficeTemplateService::materialLines(
    QSqlDatabase database,
    const QList<StockMovementRequest> &lines,
    QString *errorMessage)
{
    QList<OfficeTemplateLine> result;
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
        "SELECT m.code,m.name,m.specification,m.unit,m.unit_usage,b.supplier,c.code "
        "FROM materials m LEFT JOIN batches b ON b.material_id=m.id AND b.batch_no=? "
        "LEFT JOIN material_categories c ON c.id=m.category_id "
        "WHERE m.id=?"));
    for (const StockMovementRequest &source : lines) {
        query.bindValue(0, source.batchNo.trimmed());
        query.bindValue(1, source.materialId);
        if (!query.exec() || !query.next()) {
            setError(errorMessage,
                     QStringLiteral("读取物料 %1 的模板资料失败：%2")
                         .arg(source.materialId)
                         .arg(query.lastError().text()));
            return {};
        }
        OfficeTemplateLine line;
        line.materialCode = query.value(0).toString();
        line.materialName = query.value(1).toString();
        line.specification = query.value(2).toString();
        line.unit = query.value(3).toString();
        line.unitUsage = query.value(4).toDouble();
        line.semiFinishedMaterial = query.value(6).toString() == QStringLiteral("SEMI");
        if (source.unitUsage >= 0.0) line.unitUsage = source.unitUsage;
        line.quantity = source.quantity;
        line.batchNo = source.batchNo;
        line.serialNumbers = source.serialNumbers.join(QStringLiteral("、"));
        line.notes = source.notes;
        line.supplier = source.supplier.trimmed().isEmpty()
            ? query.value(5).toString() : source.supplier.trimmed();
        line.externalQuantity = source.externalDispatch ? source.quantity : 0.0;
        line.reworkQuantity = source.secondaryDispatch ? source.quantity : 0.0;
        line.lossQuantity = source.lossMarked ? source.quantity : 0.0;
        line.returnQuantity = source.returnToStock ? source.quantity : 0.0;
        result.append(line);
    }
    return result;
}

QString OfficeTemplateService::findTemplateFile(OfficeFormKind kind)
{
    const QString fileName = templateFileName(kind);
    QStringList roots;
    roots << QCoreApplication::applicationDirPath() << QDir::currentPath();
    QDir parent(QCoreApplication::applicationDirPath());
    for (int level = 0; level < 5 && parent.cdUp(); ++level) roots << parent.absolutePath();
    for (const QString &root : std::as_const(roots)) {
        const QString candidate = QDir(root).filePath(
            QStringLiteral("%1/%2").arg(SystemProfile::templateDirectoryName(), fileName));
        if (QFileInfo::exists(candidate)) return QDir::toNativeSeparators(candidate);
    }
    return {};
}

QJsonObject OfficeTemplateService::lineToJson(const OfficeTemplateLine &line)
{
    QJsonObject value;
    value.insert(QStringLiteral("code"), line.materialCode);
    value.insert(QStringLiteral("name"), line.materialName);
    value.insert(QStringLiteral("specification"), line.specification);
    value.insert(QStringLiteral("unit"), line.unit);
    value.insert(QStringLiteral("quantity"), line.quantity);
    value.insert(QStringLiteral("batchNo"), line.batchNo);
    value.insert(QStringLiteral("serialNumbers"), line.serialNumbers);
    value.insert(QStringLiteral("notes"), line.notes);
    value.insert(QStringLiteral("orderNumber"), line.orderNumber);
    value.insert(QStringLiteral("supplier"), line.supplier);
    value.insert(QStringLiteral("unitUsage"), line.unitUsage);
    value.insert(QStringLiteral("externalQuantity"), line.externalQuantity);
    value.insert(QStringLiteral("reworkQuantity"), line.reworkQuantity);
    value.insert(QStringLiteral("lossQuantity"), line.lossQuantity);
    value.insert(QStringLiteral("returnQuantity"), line.returnQuantity);
    return value;
}

OfficeTemplateLine OfficeTemplateService::lineFromJson(const QJsonObject &value)
{
    OfficeTemplateLine line;
    line.materialCode = value.value(QStringLiteral("code")).toString();
    line.materialName = value.value(QStringLiteral("name")).toString();
    line.specification = value.value(QStringLiteral("specification")).toString();
    line.unit = value.value(QStringLiteral("unit")).toString();
    line.quantity = value.value(QStringLiteral("quantity")).toDouble();
    line.batchNo = value.value(QStringLiteral("batchNo")).toString();
    line.serialNumbers = value.value(QStringLiteral("serialNumbers")).toString();
    line.notes = value.value(QStringLiteral("notes")).toString();
    line.orderNumber = value.value(QStringLiteral("orderNumber")).toString();
    line.supplier = value.value(QStringLiteral("supplier")).toString();
    line.unitUsage = value.value(QStringLiteral("unitUsage")).toDouble();
    line.externalQuantity = value.value(QStringLiteral("externalQuantity")).toDouble();
    line.reworkQuantity = value.value(QStringLiteral("reworkQuantity")).toDouble();
    line.lossQuantity = value.value(QStringLiteral("lossQuantity")).toDouble();
    line.returnQuantity = value.value(QStringLiteral("returnQuantity")).toDouble();
    return line;
}

QJsonObject OfficeTemplateService::documentToJson(const OfficeTemplateDocument &document)
{
    QJsonObject root;
    root.insert(QStringLiteral("kind"), formCode(document.kind));
    root.insert(QStringLiteral("documentNumber"), document.documentNumber);
    root.insert(QStringLiteral("documentDate"),
                document.documentDate.toString(QStringLiteral("yyyy-MM-dd")));
    QJsonObject fields;
    for (auto it = document.fields.cbegin(); it != document.fields.cend(); ++it)
        fields.insert(it.key(), it.value());
    root.insert(QStringLiteral("fields"), fields);
    QJsonArray lines;
    for (const OfficeTemplateLine &line : document.lines) lines.append(lineToJson(line));
    root.insert(QStringLiteral("lines"), lines);
    return root;
}

bool OfficeTemplateService::documentFromJson(const QJsonObject &value,
                                             OfficeTemplateDocument *document,
                                             QString *errorMessage)
{
    if (!document) {
        setError(errorMessage, QStringLiteral("表单资料无效。"));
        return false;
    }
    const QString code = value.value(QStringLiteral("kind")).toString();
    OfficeFormKind kind = OfficeFormKind::StockOutbound;
    if (!formKindFromCode(code, &kind)) {
        setError(errorMessage, QStringLiteral("无法识别的表单类型：%1").arg(code));
        return false;
    }
    OfficeTemplateDocument result;
    result.kind = kind;
    result.documentNumber = value.value(QStringLiteral("documentNumber")).toString();
    result.documentDate = QDate::fromString(
        value.value(QStringLiteral("documentDate")).toString(), QStringLiteral("yyyy-MM-dd"));
    const QJsonObject fields = value.value(QStringLiteral("fields")).toObject();
    for (auto it = fields.begin(); it != fields.end(); ++it)
        result.fields.insert(it.key(), it.value().toString());
    const QJsonArray lines = value.value(QStringLiteral("lines")).toArray();
    for (const QJsonValue &line : lines) {
        if (line.isObject()) result.lines.append(lineFromJson(line.toObject()));
    }
    *document = result;
    return true;
}

bool OfficeTemplateService::documentFromPayload(const QString &payload,
                                                OfficeTemplateDocument *document,
                                                QString *errorMessage)
{
    QJsonParseError parseError;
    const QJsonDocument json = QJsonDocument::fromJson(payload.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        setError(errorMessage, QStringLiteral("表单资料无法解析：%1").arg(parseError.errorString()));
        return false;
    }
    return documentFromJson(json.object(), document, errorMessage);
}

bool OfficeTemplateService::renderToFile(const OfficeTemplateDocument &document,
                                         const QString &outputPath,
                                         QString *errorMessage)
{
    if (document.lines.isEmpty()) {
        setError(errorMessage, QStringLiteral("%1没有可填写的明细。")
                                   .arg(formTitle(document.kind)));
        return false;
    }
    const QString templatePath = findTemplateFile(document.kind);
    if (templatePath.isEmpty()) {
        setError(errorMessage,
                 QStringLiteral("找不到模板“%1”。请确认“%2”文件夹位于程序目录或项目目录。")
                     .arg(templateFileName(document.kind),
                          SystemProfile::templateDirectoryName()));
        return false;
    }
    QJsonObject root = documentToJson(document);
    QJsonObject fields = root.value(QStringLiteral("fields")).toObject();
    for (auto it = document.fields.cbegin(); it != document.fields.cend(); ++it) {
        if (isHandwrittenSignatureField(it.key())) fields.remove(it.key());
    }
    root.insert(QStringLiteral("fields"), fields);
    double total = 0;
    for (const auto &line : document.lines) total += line.quantity;
    root.insert(QStringLiteral("totalQuantity"), total);
    const auto urgency = document.fields.value(QStringLiteral("urgency")).trimmed().toUpper();
    root.insert(QStringLiteral("expeditedMark"), urgency == "EXPEDITED" ? QStringLiteral("☑") : QStringLiteral("□"));
    root.insert(QStringLiteral("urgentMark"), urgency == "URGENT" ? QStringLiteral("☑") : QStringLiteral("□"));
    root.insert(QStringLiteral("normalMark"), urgency.isEmpty() || urgency == "NORMAL" ? QStringLiteral("☑") : QStringLiteral("□"));
    QString outboundCompany;
    for (const auto key : {"customerCompany", "destination", "purpose"}) {
        outboundCompany = document.fields.value(key).trimmed();
        if (!outboundCompany.isEmpty()) break;
    }
    root.insert(QStringLiteral("outboundCompany"), outboundCompany);
    return JsonFormRenderer::write(templatePath, root, outputPath, errorMessage);
}

bool OfficeTemplateService::saveToDocumentsArchive(const OfficeTemplateDocument &document,
                                                   QString *savedPath,
                                                   QString *errorMessage)
{
    if (savedPath) savedPath->clear();
    const QString number = document.documentNumber.trimmed();
    if (number.isEmpty()) {
        setError(errorMessage,
                 QStringLiteral("%1缺少单号，无法保存到归档文件夹。").arg(formTitle(document.kind)));
        return false;
    }
    // 归档文件名与正式附件保持一致：只用单号，不带表单名称或随机预览名。
    const QString rootPath = archiveRootPath();
    if (rootPath.isEmpty()) {
        setError(errorMessage, QStringLiteral("无法获取“我的文档”目录。"));
        return false;
    }
    const QString formDirectory = QDir(rootPath).filePath(formTitle(document.kind));
    if (!QDir().mkpath(formDirectory) || !QDir(formDirectory).exists()) {
        setError(errorMessage, QStringLiteral("无法创建表单归档目录：%1")
                                   .arg(QDir::toNativeSeparators(formDirectory)));
        return false;
    }
    const QString archiveFileName = QStringLiteral("%1.xlsx").arg(safeFilePart(number));
    const QString archivePath = QDir(formDirectory).filePath(archiveFileName);
    const auto setArchiveError = [errorMessage, &archivePath](const QString &reason) {
        setError(errorMessage, QStringLiteral("无法保存表单到：%1（%2）")
                                   .arg(QDir::toNativeSeparators(archivePath), reason));
    };

    // 先在临时目录完整生成表单，成功后才原子替换归档，绝不提前破坏已有的有效正本。
    QTemporaryDir workDirectory;
    if (!workDirectory.isValid()) {
        setError(errorMessage, QStringLiteral("无法创建表单临时目录。"));
        return false;
    }
    const QString renderedPath = workDirectory.filePath(archiveFileName);
    QString renderError;
    if (!renderToFile(document, renderedPath, &renderError)) {
        setError(errorMessage, renderError);
        return false;
    }
    QFile renderedFile(renderedPath);
    if (!renderedFile.open(QIODevice::ReadOnly)) {
        setError(errorMessage, QStringLiteral("无法读取已生成的%1：%2")
                                   .arg(formTitle(document.kind), renderedFile.errorString()));
        return false;
    }
    const QByteArray data = renderedFile.readAll();
    renderedFile.close();
    if (data.isEmpty()) {
        setError(errorMessage, QStringLiteral("%1生成后为空。").arg(formTitle(document.kind)));
        return false;
    }

    QSaveFile archiveFile(archivePath);
    if (!archiveFile.open(QIODevice::WriteOnly)) {
        setArchiveError(archiveFile.errorString());
        return false;
    }
    if (archiveFile.write(data) != data.size()) {
        archiveFile.cancelWriting();
        setArchiveError(archiveFile.errorString());
        return false;
    }
    if (!archiveFile.commit()) {
        setArchiveError(QStringLiteral("%1，请确认文件没有被 Excel 或 WPS 表格占用")
                            .arg(archiveFile.errorString()));
        return false;
    }
    if (savedPath) *savedPath = archivePath;
    return true;
}

bool OfficeTemplateService::openPreview(const OfficeTemplateDocument &document, QWidget *parent)
{
    const QString root = SystemProfile::temporaryPath(QStringLiteral("form-previews"));
    QDir().mkpath(root);
    const QString path = QDir(root).filePath(
        QStringLiteral("%1_%2.xlsx")
            .arg(formTitle(document.kind),
                 QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QString error;
    if (!renderToFile(document, path, &error)) {
        if (parent) QMessageBox::warning(parent, QStringLiteral("模板预览失败"), error);
        return false;
    }
    return openFileWithApplicationChoice(path, parent);
}

bool OfficeTemplateService::openFileWithApplicationChoice(const QString &filePath, QWidget *parent)
{
    const QFileInfo file(filePath);
    if (!file.isFile()) {
        if (parent) QMessageBox::warning(parent, QStringLiteral("无法打开文件"),
                                         QStringLiteral("文件不存在：%1").arg(filePath));
        return false;
    }
    if (!isSpreadsheetFile(filePath)) {
        if (QDesktopServices::openUrl(QUrl::fromLocalFile(filePath))) return true;
        if (parent) QMessageBox::warning(parent, QStringLiteral("无法打开文件"),
                                         QStringLiteral("Windows 没有可打开此文件类型的程序。"));
        return false;
    }

    QMessageBox choice(parent);
    choice.setWindowTitle(QStringLiteral("选择表格软件"));
    choice.setIcon(QMessageBox::Question);
    choice.setText(QStringLiteral("请选择用于打开该表格的软件：\n%1").arg(file.fileName()));
    auto *wps = choice.addButton(QStringLiteral("WPS 表格"), QMessageBox::AcceptRole);
    auto *excel = choice.addButton(QStringLiteral("Microsoft Excel"), QMessageBox::AcceptRole);
    auto *cancel = choice.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
    choice.setDefaultButton(wps);
    choice.setEscapeButton(cancel);
    choice.exec();
    if (choice.clickedButton() == cancel || !choice.clickedButton()) return true;
    if (choice.clickedButton() != wps && choice.clickedButton() != excel) return true;

    const bool useWps = choice.clickedButton() == wps;
    QString error;
    const bool opened = launchSpreadsheetEngine(
        useWps ? QStringList{QStringLiteral("Ket.Application"), QStringLiteral("ET.Application")}
               : QStringList{QStringLiteral("Excel.Application")},
        useWps ? QStringLiteral("et.exe") : QStringLiteral("excel.exe"),
        filePath, &error);
    if (!opened && parent) {
        QMessageBox::warning(parent, QStringLiteral("无法使用所选软件打开"),
                             QStringLiteral("无法使用 %1 打开表格。请确认该软件已正常安装。\n\n%2")
                                 .arg(useWps ? QStringLiteral("WPS 表格")
                                             : QStringLiteral("Microsoft Excel"), error));
    }
    return opened;
}

bool OfficeTemplateService::hasIncompleteDocumentForms(QSqlDatabase database, qlonglong documentId)
{
    if (documentId <= 0) return false;
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
        "SELECT 1 FROM document_forms WHERE document_id=? AND status IN ('PENDING','FAILED') LIMIT 1"));
    query.addBindValue(documentId);
    if (!query.exec()) return false;
    return query.next();
}

bool OfficeTemplateService::upsertDocumentForm(QSqlDatabase database,
                                               qlonglong documentId,
                                               const OfficeTemplateDocument &document,
                                               qlonglong *formRecordId,
                                               QString *errorMessage)
{
    const QString payload = QString::fromUtf8(
        QJsonDocument(documentToJson(document)).toJson(QJsonDocument::Compact));
    QSqlQuery insert(database);
    insert.prepare(QStringLiteral(
        "INSERT INTO document_forms(document_id,form_kind,payload,status,last_error) "
        "VALUES(?,?,?,'PENDING','') "
        "ON CONFLICT(document_id,form_kind) DO UPDATE SET "
        "payload=excluded.payload,status='PENDING',last_error='',"
        "updated_at=strftime('%Y-%m-%d %H:%M:%f','now','localtime')"));
    insert.addBindValue(documentId);
    insert.addBindValue(formCode(document.kind));
    insert.addBindValue(payload);
    if (!insert.exec()) {
        setError(errorMessage, QStringLiteral("无法保存表单恢复记录：%1")
                                   .arg(insert.lastError().text()));
        return false;
    }

    QSqlQuery query(database);
    query.prepare(QStringLiteral(
        "SELECT id FROM document_forms WHERE document_id=? AND form_kind=?"));
    query.addBindValue(documentId);
    query.addBindValue(formCode(document.kind));
    if (!query.exec() || !query.next()) {
        setError(errorMessage, QStringLiteral("无法读取表单恢复记录：%1")
                                   .arg(query.lastError().text()));
        return false;
    }
    if (formRecordId) *formRecordId = query.value(0).toLongLong();
    return true;
}

void OfficeTemplateService::markDocumentFormFailed(QSqlDatabase database,
                                                   qlonglong formRecordId,
                                                   const QString &message,
                                                   QString *errorMessage)
{
    // 只更新状态和错误原因，始终保留已存入的载荷，便于之后重试。
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
        "UPDATE document_forms SET status='FAILED',last_error=?,"
        "updated_at=strftime('%Y-%m-%d %H:%M:%f','now','localtime') WHERE id=?"));
    query.addBindValue(message);
    query.addBindValue(formRecordId);
    QString text = message;
    if (!query.exec()) {
        text += QStringLiteral("\n（同时无法更新表单记录状态：%1）")
                    .arg(query.lastError().text());
    }
    setError(errorMessage, text);
}

bool OfficeTemplateService::markDocumentFormCompleted(QSqlDatabase database,
                                                      qlonglong formRecordId,
                                                      qlonglong attachmentId,
                                                      QString *errorMessage)
{
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
        "UPDATE document_forms SET status='COMPLETED',last_error='',attachment_id=?,"
        "updated_at=strftime('%Y-%m-%d %H:%M:%f','now','localtime') WHERE id=?"));
    query.addBindValue(attachmentId > 0 ? QVariant(attachmentId) : QVariant());
    query.addBindValue(formRecordId);
    if (!query.exec()) {
        setError(errorMessage, QStringLiteral("表单已生成，但无法更新表单记录状态：%1")
                                   .arg(query.lastError().text()));
        return false;
    }
    return true;
}

bool OfficeTemplateService::storeDocumentFormAttachment(QSqlDatabase database,
                                                        qlonglong formRecordId,
                                                        qlonglong attachmentId,
                                                        QString *errorMessage)
{
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
        "UPDATE document_forms SET attachment_id=?,"
        "updated_at=strftime('%Y-%m-%d %H:%M:%f','now','localtime') WHERE id=?"));
    query.addBindValue(attachmentId);
    query.addBindValue(formRecordId);
    if (!query.exec()) {
        setError(errorMessage, QStringLiteral("附件已上传，但无法记录表单附件：%1")
                                   .arg(query.lastError().text()));
        return false;
    }
    return true;
}

qlonglong OfficeTemplateService::documentFormAttachmentId(QSqlDatabase database,
                                                          qlonglong formRecordId)
{
    QSqlQuery query(database);
    query.prepare(QStringLiteral("SELECT attachment_id FROM document_forms WHERE id=?"));
    query.addBindValue(formRecordId);
    if (!query.exec() || !query.next()) return 0;
    return query.value(0).toLongLong();
}

bool OfficeTemplateService::isReusableAttachment(QSqlDatabase database,
                                                 qlonglong documentId,
                                                 qlonglong attachmentId)
{
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
        "SELECT 1 FROM attachments WHERE id=? AND business_type='business_document' "
        "AND business_id=? AND is_deleted=0"));
    query.addBindValue(attachmentId);
    query.addBindValue(documentId);
    return query.exec() && query.next();
}

QString OfficeTemplateService::incompleteFormHint(bool formCompleted)
{
    return formCompleted
        ? QStringLiteral("业务单据已生效，库存没有变化；表单已保存到数据库附件和“我的文档\\%1”归档文件夹并标记为已完成。")
              .arg(SystemProfile::archiveDirectoryName())
        : QStringLiteral("业务单据已生效，库存没有变化；表单记录已保留，可在“表单管理”中选择该表单并点击“重新生成未完成表单”重试。");
}

bool OfficeTemplateService::attachToDocument(const OfficeTemplateDocument &document,
                                             QSqlDatabase database,
                                             qlonglong operatorId,
                                             qlonglong businessDocumentId,
                                             QString *errorMessage,
                                             bool openArchivedFile)
{
    qlonglong formRecordId = 0;
    QString error;
    if (!upsertDocumentForm(database, businessDocumentId, document, &formRecordId, &error)) {
        setError(errorMessage, error);
        return false;
    }
    bool formCompleted = false;
    error.clear();
    if (persistDocumentForm(database, operatorId, businessDocumentId, formRecordId, document,
                            &formCompleted, &error, openArchivedFile)) {
        return true;
    }
    setError(errorMessage,
             QStringLiteral("%1\n\n%2").arg(error, incompleteFormHint(formCompleted)));
    return false;
}

bool OfficeTemplateService::attachToInspectionNotice(const OfficeTemplateDocument &document,
                                                     QSqlDatabase database,
                                                     qlonglong operatorId,
                                                     qlonglong inspectionNoticeId,
                                                     QString *savedPath,
                                                     QString *errorMessage)
{
    if (savedPath) savedPath->clear();
    if (!database.isOpen() || operatorId <= 0 || inspectionNoticeId <= 0
        || document.kind != OfficeFormKind::Inspection) {
        setError(errorMessage, QStringLiteral("材料检验通知单、当前用户或数据库无效。"));
        return false;
    }

    QSqlQuery notice(database);
    notice.prepare(QStringLiteral(
        "SELECT inspection_no,template_file_attachment_id FROM inspection_notices WHERE id=?"));
    notice.addBindValue(inspectionNoticeId);
    if (!notice.exec() || !notice.next()) {
        setError(errorMessage, QStringLiteral("找不到需要保存的材料检验通知单。"));
        return false;
    }
    const QString inspectionNumber = notice.value(0).toString();
    if (inspectionNumber.compare(document.documentNumber.trimmed(), Qt::CaseInsensitive) != 0) {
        setError(errorMessage, QStringLiteral("通知单号与待保存表单不一致，已停止保存。"));
        return false;
    }

    QString archivePath;
    QString archiveError;
    if (!saveToDocumentsArchive(document, &archivePath, &archiveError)) {
        setError(errorMessage, archiveError);
        return false;
    }
    QFile archiveFile(archivePath);
    if (!archiveFile.open(QIODevice::ReadOnly)) {
        setError(errorMessage, QStringLiteral("无法读取已归档的材料检验通知单：%1")
                                   .arg(archiveFile.errorString()));
        return false;
    }
    const QByteArray data = archiveFile.readAll();
    archiveFile.close();
    if (data.isEmpty() || data.size() > AttachmentService::MaximumAttachmentBytes) {
        setError(errorMessage, data.isEmpty()
                                   ? QStringLiteral("材料检验通知单生成后为空。")
                                   : QStringLiteral("材料检验通知单附件不能超过50 MB。"));
        return false;
    }
    const QString fileName = outputFileName(document);
    const QString mime = QStringLiteral("application/vnd.openxmlformats-officedocument.spreadsheetml.sheet");
    const QString sha256 = QString::fromLatin1(
        QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
    qlonglong attachmentId = notice.value(1).toLongLong();
    if (attachmentId > 0) {
        QSqlQuery valid(database);
        valid.prepare(QStringLiteral(
            "SELECT 1 FROM attachments WHERE id=? AND business_type='inspection_notice' "
            "AND business_id=?"));
        valid.addBindValue(attachmentId);
        valid.addBindValue(inspectionNoticeId);
        if (!valid.exec() || !valid.next()) attachmentId = 0;
    }

    if (!database.transaction()) {
        setError(errorMessage, QStringLiteral("无法开始保存通知单附件：%1")
                                   .arg(database.lastError().text()));
        return false;
    }
    QSqlQuery attachment(database);
    if (attachmentId > 0) {
        attachment.prepare(QStringLiteral(
            "UPDATE attachments SET original_file_name=?,mime_type=?,file_size=?,sha256=?,"
            "file_data=?,uploaded_by=?,uploaded_at=strftime('%Y-%m-%d %H:%M:%f','now','localtime'),"
            "is_deleted=0,deleted_by=NULL,deleted_at=NULL WHERE id=?"));
        attachment.addBindValue(fileName);
        attachment.addBindValue(mime);
        attachment.addBindValue(data.size());
        attachment.addBindValue(sha256);
        attachment.addBindValue(data);
        attachment.addBindValue(operatorId);
        attachment.addBindValue(attachmentId);
    } else {
        attachment.prepare(QStringLiteral(
            "INSERT INTO attachments(business_type,business_id,original_file_name,mime_type,"
            "file_size,sha256,file_data,uploaded_by) VALUES('inspection_notice',?,?,?,?,?,?,?)"));
        attachment.addBindValue(inspectionNoticeId);
        attachment.addBindValue(fileName);
        attachment.addBindValue(mime);
        attachment.addBindValue(data.size());
        attachment.addBindValue(sha256);
        attachment.addBindValue(data);
        attachment.addBindValue(operatorId);
    }
    if (!attachment.exec()) {
        const QString databaseError = attachment.lastError().text();
        database.rollback();
        setError(errorMessage, QStringLiteral("保存材料检验通知单附件失败：%1")
                                   .arg(databaseError));
        return false;
    }
    if (attachmentId <= 0) attachmentId = attachment.lastInsertId().toLongLong();

    const QString payload = QString::fromUtf8(
        QJsonDocument(documentToJson(document)).toJson(QJsonDocument::Compact));
    QSqlQuery updateNotice(database);
    updateNotice.prepare(QStringLiteral(
        "UPDATE inspection_notices SET template_file_attachment_id=?,template_payload=?,"
        "archive_path=?,updated_by=?,"
        "updated_at=strftime('%Y-%m-%d %H:%M:%f','now','localtime') WHERE id=?"));
    updateNotice.addBindValue(attachmentId);
    updateNotice.addBindValue(payload);
    updateNotice.addBindValue(QDir::toNativeSeparators(archivePath));
    updateNotice.addBindValue(operatorId);
    updateNotice.addBindValue(inspectionNoticeId);
    QSqlQuery audit(database);
    audit.prepare(QStringLiteral(
        "INSERT INTO audit_logs(user_id,action,entity_type,entity_id,detail) "
        "VALUES(?,'INSPECTION_NOTICE_FORM_SAVE','inspection_notice',?,?)"));
    audit.addBindValue(operatorId);
    audit.addBindValue(inspectionNoticeId);
    audit.addBindValue(QStringLiteral("%1 / %2")
                           .arg(inspectionNumber, QDir::toNativeSeparators(archivePath)));
    if (!updateNotice.exec() || updateNotice.numRowsAffected() != 1 || !audit.exec()
        || !database.commit()) {
        const QString databaseError = !updateNotice.lastError().text().isEmpty()
            ? updateNotice.lastError().text()
            : (!audit.lastError().text().isEmpty() ? audit.lastError().text()
                                                   : database.lastError().text());
        database.rollback();
        setError(errorMessage, QStringLiteral("记录材料检验通知单附件失败：%1")
                                   .arg(databaseError));
        return false;
    }
    if (savedPath) *savedPath = archivePath;
    return true;
}

bool OfficeTemplateService::retryIncompleteDocumentForms(QSqlDatabase database,
                                                         qlonglong operatorId,
                                                         qlonglong documentId,
                                                         QStringList *completedTitles,
                                                         QStringList *errors,
                                                         bool openArchivedFiles)
{
    if (documentId <= 0) {
        if (errors) errors->append(QStringLiteral("没有选择业务单据。"));
        return false;
    }
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
        "SELECT id,payload FROM document_forms WHERE document_id=? "
        "AND status IN ('PENDING','FAILED') ORDER BY id"));
    query.addBindValue(documentId);
    if (!query.exec()) {
        if (errors) {
            errors->append(QStringLiteral("读取未完成表单失败：%1").arg(query.lastError().text()));
        }
        return false;
    }
    QList<QPair<qlonglong, QString>> records;
    while (query.next()) {
        records.append(qMakePair(query.value(0).toLongLong(), query.value(1).toString()));
    }
    if (records.isEmpty()) return true;

    bool allCompleted = true;
    for (auto &record : records) {
        OfficeTemplateDocument document;
        QString parseError;
        if (!documentFromPayload(record.second, &document, &parseError)) {
            const QString message = QStringLiteral("表单记录 %1 无法重试：%2")
                                        .arg(record.first)
                                        .arg(parseError);
            markDocumentFormFailed(database, record.first, message, nullptr);
            if (errors) errors->append(message);
            allCompleted = false;
            continue;
        }
        if (document.kind == OfficeFormKind::FinishedGoodsInbound) {
            OfficeFormKind kind;
            if (!postedReceiptKind(database, documentId, &kind, &parseError)
                || (kind != document.kind && !changeReceiptKind(database, documentId,
                    formCode(document.kind), formCode(kind), record.second, &parseError))) {
                if (errors) errors->append(parseError);
                allCompleted = false;
                continue;
            }
            document.kind = kind;
        }
        const QString title = formTitle(document.kind);
        bool formCompleted = false;
        QString persistError;
        if (!persistDocumentForm(database, operatorId, documentId, record.first, document,
                                 &formCompleted, &persistError, openArchivedFiles)) {
            if (!formCompleted) allCompleted = false;
            if (errors) errors->append(QStringLiteral("%1：%2").arg(title, persistError));
            if (formCompleted && completedTitles) {
                completedTitles->append(QDir::toNativeSeparators(archiveFilePath(document)));
            }
            continue;
        }
        if (completedTitles) {
            completedTitles->append(QDir::toNativeSeparators(archiveFilePath(document)));
        }
    }
    return allCompleted;
}

bool OfficeTemplateService::persistDocumentForm(QSqlDatabase database,
                                                qlonglong operatorId,
                                                qlonglong documentId,
                                                qlonglong formRecordId,
                                                const OfficeTemplateDocument &document,
                                                bool *formCompleted,
                                                QString *errorMessage,
                                                bool openArchivedFile)
{
    Q_UNUSED(openArchivedFile);
    if (formCompleted) *formCompleted = false;
    QTemporaryDir workDirectory;
    if (!workDirectory.isValid()) {
        markDocumentFormFailed(database, formRecordId,
                               QStringLiteral("无法创建表单临时目录。"), errorMessage);
        return false;
    }
    const QString fileName = outputFileName(document);
    const QString path = workDirectory.filePath(fileName);
    QString renderError;
    if (!renderToFile(document, path, &renderError)) {
        markDocumentFormFailed(database, formRecordId, renderError, errorMessage);
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        markDocumentFormFailed(database, formRecordId,
                               QStringLiteral("无法读取已生成的表单：%1").arg(file.errorString()),
                               errorMessage);
        return false;
    }
    const QByteArray data = file.readAll();
    file.close();
    const QString mime = QStringLiteral("application/vnd.openxmlformats-officedocument.spreadsheetml.sheet");

    // 重试或修改时复用附件编号，但必须把内容、摘要和上传信息一并替换。
    qlonglong attachmentId = documentFormAttachmentId(database, formRecordId);
    if (attachmentId > 0 && !isReusableAttachment(database, documentId, attachmentId)) {
        attachmentId = 0;
    }
    if (attachmentId > 0) {
        if (!database.transaction()) {
            markDocumentFormFailed(database, formRecordId,
                                   QStringLiteral("无法开始替换表单附件：%1")
                                       .arg(database.lastError().text()),
                                   errorMessage);
            return false;
        }
        QSqlQuery update(database);
        update.prepare(QStringLiteral(
            "UPDATE attachments SET original_file_name=?,mime_type=?,file_size=?,sha256=?,"
            "file_data=?,uploaded_by=?,uploaded_at=strftime('%Y-%m-%d %H:%M:%f','now','localtime'),"
            "is_deleted=0,deleted_by=NULL,deleted_at=NULL WHERE id=? AND business_type='business_document' "
            "AND business_id=?"));
        update.addBindValue(fileName);
        update.addBindValue(mime);
        update.addBindValue(data.size());
        update.addBindValue(QString::fromLatin1(
            QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex()));
        update.addBindValue(data);
        update.addBindValue(operatorId);
        update.addBindValue(attachmentId);
        update.addBindValue(documentId);
        QSqlQuery audit(database);
        audit.prepare(QStringLiteral(
            "INSERT INTO audit_logs(user_id,action,entity_type,entity_id,detail) "
            "VALUES(?,'DOCUMENT_FORM_REPLACE','attachment',?,?)"));
        audit.addBindValue(operatorId);
        audit.addBindValue(attachmentId);
        audit.addBindValue(QStringLiteral("%1 / %2")
                               .arg(document.documentNumber, formTitle(document.kind)));
        if (!update.exec() || update.numRowsAffected() != 1 || !audit.exec()
            || !database.commit()) {
            const QString databaseError = !update.lastError().text().isEmpty()
                ? update.lastError().text()
                : (!audit.lastError().text().isEmpty() ? audit.lastError().text()
                                                       : database.lastError().text());
            database.rollback();
            markDocumentFormFailed(database, formRecordId,
                                   QStringLiteral("替换数据库附件失败：%1").arg(databaseError),
                                   errorMessage);
            return false;
        }
    } else {
        AttachmentService attachments(database, operatorId);
        QString databaseError;
        qlonglong uploadedId = 0;
        if (!attachments.uploadDocumentAttachment(documentId, fileName, mime, data,
                                                  &uploadedId, &databaseError)) {
            markDocumentFormFailed(database, formRecordId,
                                   QStringLiteral("数据库附件：%1").arg(databaseError),
                                   errorMessage);
            return false;
        }
        attachmentId = uploadedId;
        QString recordError;
        if (!storeDocumentFormAttachment(database, formRecordId, attachmentId, &recordError)) {
            markDocumentFormFailed(database, formRecordId, recordError, errorMessage);
            return false;
        }
    }

    QStringList saveErrors;
    QString archivedPath;
    const QString rootPath = archiveRootPath();
    if (rootPath.isEmpty()) {
        saveErrors.append(QStringLiteral("无法获取“我的文档”目录。"));
    } else {
        QString formDirectory;
        const QList<OfficeFormKind> kinds = {
            OfficeFormKind::Inspection,
            OfficeFormKind::RawMaterialInbound,
            OfficeFormKind::ProductionIssue,
            OfficeFormKind::FinishedGoodsInbound,
            OfficeFormKind::SemiFinishedInbound,
            OfficeFormKind::StockOutbound,
            OfficeFormKind::DeliveryConfirmation
        };
        for (const OfficeFormKind kind : kinds) {
            const QString directory = QDir(rootPath).filePath(formTitle(kind));
            if (kind == document.kind) formDirectory = directory;
            if (!QDir().mkpath(directory)) {
                saveErrors.append(QStringLiteral("无法创建表单归档目录：%1")
                                      .arg(QDir::toNativeSeparators(directory)));
            }
        }
        if (formDirectory.isEmpty() || !QDir(formDirectory).exists()) {
            saveErrors.append(QStringLiteral("无法创建表单归档目录：%1")
                                  .arg(QDir::toNativeSeparators(rootPath)));
        } else {
            const QString archiveFileName = safeFilePart(document.documentNumber) + QStringLiteral(".xlsx");
            const QString archivePath = QDir(formDirectory).filePath(archiveFileName);
            QSaveFile archiveFile(archivePath);
            if (!archiveFile.open(QIODevice::WriteOnly)
                || archiveFile.write(data) != data.size()
                || !archiveFile.commit()) {
                saveErrors.append(QStringLiteral("无法保存表单到：%1（%2）")
                                      .arg(QDir::toNativeSeparators(archivePath),
                                           archiveFile.errorString()));
            } else {
                archivedPath = archivePath;
            }
        }
    }

    // 数据库附件和本地归档文件夹都成功，表单才算完成。
    if (archivedPath.isEmpty()) {
        if (saveErrors.isEmpty()) {
            saveErrors.append(QStringLiteral("无法保存表单到“我的文档\\%1”归档文件夹。")
                                  .arg(SystemProfile::archiveDirectoryName()));
        }
        markDocumentFormFailed(database, formRecordId,
                               saveErrors.join(QStringLiteral("\n")), errorMessage);
        return false;
    }
    if (formCompleted) *formCompleted = true;
    QString recordError;
    if (!markDocumentFormCompleted(database, formRecordId, attachmentId, &recordError)) {
        if (formCompleted) *formCompleted = false;
        setError(errorMessage, recordError);
        return false;
    }

    return true;
}

bool OfficeTemplateService::synchronizeDocumentForms(QSqlDatabase database,
                                                     qlonglong operatorId,
                                                     qlonglong documentId,
                                                     QStringList *errors,
                                                     bool openArchivedFiles,
                                                     QStringList *savedPaths)
{
    if (errors) errors->clear();
    if (savedPaths) savedPaths->clear();
    if (!database.isOpen() || operatorId <= 0 || documentId <= 0) {
        if (errors) errors->append(QStringLiteral("数据库、当前用户或业务单据无效。"));
        return false;
    }

    QSqlQuery header(database);
    header.prepare(QStringLiteral(
        "SELECT d.document_no,d.document_type,d.document_date,d.handler_name,d.purpose,d.supplier,"
        "d.notes,COALESCE(s.customer_company,''),COALESCE(s.destination,''),"
        "COALESCE(s.contact_name,''),COALESCE(s.contact_phone,''),COALESCE(s.sales_order_no,''),"
        "COALESCE(s.logistics_company,''),COALESCE(s.tracking_no,''),"
        "COALESCE(s.delivery_date,''),COALESCE(p.batch_no,''),COALESCE(p.product_name,''),"
        "COALESCE(p.product_model,''),COALESCE(d.issue_unit_count,src.issue_unit_count,p.planned_quantity,0),"
        "ds.stage_key,p.id,p.product_material_id,COALESCE(d.issue_unit_count,src.issue_unit_count) "
        "FROM business_documents d LEFT JOIN sales_outbound_details s ON s.document_id=d.id "
        "LEFT JOIN business_documents src ON d.document_type='SCTL' AND src.id=d.source_document_id "
        "LEFT JOIN production_runs p ON p.id=d.production_run_id "
        "LEFT JOIN production_document_stages ds ON ds.document_id=CASE WHEN d.document_type='SCTL' "
        "THEN d.source_document_id ELSE d.id END WHERE d.id=?"));
    header.addBindValue(documentId);
    if (!header.exec() || !header.next()) {
        if (errors) errors->append(QStringLiteral("读取修改后的业务单据失败：%1")
                                       .arg(header.lastError().text()));
        return false;
    }

    QString productName = header.value(16).toString();
    QString productModel = header.value(17).toString();
    double formUnitCount = header.value(18).toDouble();
    QString receiptStageName;
    if (!header.value(19).toString().isEmpty()) {
        ProductionTask task;
        QString error;
        if (!ProductionTask::load(database, header.value(20).toLongLong(), header.value(21).toLongLong(), task, &error)) {
            if (errors) errors->append(error);
            return false;
        }
        if (const auto *stage = task.stage(header.value(19).toString())) {
            if (header.value(1).toString() == QStringLiteral("CPRK"))
                receiptStageName = task.receiptMaterialName(stage->key, {});
            productName = stage->name;
            productModel = stage->model;
            // Older stage forms counted stage units before issue slips stored whole-machine counts.
            if (header.value(22).isNull()) formUnitCount *= stage->perMachine;
        }
    }

    QList<OfficeTemplateLine> materialRows;
    QSqlQuery lines(database);
    lines.prepare(QStringLiteral(
        "SELECT m.code,m.name,m.specification,m.unit,m.unit_usage,i.quantity,i.batch_no,i.notes,"
        "GROUP_CONCAT(DISTINCT sn.serial_no),source.quantity,"
        "COALESCE(o.external_dispatch,0),COALESCE(o.secondary_dispatch,0),"
        "COALESCE(o.loss_marked,0),COALESCE(o.return_to_stock,0),"
        "COALESCE(NULLIF(u.unit_usage,-1),source_usage.unit_usage,-1),MAX(COALESCE(ps.supplier,b.supplier)) "
        "FROM business_document_items i JOIN materials m ON m.id=i.material_id "
        "LEFT JOIN business_document_items source ON source.id=i.source_item_id "
        "LEFT JOIN issue_line_usage source_usage ON source_usage.document_item_id=source.id "
        "LEFT JOIN issue_line_options o ON o.document_item_id=i.id "
        "LEFT JOIN issue_line_usage u ON u.document_item_id=i.id "
        "LEFT JOIN batches b ON b.material_id=i.material_id AND b.batch_no=i.batch_no "
        "LEFT JOIN purchase_item_suppliers ps ON ps.document_item_id=i.id "
        "LEFT JOIN inventory_ledger l ON l.document_item_id=i.id "
        "LEFT JOIN inventory_ledger_serials x ON x.ledger_id=l.id "
        "LEFT JOIN serial_numbers sn ON sn.id=x.serial_id WHERE i.document_id=? "
        "GROUP BY i.id,m.id,source.id,o.document_item_id,u.document_item_id,source_usage.document_item_id "
        "ORDER BY i.line_number,i.id"));
    lines.addBindValue(documentId);
    if (!lines.exec()) {
        if (errors) errors->append(QStringLiteral("读取修改后的业务明细失败：%1")
                                       .arg(lines.lastError().text()));
        return false;
    }
    while (lines.next()) {
        OfficeTemplateLine line;
        line.materialCode = lines.value(0).toString();
        line.materialName = receiptStageName.isEmpty() ? lines.value(1).toString() : receiptStageName;
        line.specification = lines.value(2).toString();
        line.unit = lines.value(3).toString();
        line.unitUsage = lines.value(4).toDouble();
        line.quantity = lines.value(5).toDouble();
        line.batchNo = lines.value(6).toString();
        line.notes = lines.value(7).toString();
        line.supplier = lines.value(15).toString();
        line.serialNumbers = lines.value(8).toString().replace(QLatin1Char(','), QStringLiteral("、"));
        const double specifiedUnitUsage = lines.value(14).toDouble();
        if (specifiedUnitUsage >= 0.0) line.unitUsage = specifiedUnitUsage;
        line.externalQuantity = lines.value(10).toBool() ? line.quantity : 0.0;
        line.reworkQuantity = lines.value(11).toBool() ? line.quantity : 0.0;
        line.lossQuantity = lines.value(12).toBool() ? line.quantity : 0.0;
        line.returnQuantity = lines.value(13).toBool() ? line.quantity : 0.0;
        const QString type = header.value(1).toString().trimmed().toUpper();
        if (type == QStringLiteral("SCTL")) {
            if (lines.value(9).isNull()) {
                if (errors) errors->append(QStringLiteral("退料物料 %1 缺少原领料明细关联，已保留原表单，请先修正来源。")
                                               .arg(line.materialCode));
                return false;
            }
            line.returnQuantity = line.quantity;
            line.quantity = lines.value(9).toDouble();
        }
        if (specifiedUnitUsage < 0.0
            && (type == QStringLiteral("SCLL") || type == QStringLiteral("SCTL"))
            && formUnitCount > 0.0)
            line.unitUsage = line.quantity / formUnitCount;
        materialRows.append(line);
    }
    if (materialRows.isEmpty()) {
        if (errors) errors->append(QStringLiteral("修改后的业务单据没有可同步的明细。"));
        return false;
    }

    QSqlQuery forms(database);
    forms.prepare(QStringLiteral(
        "SELECT form_kind,payload FROM document_forms WHERE document_id=? ORDER BY id"));
    forms.addBindValue(documentId);
    if (!forms.exec()) {
        if (errors) errors->append(QStringLiteral("读取表单记录失败：%1").arg(forms.lastError().text()));
        return false;
    }
    QList<QPair<QString, QString>> records;
    while (forms.next()) records.append({forms.value(0).toString(), forms.value(1).toString()});
    bool allOk = true;
    QStringList desiredKinds;
    const QString documentType = header.value(1).toString().trimmed().toUpper();
    bool recognizedDocumentType = true;
    const auto hasFormKind = [&records](const QString &kind) {
        for (const auto &record : records) {
            if (record.first == kind) return true;
        }
        return false;
    };
    const bool legacyIssue = QStringList{QStringLiteral("WXLY"), QStringLiteral("YPLY"),
                                         QStringLiteral("QTCK")}.contains(documentType)
        && (hasFormKind(formCode(OfficeFormKind::ProductionIssue))
            || header.value(4).toString().contains(QStringLiteral("领料")));
    const bool legacyOutbound = QStringList{QStringLiteral("WXLY"), QStringLiteral("YPLY")}
                                    .contains(documentType)
        && !legacyIssue;
    if (QStringList{QStringLiteral("SCLL"), QStringLiteral("SCTL"),
                    QStringLiteral("SHLL"), QStringLiteral("YFLL"),
                    QStringLiteral("QTLL")}.contains(documentType)
        || legacyIssue) {
        desiredKinds.append(formCode(OfficeFormKind::ProductionIssue));
    } else if (documentType == QStringLiteral("CPRK")
               || documentType == QStringLiteral("SCWG")) {
        OfficeFormKind kind;
        QString receiptError;
        if (!postedReceiptKind(database, documentId, &kind, &receiptError)) {
            if (errors) errors->append(receiptError);
            return false;
        }
        const QString code = formCode(kind);
        const QString previous = formCode(kind == OfficeFormKind::SemiFinishedInbound
            ? OfficeFormKind::FinishedGoodsInbound : OfficeFormKind::SemiFinishedInbound);
        if (!hasFormKind(code)) {
            for (auto &record : records) {
                if (record.first != previous) continue;
                if (!changeReceiptKind(database, documentId, previous, code, record.second, &receiptError)) {
                    if (errors) errors->append(receiptError);
                    return false;
                }
                record.first = code;
            }
        }
        desiredKinds.append(code);
    } else if (QStringList{QStringLiteral("CGRK"), QStringLiteral("TLRK"),
                           QStringLiteral("QTRK"), QStringLiteral("QC")}.contains(documentType)) {
        desiredKinds.append(formCode(OfficeFormKind::RawMaterialInbound));
    } else if (QStringList{QStringLiteral("XSCK"), QStringLiteral("SHCK"),
                           QStringLiteral("YFCK"), QStringLiteral("QTCK")}
                   .contains(documentType)
               || legacyOutbound) {
        desiredKinds.append(formCode(OfficeFormKind::StockOutbound));
        if (documentType == QStringLiteral("XSCK"))
            desiredKinds.append(formCode(OfficeFormKind::DeliveryConfirmation));
    } else if (documentType != QStringLiteral("DB") && documentType != QStringLiteral("PD")
               && documentType != QStringLiteral("CX")) {
        recognizedDocumentType = false;
    }
    // 旧版入库送检仍使用业务单据附件，不能当成不再适用的表单清除。
    QSqlQuery legacyInspection(database);
    legacyInspection.prepare(QStringLiteral(
        "SELECT inspection_no,inspection_date FROM inbound_inspection_details WHERE document_id=? "
        "AND requires_inspection=1 AND inspection_notice_id IS NULL"));
    legacyInspection.addBindValue(documentId);
    if (!legacyInspection.exec()) {
        if (errors) errors->append(QStringLiteral("读取历史送检资料失败：%1").arg(legacyInspection.lastError().text()));
        return false;
    }
    const bool hasLegacyInspection = legacyInspection.next();
    if (hasLegacyInspection) desiredKinds.append(formCode(OfficeFormKind::Inspection));
    if (recognizedDocumentType) {
        for (int index = records.size() - 1; index >= 0; --index) {
            if (desiredKinds.contains(records.at(index).first)) continue;
            QSqlQuery removeAttachment(database);
            removeAttachment.prepare(QStringLiteral(
                "UPDATE attachments SET is_deleted=1,deleted_by=?,deleted_at=? WHERE id IN "
                "(SELECT attachment_id FROM document_forms WHERE document_id=? AND form_kind=?)"));
            removeAttachment.addBindValue(operatorId);
            removeAttachment.addBindValue(QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
            removeAttachment.addBindValue(documentId);
            removeAttachment.addBindValue(records.at(index).first);
            QSqlQuery removeForm(database);
            removeForm.prepare(QStringLiteral(
                "DELETE FROM document_forms WHERE document_id=? AND form_kind=?"));
            removeForm.addBindValue(documentId);
            removeForm.addBindValue(records.at(index).first);
            if (!removeAttachment.exec() || !removeForm.exec()) {
                allOk = false;
                if (errors) errors->append(QStringLiteral("清理不再适用的表单失败：%1")
                                               .arg(records.at(index).first));
            }
            records.removeAt(index);
        }
    }
    for (const QString &kind : std::as_const(desiredKinds)) {
        bool exists = false;
        for (const auto &record : std::as_const(records)) {
            if (record.first == kind) { exists = true; break; }
        }
        if (!exists) records.append({kind, QString()});
    }
    if (records.isEmpty()) return allOk;
    for (const auto &record : std::as_const(records)) {
        OfficeFormKind kind;
        if (!formKindFromCode(record.first, &kind)) {
            allOk = false;
            if (errors) errors->append(QStringLiteral("无法识别表单类型：%1").arg(record.first));
            continue;
        }
        OfficeTemplateDocument document;
        QString parseError;
        if (!documentFromPayload(record.second, &document, &parseError)) {
            document.kind = kind;
        }
        const auto originalFields = document.fields;
        const auto originalLines = document.lines;
        const QString originalFormNumber = document.documentNumber;
        const QDate originalFormDate = document.documentDate;
        document.kind = kind;
        document.documentNumber = header.value(0).toString();
        document.documentDate = QDate::fromString(header.value(2).toString(), Qt::ISODate);
        if (kind == OfficeFormKind::DeliveryConfirmation) {
            const QDate delivery = QDate::fromString(header.value(14).toString(), Qt::ISODate);
            if (delivery.isValid()) document.documentDate = delivery;
        }
        document.fields.insert(QStringLiteral("handler"), header.value(3).toString());
        document.fields.insert(QStringLiteral("purpose"), header.value(4).toString());
        document.fields.insert(QStringLiteral("supplier"), header.value(5).toString());
        document.fields.insert(QStringLiteral("notes"), header.value(6).toString());
        document.fields.insert(QStringLiteral("customerCompany"), header.value(7).toString());
        document.fields.insert(QStringLiteral("destination"), header.value(8).toString());
        document.fields.insert(QStringLiteral("customerContact"), header.value(9).toString());
        document.fields.insert(QStringLiteral("customerPhone"), header.value(10).toString());
        document.fields.insert(QStringLiteral("salesOrderNumber"), header.value(11).toString());
        document.fields.insert(QStringLiteral("logisticsCompany"), header.value(12).toString());
        document.fields.insert(QStringLiteral("trackingNumber"), header.value(13).toString());
        const QString productionBatch = header.value(15).toString();
        if (!productionBatch.trimmed().isEmpty())
            document.fields.insert(QStringLiteral("productionBatch"), productionBatch);
        else
            document.fields.insert(QStringLiteral("productionBatch"),
                                   originalFields.value(QStringLiteral("productionBatch")));
        if (!productName.trimmed().isEmpty())
            document.fields.insert(QStringLiteral("productName"), productName);
        else
            document.fields.insert(QStringLiteral("productName"),
                                   originalFields.value(QStringLiteral("productName")));
        if (!productModel.trimmed().isEmpty())
            document.fields.insert(QStringLiteral("productModel"), productModel);
        else
            document.fields.insert(QStringLiteral("productModel"),
                                   originalFields.value(QStringLiteral("productModel")));
        document.fields.insert(
            QStringLiteral("plannedQuantity"),
            formUnitCount > 0.0
                ? QString::number(formUnitCount, 'g', 12)
                : originalFields.value(QStringLiteral("plannedQuantity")));
        if (kind == OfficeFormKind::ProductionIssue) {
            document.fields.insert(QStringLiteral("issueType"), documentType);
            document.fields.insert(QStringLiteral("hasProductionContext"),
                                   header.value(18).toDouble() > 0.0
                                       && !header.value(15).toString().trimmed().isEmpty()
                                       ? QStringLiteral("1") : QStringLiteral("0"));
        }
        if (kind == OfficeFormKind::ProductionIssue
            && document.fields.value(QStringLiteral("receivingDepartment")).trimmed().isEmpty()) {
            document.fields.insert(QStringLiteral("receivingDepartment"), receivingDepartment(documentType));
        }
        if (kind == OfficeFormKind::Inspection && hasLegacyInspection) {
            // 送检单保留自己的编号、日期和委托信息，不替换成入库单的表头。
            document.fields = originalFields;
            document.documentNumber = legacyInspection.value(0).toString();
            if (document.documentNumber.trimmed().isEmpty()) document.documentNumber = originalFormNumber;
            const QDate inspectionDate = QDate::fromString(legacyInspection.value(1).toString(), Qt::ISODate);
            if (inspectionDate.isValid()) document.documentDate = inspectionDate;
            else if (originalFormDate.isValid()) document.documentDate = originalFormDate;
            if (!document.fields.contains(QStringLiteral("entrustedBy")))
                document.fields.insert(QStringLiteral("entrustedBy"), header.value(3).toString());
            if (!document.fields.contains(QStringLiteral("supplier")))
                document.fields.insert(QStringLiteral("supplier"), header.value(5).toString());
            if (!document.fields.contains(QStringLiteral("notificationDepartment")))
                document.fields.insert(QStringLiteral("notificationDepartment"), QStringLiteral("检验部"));
            if (!document.fields.contains(QStringLiteral("arrivalDate")))
                document.fields.insert(QStringLiteral("arrivalDate"), document.documentDate.toString(Qt::ISODate));
        }
        document.lines = materialRows;
        for (OfficeTemplateLine &line : document.lines) {
            if (kind == OfficeFormKind::RawMaterialInbound) {
                const QString supplier = document.fields.value(QStringLiteral("supplier"));
                // Keep the recorded per-line supplier when unrelated document fields change.
                // Changing the header supplier deliberately replaces that default for all lines.
                QString recordedSupplier;
                if (supplier == originalFields.value(QStringLiteral("supplier"))) {
                    for (const OfficeTemplateLine &original : originalLines) {
                        if (original.materialCode == line.materialCode
                            && original.batchNo == line.batchNo) {
                            recordedSupplier = original.supplier;
                            break;
                        }
                    }
                }
                if (!recordedSupplier.trimmed().isEmpty()) line.supplier = recordedSupplier;
                else if (!supplier.trimmed().isEmpty()) line.supplier = supplier;
            }
            if (kind == OfficeFormKind::DeliveryConfirmation)
                line.orderNumber = header.value(11).toString();
            if (kind == OfficeFormKind::Inspection) {
                line.orderNumber = document.fields.value(QStringLiteral("purchaseOrderNumber"));
                line.supplier = document.fields.value(QStringLiteral("supplier"));
            }
        }
        QString syncError;
        if (!attachToDocument(document, database, operatorId, documentId, &syncError,
                              openArchivedFiles)) {
            allOk = false;
            if (errors) errors->append(QStringLiteral("%1：%2")
                                           .arg(formTitle(kind), syncError));
            continue;
        }
        if (savedPaths) {
            savedPaths->append(QDir::toNativeSeparators(archiveFilePath(document)));
        }
    }
    return allOk;
}
