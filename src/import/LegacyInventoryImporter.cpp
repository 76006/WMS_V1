#include "services/ProcessBom.h"
#include "services/OpeningInventoryHistory.h"
#include "import/LegacyInventoryImporter.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMap>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QDateTime>
#include <QXmlStreamReader>

#include <cmath>
#include <utility>

namespace {
using SheetCells = QMap<int, QMap<int, QString>>;

struct WorkbookSheet
{
    QString name;
    SheetCells cells;
    QMap<int, int> rowLevels;
};

void setImportError(QString *target, const QString &message)
{
    if (target) *target = message;
}

QString databaseText(const QString &value)
{
    const QString trimmed = value.trimmed();
    return trimmed.isNull() ? QString::fromLatin1("", 0) : trimmed;
}

int columnNumber(const QString &cellReference)
{
    int value = 0;
    for (const QChar character : cellReference) {
        if (!character.isLetter()) break;
        value = value * 26 + character.toUpper().unicode() - QLatin1Char('A').unicode() + 1;
    }
    return value;
}

int rowNumber(const QString &cellReference)
{
    static const QRegularExpression expression(QStringLiteral("(\\d+)$"));
    const QRegularExpressionMatch match = expression.match(cellReference);
    return match.hasMatch() ? match.captured(1).toInt() : 0;
}

QString attributeValue(const QXmlStreamAttributes &attributes, const QString &name)
{
    for (const QXmlStreamAttribute &attribute : attributes) {
        if (attribute.name() == name || attribute.qualifiedName() == name) {
            return attribute.value().toString();
        }
    }
    return {};
}

bool loadSharedStrings(const QString &path, QStringList *values, QString *errorMessage)
{
    QFile file(path);
    if (!file.exists()) return true;
    if (!file.open(QIODevice::ReadOnly)) {
        setImportError(errorMessage, QStringLiteral("无法读取Excel共享文本。"));
        return false;
    }
    QXmlStreamReader xml(&file);
    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement() || xml.name() != QStringLiteral("si")) continue;
        QString text;
        while (!(xml.isEndElement() && xml.name() == QStringLiteral("si")) && !xml.atEnd()) {
            xml.readNext();
            if (xml.isStartElement() && xml.name() == QStringLiteral("t")) {
                text += xml.readElementText();
            }
        }
        values->append(text);
    }
    if (xml.hasError()) {
        setImportError(errorMessage, QStringLiteral("Excel共享文本格式错误：%1").arg(xml.errorString()));
        return false;
    }
    return true;
}

bool loadSheet(const QString &path, const QStringList &sharedStrings,
               SheetCells *cells, QMap<int, int> *rowLevels,
               QString *errorMessage)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        setImportError(errorMessage, QStringLiteral("无法读取Excel工作表：%1").arg(path));
        return false;
    }
    QXmlStreamReader xml(&file);
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement() && xml.name() == QStringLiteral("row")) {
            const int row = attributeValue(xml.attributes(), QStringLiteral("r")).toInt();
            const int level = attributeValue(xml.attributes(), QStringLiteral("outlineLevel")).toInt();
            if (row > 0 && rowLevels) rowLevels->insert(row, level);
            continue;
        }
        if (!xml.isStartElement() || xml.name() != QStringLiteral("c")) continue;
        const QString reference = attributeValue(xml.attributes(), QStringLiteral("r"));
        const QString type = attributeValue(xml.attributes(), QStringLiteral("t"));
        QString rawValue;
        QString inlineValue;
        while (!(xml.isEndElement() && xml.name() == QStringLiteral("c")) && !xml.atEnd()) {
            xml.readNext();
            if (xml.isStartElement() && xml.name() == QStringLiteral("v")) {
                rawValue = xml.readElementText();
            } else if (xml.isStartElement() && xml.name() == QStringLiteral("t")) {
                inlineValue += xml.readElementText();
            }
        }
        QString value = rawValue;
        if (type == QStringLiteral("s")) {
            bool ok = false;
            const int index = rawValue.toInt(&ok);
            value = ok && index >= 0 && index < sharedStrings.size()
                ? sharedStrings.at(index) : QString();
        } else if (type == QStringLiteral("inlineStr")) {
            value = inlineValue;
        }
        const int row = rowNumber(reference);
        const int column = columnNumber(reference);
        if (row > 0 && column > 0) (*cells)[row][column] = value.trimmed();
    }
    if (xml.hasError()) {
        setImportError(errorMessage, QStringLiteral("Excel工作表格式错误：%1").arg(xml.errorString()));
        return false;
    }
    return true;
}

QString powerShellLiteral(QString value)
{
    value.replace(QLatin1Char('\''), QStringLiteral("''"));
    return QLatin1Char('\'') + value + QLatin1Char('\'');
}

bool extractArchive(const QString &filePath, const QString &destination,
                    QString *errorMessage)
{
    const QString readableArchive = QDir(destination).filePath(QStringLiteral("__source.xlsx"));
    if (!QFile::copy(filePath, readableArchive)) {
        setImportError(errorMessage, QStringLiteral("无法读取Office文件，请检查文件是否存在或有读取权限。"));
        return false;
    }
    QProcess unzip;
    const QString script = QStringLiteral(
        "Add-Type -AssemblyName System.IO.Compression.FileSystem; "
        "[IO.Compression.ZipFile]::ExtractToDirectory(%1,%2)")
                               .arg(powerShellLiteral(readableArchive),
                                    powerShellLiteral(destination));
    unzip.start(QStringLiteral("powershell.exe"),
                {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                 QStringLiteral("-Command"), script});
    if (!unzip.waitForFinished(30000) || unzip.exitCode() != 0) {
        setImportError(errorMessage, QStringLiteral("无法解压Office文件：%1")
                                       .arg(QString::fromLocal8Bit(unzip.readAllStandardError())));
        return false;
    }
    return true;
}

bool loadWorkbook(const QString &filePath, QList<WorkbookSheet> *sheets,
                  QString *errorMessage)
{
    if (!sheets) {
        setImportError(errorMessage, QStringLiteral("工作表容器无效。"));
        return false;
    }
    sheets->clear();
    const QFileInfo info(filePath);
    if (!info.isFile() || info.suffix().compare(QStringLiteral("xlsx"), Qt::CaseInsensitive) != 0) {
        setImportError(errorMessage, QStringLiteral("请选择有效的 .xlsx 文件。"));
        return false;
    }
    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        setImportError(errorMessage, QStringLiteral("无法创建Excel解析临时目录。"));
        return false;
    }
    if (!extractArchive(info.absoluteFilePath(), temporary.path(), errorMessage)) return false;

    QStringList sharedStrings;
    if (!loadSharedStrings(temporary.filePath(QStringLiteral("xl/sharedStrings.xml")),
                           &sharedStrings, errorMessage)) return false;

    QMap<QString, QString> relationshipTargets;
    QFile relationships(temporary.filePath(QStringLiteral("xl/_rels/workbook.xml.rels")));
    if (!relationships.open(QIODevice::ReadOnly)) {
        setImportError(errorMessage, QStringLiteral("Excel缺少工作簿关系定义。"));
        return false;
    }
    QXmlStreamReader relXml(&relationships);
    while (!relXml.atEnd()) {
        relXml.readNext();
        if (relXml.isStartElement() && relXml.name() == QStringLiteral("Relationship")) {
            relationshipTargets.insert(attributeValue(relXml.attributes(), QStringLiteral("Id")),
                                       attributeValue(relXml.attributes(), QStringLiteral("Target")));
        }
    }
    if (relXml.hasError()) {
        setImportError(errorMessage, QStringLiteral("Excel工作簿关系格式错误。"));
        return false;
    }

    QList<QPair<QString, QString>> sheetFiles;
    QFile workbook(temporary.filePath(QStringLiteral("xl/workbook.xml")));
    if (!workbook.open(QIODevice::ReadOnly)) {
        setImportError(errorMessage, QStringLiteral("Excel缺少工作簿定义。"));
        return false;
    }
    QXmlStreamReader workbookXml(&workbook);
    while (!workbookXml.atEnd()) {
        workbookXml.readNext();
        if (!workbookXml.isStartElement() || workbookXml.name() != QStringLiteral("sheet")) continue;
        const QString sheetName = attributeValue(workbookXml.attributes(), QStringLiteral("name"));
        const QString relationId = attributeValue(workbookXml.attributes(), QStringLiteral("r:id"));
        QString target = relationshipTargets.value(relationId).replace(QLatin1Char('\\'), QLatin1Char('/'));
        if (target.startsWith(QLatin1Char('/'))) target.remove(0, 1);
        else if (!target.startsWith(QStringLiteral("xl/"))) target.prepend(QStringLiteral("xl/"));
        sheetFiles.append({sheetName, temporary.filePath(target)});
    }
    if (workbookXml.hasError() || sheetFiles.isEmpty()) {
        setImportError(errorMessage, QStringLiteral("Excel工作簿中没有可读取的工作表。"));
        return false;
    }
    for (const auto &sheetFile : std::as_const(sheetFiles)) {
        WorkbookSheet sheet;
        sheet.name = sheetFile.first;
        if (!loadSheet(sheetFile.second, sharedStrings, &sheet.cells,
                       &sheet.rowLevels, errorMessage)) return false;
        sheets->append(sheet);
    }
    return true;
}

QString cell(const SheetCells &cells, int row, int column)
{
    return cells.value(row).value(column).trimmed();
}

LegacyImportRow makeRow(const QString &sheet, int row, const QString &code,
                        const QString &name, const QString &specification,
                        const QString &category, const QString &batch,
                        const QString &rawQuantity)
{
    LegacyImportRow result;
    result.sourceSheet = sheet;
    result.sourceRow = row;
    result.materialCode = code.trimmed().toUpper();
    result.materialName = name.trimmed();
    result.specification = specification.trimmed();
    result.categoryCode = category;
    result.batchNo = batch.trimmed();
    result.rawQuantity = rawQuantity.trimmed();

    if (result.materialCode.isEmpty() || result.materialCode == QStringLiteral("/")) {
        result.status = LegacyImportStatus::Error;
        result.message = QStringLiteral("缺少有效物料编码，不能导入");
        return result;
    }
    if (result.materialName.isEmpty()) {
        result.status = LegacyImportStatus::Error;
        result.message = QStringLiteral("缺少物料名称，不能导入");
        return result;
    }
    if (result.rawQuantity.isEmpty() || result.rawQuantity == QStringLiteral("/")) {
        // 数量缺失的历史物料仍要保留档案，只是不产生库存。
        result.status = LegacyImportStatus::Warning;
        result.quantity = 0.0;
        result.message = QStringLiteral("库存数量为空或为斜杠，已按0处理，只导入物料档案（不含库存）");
        return result;
    }
    bool ok = false;
    result.quantity = result.rawQuantity.toDouble(&ok);
    result.quantityProvided = ok && std::isfinite(result.quantity) && result.quantity >= 0;
    if (!ok || !std::isfinite(result.quantity)) {
        result.status = LegacyImportStatus::Error;
        result.message = QStringLiteral("库存数量不是有效数字");
    } else if (result.quantity < 0.0) {
        // 历史欠料不能形成负库存，统一归零后只保留物料档案。
        result.status = LegacyImportStatus::Warning;
        result.quantity = 0.0;
        result.message = QStringLiteral("库存数量为负数，已归零处理，只导入物料档案（不含库存）");
    } else if (result.quantity == 0.0) {
        result.status = LegacyImportStatus::Ready;
        result.message = QStringLiteral("零库存，只导入物料档案（不含库存）");
    } else {
        result.status = LegacyImportStatus::Ready;
        result.message = QStringLiteral("可导入");
    }
    return result;
}

void parseStandardSheet(const QString &name, const SheetCells &cells,
                        int quantityColumn, const QString &category,
                        QList<LegacyImportRow> *rows)
{
    if (cells.isEmpty()) return;
    const int lastRow = cells.lastKey();
    for (int row = 3; row <= lastRow; ++row) {
        const QString code = cell(cells, row, 2);
        const QString materialName = cell(cells, row, 3);
        const QString quantity = cell(cells, row, quantityColumn);
        if (code.isEmpty() && materialName.isEmpty() && quantity.isEmpty()) continue;
        rows->append(makeRow(name, row, code, materialName, cell(cells, row, 4),
                             category, QString(), quantity));
    }
}

void parseInitialTemplate(const QString &name, const SheetCells &cells,
                          QList<LegacyImportRow> *rows)
{
    const int lastRow = cells.isEmpty() ? 0 : cells.lastKey();
    for (int row = 2; row <= lastRow; ++row) {
        if (cell(cells, row, 1).isEmpty() && cell(cells, row, 2).isEmpty()) continue;
        LegacyImportRow item = makeRow(name, row, cell(cells, row, 1), cell(cells, row, 2),
                                       cell(cells, row, 3),
                                       cell(cells, row, 4).isEmpty() ? QStringLiteral("RAW")
                                                                    : cell(cells, row, 4),
                                       cell(cells, row, 6), cell(cells, row, 7));
        if (!cell(cells, row, 5).isEmpty()) item.unit = cell(cells, row, 5);
        rows->append(item);
    }
}

void parseFinishedSheet(const QString &name, const SheetCells &cells,
                        QList<LegacyImportRow> *rows)
{
    QMap<QString, QList<LegacyImportRow>> latestGroups;
    QString group = QStringLiteral("头端");
    QString previousCode;
    QString previousName;
    QString previousSpec;
    bool inBlock = false;
    const int lastRow = cells.isEmpty() ? 0 : cells.lastKey();
    for (int row = 1; row <= lastRow; ++row) {
        const QString title = cell(cells, row, 1);
        if (title.contains(QStringLiteral("头端"))) group = QStringLiteral("头端");
        else if (title.contains(QStringLiteral("主机"))) group = QStringLiteral("主机");
        else if (title.contains(QStringLiteral("耗材"))) group = QStringLiteral("耗材");

        if (cell(cells, row, 2).contains(QStringLiteral("物料编码"))) {
            latestGroups[group].clear();
            previousCode.clear();
            previousName.clear();
            previousSpec.clear();
            inBlock = true;
            continue;
        }
        if (!inBlock) continue;
        QString code = cell(cells, row, 2);
        QString materialName = cell(cells, row, 3);
        QString specification = cell(cells, row, 4);
        const QString batch = cell(cells, row, 5);
        const QString quantity = cell(cells, row, 6);
        if (batch.contains(QStringLiteral("库存合计"))
            || materialName.contains(QStringLiteral("库存合计"))) continue;
        if (!code.isEmpty() && code != QStringLiteral("/")) {
            previousCode = code;
            previousName = materialName;
            previousSpec = specification;
        } else if (code.isEmpty() && (!batch.isEmpty() || !quantity.isEmpty())) {
            code = previousCode;
            materialName = previousName;
            specification = previousSpec;
        }
        if (code.isEmpty() && materialName.isEmpty() && batch.isEmpty() && quantity.isEmpty()) continue;
        const QString category = group == QStringLiteral("耗材")
            ? QStringLiteral("CONSUMABLE") : QStringLiteral("FINISHED");
        latestGroups[group].append(makeRow(name, row, code, materialName, specification,
                                            category, batch, quantity));
    }
    for (const QString &key : {QStringLiteral("头端"), QStringLiteral("主机"),
                               QStringLiteral("耗材")}) {
        rows->append(latestGroups.value(key));
    }
}

// 可入账的记录：状态为可导入或警告，且物料编码、名称有效（错误和跳过一律不参与）。
bool isImportableLegacyRow(const LegacyImportRow &row)
{
    if (row.status != LegacyImportStatus::Ready && row.status != LegacyImportStatus::Warning) {
        return false;
    }
    const QString code = row.materialCode.trimmed();
    return !code.isEmpty() && code != QStringLiteral("/")
        && !row.materialName.trimmed().isEmpty();
}

void aggregateImportableRows(QList<LegacyImportRow> *rows)
{
    struct AggregateGroup
    {
        int position = 0;
        QStringList warnings;
    };
    QMap<QString, AggregateGroup> groups;
    QList<LegacyImportRow> result;
    for (const LegacyImportRow &row : std::as_const(*rows)) {
        if (!isImportableLegacyRow(row)) {
            result.append(row);
            continue;
        }
        // 同一物料同一批次只保留一条记录，避免服务层出现重复明细。
        const QString key = row.materialCode.toUpper() + QLatin1Char('|') + row.batchNo.toUpper();
        auto group = groups.find(key);
        if (group == groups.end()) {
            result.append(row);
            AggregateGroup created;
            created.position = static_cast<int>(result.size()) - 1;
            if (row.status == LegacyImportStatus::Warning && !row.message.trimmed().isEmpty()) {
                created.warnings.append(row.message.trimmed());
            }
            groups.insert(key, created);
            continue;
        }
        LegacyImportRow &existing = result[group->position];
        existing.quantity += row.quantity;
        existing.quantityProvided |= row.quantityProvided;
        existing.rawQuantity = QString::number(existing.quantity, 'g', 15);
        // 合并的来源中只要有一个是警告，合并结果就保持警告状态并保留原因。
        if (row.status == LegacyImportStatus::Warning) {
            existing.status = LegacyImportStatus::Warning;
            const QString message = row.message.trimmed();
            if (!message.isEmpty() && !group->warnings.contains(message)) {
                group->warnings.append(message);
            }
        }
        existing.message = QStringLiteral("同物料同批次已合并");
        if (!group->warnings.isEmpty()) {
            existing.message += QStringLiteral("；") + group->warnings.join(QStringLiteral("；"));
        }
    }
    *rows = result;
}

void appendMaterialMessage(MaterialImportRow *row, MaterialImportStatus status,
                           const QString &message)
{
    if (!row) return;
    if (row->message == QStringLiteral("可导入")) row->message.clear();
    if (status == MaterialImportStatus::Error) {
        row->status = status;
    } else if (status == MaterialImportStatus::Skipped
               && row->status != MaterialImportStatus::Error) {
        row->status = status;
    } else if (status == MaterialImportStatus::Warning
               && row->status == MaterialImportStatus::Ready) {
        row->status = status;
    }
    if (!row->message.isEmpty()) row->message += QStringLiteral("；");
    row->message += message;
}

bool parseBoolean(const QString &raw, bool *value)
{
    const QString normalized = raw.trimmed().toUpper();
    if (normalized.isEmpty() || normalized == QStringLiteral("否") || normalized == QStringLiteral("0")
        || normalized == QStringLiteral("N") || normalized == QStringLiteral("NO")
        || normalized == QStringLiteral("FALSE") || normalized == QStringLiteral("OFF")
        || normalized == QStringLiteral("关闭") || normalized == QStringLiteral("停用")
        || normalized == QStringLiteral("禁用")) {
        if (value) *value = false;
        return true;
    }
    if (normalized == QStringLiteral("是") || normalized == QStringLiteral("1")
        || normalized == QStringLiteral("Y") || normalized == QStringLiteral("YES")
        || normalized == QStringLiteral("TRUE") || normalized == QStringLiteral("ON")
        || normalized == QStringLiteral("开启") || normalized == QStringLiteral("启用")) {
        if (value) *value = true;
        return true;
    }
    return false;
}
}

bool LegacyInventoryImporter::parseFile(const QString &filePath,
                                        QList<LegacyImportRow> *rows,
                                        QString *errorMessage)
{
    if (!rows) {
        setImportError(errorMessage, QStringLiteral("导入结果容器无效。"));
        return false;
    }
    rows->clear();
    QList<WorkbookSheet> sheets;
    if (!loadWorkbook(filePath, &sheets, errorMessage)) return false;
    for (const WorkbookSheet &sheet : std::as_const(sheets)) {
        if (sheet.name == QStringLiteral("主机原材料库存")) {
            parseStandardSheet(sheet.name, sheet.cells, 7, QStringLiteral("RAW"), rows);
        } else if (sheet.name == QStringLiteral("主机耗材库存")) {
            parseStandardSheet(sheet.name, sheet.cells, 6, QStringLiteral("CONSUMABLE"), rows);
        } else if (sheet.name == QStringLiteral("头端原材料库存")) {
            parseStandardSheet(sheet.name, sheet.cells, 6, QStringLiteral("RAW"), rows);
        } else if (sheet.name == QStringLiteral("核心件")) {
            parseStandardSheet(sheet.name, sheet.cells, 7, QStringLiteral("SEMI"), rows);
        } else if (sheet.name == QStringLiteral("成品")) {
            parseFinishedSheet(sheet.name, sheet.cells, rows);
        } else if (sheet.name == QStringLiteral("期初库存")) {
            parseInitialTemplate(sheet.name, sheet.cells, rows);
        } else if (sheet.name == QStringLiteral("Sheet1")) {
            // 外借/异地记录没有标准物料编码，不属于物料档案，直接跳过。
            LegacyImportRow skipped;
            skipped.status = LegacyImportStatus::Skipped;
            skipped.sourceSheet = sheet.name;
            skipped.message = QStringLiteral("此表为外借/异地记录且没有标准物料编码，未纳入期初库存");
            rows->append(skipped);
        }
    }
    aggregateImportableRows(rows);
    return true;
}

QString LegacyInventoryImporter::statusText(LegacyImportStatus status)
{
    switch (status) {
    case LegacyImportStatus::Ready: return QStringLiteral("可导入");
    case LegacyImportStatus::Warning: return QStringLiteral("警告");
    case LegacyImportStatus::Error: return QStringLiteral("错误");
    case LegacyImportStatus::Skipped: return QStringLiteral("跳过");
    }
    return {};
}

bool MaterialExcelImporter::parseFile(const QString &filePath,
                                      QList<MaterialImportRow> *rows,
                                      QString *errorMessage)
{
    if (!rows) {
        setImportError(errorMessage, QStringLiteral("物料导入结果容器无效。"));
        return false;
    }
    rows->clear();
    QList<WorkbookSheet> sheets;
    if (!loadWorkbook(filePath, &sheets, errorMessage)) return false;
    const WorkbookSheet *materialSheet = nullptr;
    for (const WorkbookSheet &sheet : std::as_const(sheets)) {
        if (sheet.name == QStringLiteral("物料导入")) {
            materialSheet = &sheet;
            break;
        }
    }
    if (!materialSheet) {
        for (const WorkbookSheet &sheet : std::as_const(sheets)) {
            const QMap<int, QString> headerCells = sheet.cells.value(1);
            if (headerCells.values().contains(QStringLiteral("物料编码"))
                && headerCells.values().contains(QStringLiteral("物料名称"))) {
                materialSheet = &sheet;
                break;
            }
        }
    }
    if (!materialSheet) {
        setImportError(errorMessage, QStringLiteral("Excel中找不到包含“物料编码、物料名称”的物料表。"));
        return false;
    }

    QMap<QString, int> headers;
    const QMap<int, QString> headerCells = materialSheet->cells.value(1);
    for (auto iterator = headerCells.cbegin(); iterator != headerCells.cend(); ++iterator) {
        const QString name = iterator.value().trimmed();
        if (!name.isEmpty()) headers.insert(name, iterator.key());
    }
    auto columnFor = [&headers](const QStringList &names) {
        for (const QString &name : names) {
            if (headers.contains(name)) return headers.value(name);
        }
        return 0;
    };
    const int codeColumn = columnFor({QStringLiteral("物料编码")});
    const int nameColumn = columnFor({QStringLiteral("物料名称")});
    const int specificationColumn = columnFor({QStringLiteral("规格"), QStringLiteral("规格型号")});
    const int categoryColumn = columnFor({QStringLiteral("物料类别"), QStringLiteral("分类编码"),
                                          QStringLiteral("分类")});
    const int processingColumn = columnFor({QStringLiteral("加工方式")});
    const int unitColumn = columnFor({QStringLiteral("单位")});
    const int usageColumn = columnFor({QStringLiteral("单台用量")});
    const int archiveUsageColumn = columnFor({QStringLiteral("档案单台用量")});
    const int currentStockColumn = columnFor({QStringLiteral("现有库存"), QStringLiteral("库存数量")});
    const int minimumColumn = columnFor({QStringLiteral("最低库存")});
    const int warehouseColumn = columnFor({QStringLiteral("默认仓库编码"), QStringLiteral("默认仓库")});
    const int locationColumn = columnFor({QStringLiteral("默认库位编码"), QStringLiteral("默认库位")});
    const int inventoryBatchColumn = columnFor({QStringLiteral("库存批次"), QStringLiteral("批次号")});
    const int requireBatchColumn = columnFor({QStringLiteral("批次管理")});
    const int requireSerialColumn = columnFor({QStringLiteral("SN管理")});
    const int inventorySerialColumn = columnFor({QStringLiteral("库存SN"), QStringLiteral("SN列表")});
    const int statusColumn = columnFor({QStringLiteral("物料状态"), QStringLiteral("状态")});
    const int brandColumn = columnFor({QStringLiteral("品牌")});
    const int notesColumn = columnFor({QStringLiteral("备注")});
    const QStringList missing = {
        codeColumn > 0 ? QString() : QStringLiteral("物料编码"),
        nameColumn > 0 ? QString() : QStringLiteral("物料名称"),
        categoryColumn > 0 ? QString() : QStringLiteral("物料类别/分类编码"),
        unitColumn > 0 ? QString() : QStringLiteral("单位")};
    QStringList missingHeaders;
    for (const QString &name : missing) if (!name.isEmpty()) missingHeaders.append(name);
    if (!missingHeaders.isEmpty()) {
        setImportError(errorMessage, QStringLiteral("物料表缺少必需列：%1。")
                                       .arg(missingHeaders.join(QStringLiteral("、"))));
        return false;
    }

    auto valueAt = [materialSheet](int sourceRow, int column) {
        return column > 0 ? cell(materialSheet->cells, sourceRow, column) : QString();
    };

    QMap<QString, int> codeRows;
    const int lastRow = materialSheet->cells.isEmpty() ? 0 : materialSheet->cells.lastKey();
    for (int sourceRow = 2; sourceRow <= lastRow; ++sourceRow) {
        bool hasValue = false;
        for (int column = 1; column <= headerCells.lastKey(); ++column) {
            if (!cell(materialSheet->cells, sourceRow, column).isEmpty()) {
                hasValue = true;
                break;
            }
        }
        if (!hasValue) continue;
        MaterialImportRow row;
        row.sourceRow = sourceRow;
        row.materialCode = valueAt(sourceRow, codeColumn).toUpper();
        row.materialName = valueAt(sourceRow, nameColumn);
        row.specification = valueAt(sourceRow, specificationColumn);
        row.specificationProvided = specificationColumn > 0;
        row.brandProvided = brandColumn > 0;
        row.minimumStockProvided = minimumColumn > 0;
        row.warehouseProvided = warehouseColumn > 0;
        row.locationProvided = locationColumn > 0;
        row.notesProvided = notesColumn > 0;
        row.categoryCode = valueAt(sourceRow, categoryColumn).toUpper();
        row.processingMethod = valueAt(sourceRow, processingColumn);
        row.processingMethodProvided = processingColumn > 0;
        row.unit = valueAt(sourceRow, unitColumn);
        // 导出表中有工艺用量的行另存档案原值，回导时不用成品配方覆盖物料档案。
        const QString archiveUsage = valueAt(sourceRow, archiveUsageColumn);
        row.unitUsageProvided = usageColumn > 0 || !archiveUsage.isEmpty();
        row.defaultWarehouseCode = valueAt(sourceRow, warehouseColumn).toUpper();
        row.defaultLocationCode = valueAt(sourceRow, locationColumn).toUpper();
        row.inventoryBatch = valueAt(sourceRow, inventoryBatchColumn).toUpper();
        row.brand = valueAt(sourceRow, brandColumn);
        row.notes = valueAt(sourceRow, notesColumn);
        if (row.materialCode.isEmpty()) appendMaterialMessage(&row, MaterialImportStatus::Error,
                                                               QStringLiteral("缺少物料编码"));
        if (row.materialName.isEmpty()) appendMaterialMessage(&row, MaterialImportStatus::Error,
                                                               QStringLiteral("缺少物料名称"));
        if (row.categoryCode.isEmpty()) appendMaterialMessage(&row, MaterialImportStatus::Error,
                                                               QStringLiteral("缺少分类编码"));
        if (row.unit.isEmpty()) appendMaterialMessage(&row, MaterialImportStatus::Error,
                                                       QStringLiteral("缺少单位"));
        const QString minimumText = valueAt(sourceRow, minimumColumn);
        if (!minimumText.isEmpty()) {
            bool ok = false;
            row.minimumStock = minimumText.toDouble(&ok);
            if (!ok || row.minimumStock < 0.0)
                appendMaterialMessage(&row, MaterialImportStatus::Error,
                                      QStringLiteral("最低库存必须是大于等于0的数字"));
        }
        const QString usageText = archiveUsage.isEmpty() ? valueAt(sourceRow, usageColumn) : archiveUsage;
        if (!usageText.isEmpty()) {
            bool ok = false;
            row.unitUsage = usageText.toDouble(&ok);
            if (!ok || row.unitUsage < 0.0)
                appendMaterialMessage(&row, MaterialImportStatus::Error,
                                      QStringLiteral("单台用量必须是大于等于0的数字"));
        }
        const QString currentStockText = valueAt(sourceRow, currentStockColumn);
        row.currentStockProvided = currentStockColumn > 0 && !currentStockText.isEmpty();
        if (row.currentStockProvided) {
            bool ok = false;
            row.currentStock = currentStockText.toDouble(&ok);
            if (!ok || row.currentStock < 0.0)
                appendMaterialMessage(&row, MaterialImportStatus::Error,
                                      QStringLiteral("现有库存必须是大于等于0的数字"));
        }
        row.requireBatchProvided = requireBatchColumn > 0;
        if (row.requireBatchProvided
            && !parseBoolean(valueAt(sourceRow, requireBatchColumn), &row.requireBatch))
            appendMaterialMessage(&row, MaterialImportStatus::Error,
                                  QStringLiteral("批次管理只能填写是/否或启用/停用"));
        row.requireSerialProvided = requireSerialColumn > 0;
        if (row.requireSerialProvided
            && !parseBoolean(valueAt(sourceRow, requireSerialColumn), &row.requireSerial))
            appendMaterialMessage(&row, MaterialImportStatus::Error,
                                  QStringLiteral("SN管理只能填写是/否或启用/停用"));
        if (row.defaultWarehouseCode.isEmpty() && !row.defaultLocationCode.isEmpty())
            appendMaterialMessage(&row, MaterialImportStatus::Error,
                                  QStringLiteral("填写默认库位时必须同时填写默认仓库"));

        const QString status = valueAt(sourceRow, statusColumn).trimmed().toUpper();
        row.isActiveProvided = statusColumn > 0;
        if (status.isEmpty() || status == QStringLiteral("正常") || status == QStringLiteral("启用")
            || status == QStringLiteral("1") || status == QStringLiteral("YES")) {
            row.isActive = true;
        } else if (status == QStringLiteral("停用") || status == QStringLiteral("禁用")
                   || status == QStringLiteral("0") || status == QStringLiteral("NO")) {
            row.isActive = false;
        } else {
            appendMaterialMessage(&row, MaterialImportStatus::Error,
                                  QStringLiteral("物料状态只能填写正常或停用"));
        }
        if (inventorySerialColumn > 0) {
            const QStringList serialValues = valueAt(sourceRow, inventorySerialColumn).split(
                QRegularExpression(QStringLiteral("[,，;；\\s]+")), Qt::SkipEmptyParts);
            QSet<QString> unique;
            for (const QString &serial : serialValues) unique.insert(serial.trimmed().toUpper());
            row.inventorySerialNumbers = unique.values();
            row.inventorySerialNumbers.sort();
        }

        if (!row.materialCode.isEmpty() && codeRows.contains(row.materialCode)) {
            MaterialImportRow &first = (*rows)[codeRows.value(row.materialCode)];
            const bool identical = first.materialName == row.materialName
                && first.specification == row.specification
                && first.categoryCode == row.categoryCode
                && first.processingMethod == row.processingMethod
                && first.unit == row.unit
                && qAbs(first.unitUsage - row.unitUsage) < 0.0000001
                && qAbs(first.currentStock - row.currentStock) < 0.0000001
                && first.currentStockProvided == row.currentStockProvided
                && first.defaultWarehouseCode == row.defaultWarehouseCode
                && first.defaultLocationCode == row.defaultLocationCode
                && first.requireBatch == row.requireBatch
                && first.requireBatchProvided == row.requireBatchProvided
                && first.requireSerial == row.requireSerial
                && first.requireSerialProvided == row.requireSerialProvided
                && first.inventoryBatch == row.inventoryBatch
                && first.inventorySerialNumbers == row.inventorySerialNumbers
                && first.isActive == row.isActive
                && first.brand == row.brand && first.notes == row.notes;
            if (identical && row.status != MaterialImportStatus::Error
                && first.status != MaterialImportStatus::Error) {
                appendMaterialMessage(&row, MaterialImportStatus::Skipped,
                                      QStringLiteral("与第%1行完全重复，已自动跳过")
                                          .arg(first.sourceRow));
            } else {
                appendMaterialMessage(&row, MaterialImportStatus::Error,
                                      QStringLiteral("同一物料编码存在不同资料"));
                appendMaterialMessage(&first, MaterialImportStatus::Error,
                                      QStringLiteral("同一物料编码存在不同资料"));
            }
        } else if (!row.materialCode.isEmpty()) {
            codeRows.insert(row.materialCode, rows->size());
        }
        if (row.message.isEmpty()) row.message = QStringLiteral("可导入");
        rows->append(row);
    }
    if (rows->isEmpty()) {
        setImportError(errorMessage, QStringLiteral("物料导入表中没有数据。"));
        return false;
    }
    return true;
}

void MaterialExcelImporter::validateReferences(QSqlDatabase database,
                                               QList<MaterialImportRow> *rows)
{
    if (!database.isOpen() || !rows) return;
    for (MaterialImportRow &row : *rows) {
        if (row.status == MaterialImportStatus::Error
            || row.status == MaterialImportStatus::Skipped) continue;
        QSqlQuery category(database);
        category.prepare(QStringLiteral(
            "SELECT id,code,name FROM material_categories "
            "WHERE is_active=1 AND (code=? COLLATE NOCASE OR name=?)"));
        category.addBindValue(row.categoryCode);
        category.addBindValue(row.categoryCode);
        if (!category.exec() || !category.next()) {
            appendMaterialMessage(&row, MaterialImportStatus::Error,
                                  QStringLiteral("物料类别不存在或已停用"));
            continue;
        }
        row.categoryCode = category.value(1).toString();
        row.categoryName = category.value(2).toString();

        bool materialExists = false;
        bool hasBusinessRecords = false;
        double existingStock = 0.0;
        QSqlQuery existing(database);
        existing.prepare(QStringLiteral(
            "SELECT id,require_batch,require_serial,unit_usage,processing_method,is_active "
            "FROM materials WHERE code=?"));
        existing.addBindValue(row.materialCode);
        if (existing.exec() && existing.next()) {
            materialExists = true;
            const qlonglong materialId = existing.value(0).toLongLong();
            QSqlQuery used(database);
            used.prepare(OpeningInventoryHistory::reversedHistoryCte() + QStringLiteral(
                "SELECT EXISTS(SELECT 1 FROM business_document_items WHERE material_id=?), "
                "EXISTS(SELECT 1 FROM business_document_items WHERE material_id=? "
                "AND document_id NOT IN (SELECT id FROM reversed_history))"));
            used.addBindValue(materialId);
            used.addBindValue(materialId);
            if (!used.exec() || !used.next()) {
                appendMaterialMessage(&row, MaterialImportStatus::Error,
                                      QStringLiteral("无法检查物料业务记录"));
                continue;
            }
            hasBusinessRecords = used.value(0).toBool();
            const bool hasOtherRecords = used.value(1).toBool();
            QSqlQuery stock(database);
            stock.prepare(QStringLiteral(
                "SELECT COALESCE(SUM(quantity),0) FROM stock_balances WHERE material_id=?"));
            stock.addBindValue(materialId);
            if (!stock.exec() || !stock.next()) {
                appendMaterialMessage(&row, MaterialImportStatus::Error,
                                      QStringLiteral("无法检查物料现有库存"));
                continue;
            }
            existingStock = stock.value(0).toDouble();
            if (!row.unitUsageProvided) row.unitUsage = existing.value(3).toDouble();
            if (!row.processingMethodProvided)
                row.processingMethod = existing.value(4).toString();
            if (!row.isActiveProvided) row.isActive = existing.value(5).toBool();
            if (!row.isActive) {
                if (existingStock > 0.0000001) {
                    appendMaterialMessage(&row, MaterialImportStatus::Error,
                                          QStringLiteral("物料仍有库存，不能停用"));
                    continue;
                }
            }
            const bool existingRequireBatch = existing.value(1).toBool();
            const bool existingRequireSerial = existing.value(2).toBool();
            if (!row.requireBatchProvided) row.requireBatch = existingRequireBatch;
            if (!row.requireSerialProvided) row.requireSerial = existingRequireSerial;

            if (row.requireBatch != existingRequireBatch && existingStock > 0.0000001) {
                row.requireBatch = existingRequireBatch;
                appendMaterialMessage(
                    &row, MaterialImportStatus::Warning,
                    QStringLiteral("物料仍有库存，为避免原库存批次断链，批次管理设置保持不变"));
            }
            if (existingRequireSerial && !row.requireSerial
                && existingStock > 0.0000001) {
                row.requireSerial = true;
                appendMaterialMessage(
                    &row, MaterialImportStatus::Warning,
                    QStringLiteral("物料仍有库存，为避免在库SN失去关联，SN管理设置保持启用"));
            } else if (!existingRequireSerial && row.requireSerial
                       && existingStock > 0.0000001) {
                appendMaterialMessage(
                    &row, MaterialImportStatus::Warning,
                    QStringLiteral("将启用SN管理；导入后请在“编辑库存”中为各批次现有库存登记SN"));
            } else if ((row.requireBatch != existingRequireBatch
                        || row.requireSerial != existingRequireSerial)
                       && hasBusinessRecords) {
                appendMaterialMessage(
                    &row, MaterialImportStatus::Warning,
                    QStringLiteral("已有历史业务，新的批次/SN管理方式将从后续业务开始生效"));
            }
            if (row.currentStockProvided && row.currentStock > 0.0000001) {
                row.importCurrentStock = !hasOtherRecords;
                if (hasOtherRecords) {
                    appendMaterialMessage(&row, MaterialImportStatus::Warning,
                        QStringLiteral("物料已有库存业务，现有库存仅作核对、不重复入账"));
                }
            }
        } else if (row.currentStockProvided && row.currentStock > 0.0000001) {
            row.importCurrentStock = true;
        }

        // 跟踪资料不完整时仍允许导入物料档案，但绝不猜测批次或自动伪造SN。
        // 预览会明确标为警告，该行现有库存不入账。
        if (row.importCurrentStock && row.requireBatch && row.inventoryBatch.isEmpty()) {
            row.importCurrentStock = false;
            appendMaterialMessage(
                &row, MaterialImportStatus::Warning,
                QStringLiteral("物料档案可导入，但现有库存未入账：启用批次管理时必须填写库存批次"));
        }
        if (row.importCurrentStock && row.requireSerial) {
            const double rounded = std::round(row.currentStock);
            if (std::abs(row.currentStock - rounded) > 0.0000001
                || row.inventorySerialNumbers.size() != static_cast<int>(rounded)) {
                row.importCurrentStock = false;
                appendMaterialMessage(
                    &row, MaterialImportStatus::Warning,
                    QStringLiteral("物料档案可导入，但现有库存未入账：SN数量必须等于整数现有库存"));
            }
        }

        qlonglong warehouseId = 0;
        if (!row.defaultWarehouseCode.isEmpty()) {
            QSqlQuery warehouse(database);
            warehouse.prepare(QStringLiteral(
                "SELECT id FROM warehouses WHERE code=? AND is_active=1"));
            warehouse.addBindValue(row.defaultWarehouseCode);
            if (!warehouse.exec() || !warehouse.next()) {
                if (row.importCurrentStock) {
                    appendMaterialMessage(&row, MaterialImportStatus::Error,
                                          QStringLiteral("默认仓库不存在或已停用，无法导入现有库存"));
                    continue;
                }
                appendMaterialMessage(&row, MaterialImportStatus::Warning,
                                      QStringLiteral("默认仓库不存在或已停用，将不设置默认仓库"));
                row.defaultWarehouseCode.clear();
                row.defaultLocationCode.clear();
            } else {
                warehouseId = warehouse.value(0).toLongLong();
            }
            if (warehouseId > 0 && !row.defaultLocationCode.isEmpty()) {
                QSqlQuery location(database);
                location.prepare(QStringLiteral(
                    "SELECT id FROM locations WHERE warehouse_id=? AND code=? AND is_active=1"));
                location.addBindValue(warehouseId);
                location.addBindValue(row.defaultLocationCode);
                if (!location.exec() || !location.next()) {
                    if (row.importCurrentStock) {
                        appendMaterialMessage(&row, MaterialImportStatus::Error,
                                              QStringLiteral("默认库位无效，无法导入现有库存"));
                        continue;
                    }
                    appendMaterialMessage(&row, MaterialImportStatus::Warning,
                        QStringLiteral("默认库位不存在、已停用或不属于默认仓库，将不设置默认库位"));
                    row.defaultLocationCode.clear();
                }
            } else if (warehouseId > 0 && row.importCurrentStock) {
                QSqlQuery firstLocation(database);
                firstLocation.prepare(QStringLiteral(
                    "SELECT code FROM locations WHERE warehouse_id=? AND is_active=1 ORDER BY code LIMIT 1"));
                firstLocation.addBindValue(warehouseId);
                if (!firstLocation.exec() || !firstLocation.next()) {
                    appendMaterialMessage(&row, MaterialImportStatus::Error,
                                          QStringLiteral("导入现有库存前必须为默认仓库建立可用库位"));
                    continue;
                }
                row.defaultLocationCode = firstLocation.value(0).toString();
                appendMaterialMessage(&row, MaterialImportStatus::Warning,
                    QStringLiteral("默认库位为空，现有库存将导入仓库首个库位 %1")
                        .arg(row.defaultLocationCode));
            }
        } else if (row.importCurrentStock) {
            appendMaterialMessage(&row, MaterialImportStatus::Error,
                                  QStringLiteral("现有库存大于0时必须填写默认仓库编码"));
            continue;
        }

        if (row.importCurrentStock) {
            if (!row.isActive) {
                appendMaterialMessage(&row, MaterialImportStatus::Error,
                                      QStringLiteral("停用物料不能导入现有库存"));
                continue;
            }
        }

        if (materialExists) {
            appendMaterialMessage(&row, MaterialImportStatus::Warning,
                                  QStringLiteral("物料已存在，将更新资料"));
        }
    }
}

namespace {
// 物料导入的共享实现。manageTransaction 为 true 时自行开启/提交/回滚事务，
// 为 false 时事务完全归调用方所有，本实现绝不开始、提交或回滚。
bool importMaterialRows(QSqlDatabase database,
                        qlonglong operatorId,
                        const QList<MaterialImportRow> &rows,
                        int *createdCount,
                        int *updatedCount,
                        bool manageTransaction,
                        QString *errorMessage)
{
    if (!database.isOpen() || operatorId <= 0) {
        setImportError(errorMessage, QStringLiteral("数据库未连接或当前用户无效。"));
        return false;
    }
    if (createdCount) *createdCount = 0;
    if (updatedCount) *updatedCount = 0;
    int importable = 0;
    for (const MaterialImportRow &row : rows)
        if (row.status == MaterialImportStatus::Ready
            || row.status == MaterialImportStatus::Warning) ++importable;
    if (importable == 0) {
        setImportError(errorMessage, QStringLiteral("没有可导入的物料记录。"));
        return false;
    }
    const auto rollbackIfOwned = [&database, manageTransaction]() {
        if (manageTransaction) database.rollback();
    };
    if (manageTransaction && !database.transaction()) {
        setImportError(errorMessage, QStringLiteral("无法开始物料导入事务：%1")
                                       .arg(database.lastError().text()));
        return false;
    }
    int created = 0;
    int updated = 0;
    for (const MaterialImportRow &row : rows) {
        if (row.status == MaterialImportStatus::Error
            || row.status == MaterialImportStatus::Skipped) continue;
        QSqlQuery category(database);
        category.prepare(QStringLiteral("SELECT id FROM material_categories WHERE code=? AND is_active=1"));
        category.addBindValue(row.categoryCode);
        if (!category.exec() || !category.next()) {
            setImportError(errorMessage, QStringLiteral("第%1行分类编码已发生变化，请重新预览。")
                                           .arg(row.sourceRow));
            rollbackIfOwned();
            return false;
        }
        QVariant warehouseId;
        QVariant locationId;
        if (!row.defaultWarehouseCode.isEmpty()) {
            QSqlQuery warehouse(database);
            warehouse.prepare(QStringLiteral(
                "SELECT id FROM warehouses WHERE code=? AND is_active=1"));
            warehouse.addBindValue(row.defaultWarehouseCode);
            if (!warehouse.exec() || !warehouse.next()) {
                setImportError(errorMessage, QStringLiteral("第%1行默认仓库已发生变化，请重新预览。")
                                               .arg(row.sourceRow));
                rollbackIfOwned();
                return false;
            }
            warehouseId = warehouse.value(0);
            if (!row.defaultLocationCode.isEmpty()) {
                QSqlQuery location(database);
                location.prepare(QStringLiteral(
                    "SELECT id FROM locations WHERE warehouse_id=? AND code=? AND is_active=1"));
                location.addBindValue(warehouseId);
                location.addBindValue(row.defaultLocationCode);
                if (!location.exec() || !location.next()) {
                    setImportError(errorMessage, QStringLiteral("第%1行默认库位已发生变化，请重新预览。")
                                                   .arg(row.sourceRow));
                    rollbackIfOwned();
                    return false;
                }
                locationId = location.value(0);
            }
        }
        QSqlQuery existing(database);
        existing.prepare(QStringLiteral("SELECT id FROM materials WHERE code=?"));
        existing.addBindValue(row.materialCode);
        if (!existing.exec()) {
            setImportError(errorMessage, existing.lastError().text());
            rollbackIfOwned();
            return false;
        }
        const bool exists = existing.next();
        const qlonglong materialId = exists ? existing.value(0).toLongLong() : 0;
        QStringList columns;
        QVariantList values;
        auto field = [&](const QString &column, const QVariant &value, bool provided = true) {
            if (!exists || provided) {
                columns.append(column);
                values.append(value);
            }
        };
        if (!exists) field(QStringLiteral("code"), row.materialCode);
        field(QStringLiteral("name"), row.materialName);
        field(QStringLiteral("specification"), databaseText(row.specification), row.specificationProvided);
        field(QStringLiteral("category_id"), category.value(0));
        field(QStringLiteral("brand"), databaseText(row.brand), row.brandProvided);
        field(QStringLiteral("unit"), row.unit);
        field(QStringLiteral("unit_usage"), row.unitUsage, row.unitUsageProvided);
        field(QStringLiteral("processing_method"), databaseText(row.processingMethod), row.processingMethodProvided);
        field(QStringLiteral("minimum_stock"), row.minimumStock, row.minimumStockProvided);
        field(QStringLiteral("default_warehouse_id"), warehouseId, row.warehouseProvided);
        field(QStringLiteral("default_location_id"), locationId, row.warehouseProvided || row.locationProvided);
        field(QStringLiteral("require_batch"), row.requireBatch, row.requireBatchProvided);
        field(QStringLiteral("require_serial"), row.requireSerial, row.requireSerialProvided);
        field(QStringLiteral("notes"), databaseText(row.notes), row.notesProvided);
        field(QStringLiteral("is_active"), row.isActive, row.isActiveProvided);
        QSqlQuery save(database);
        if (exists) {
            field(QStringLiteral("updated_at"), QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
            save.prepare(QStringLiteral("UPDATE materials SET %1=? WHERE id=?").arg(columns.join(QStringLiteral("=?,"))));
            values.append(materialId);
        } else {
            save.prepare(QStringLiteral("INSERT INTO materials(%1) VALUES(%2)")
                         .arg(columns.join(','), QStringList(columns.size(), QStringLiteral("?")).join(',')));
        }
        for (const auto &value : values) save.addBindValue(value);
        if (!save.exec()) {
            setImportError(errorMessage, QStringLiteral("第%1行物料保存失败：%2")
                                           .arg(row.sourceRow).arg(save.lastError().text()));
            rollbackIfOwned();
            return false;
        }
        const qlonglong savedId = exists ? materialId : save.lastInsertId().toLongLong();
        QSqlQuery audit(database);
        audit.prepare(QStringLiteral(
            "INSERT INTO audit_logs(user_id,action,entity_type,entity_id,detail) VALUES(?,?,?,?,?)"));
        audit.addBindValue(operatorId);
        audit.addBindValue(exists ? QStringLiteral("MATERIAL_IMPORT_UPDATE")
                                  : QStringLiteral("MATERIAL_IMPORT_CREATE"));
        audit.addBindValue(QStringLiteral("material"));
        audit.addBindValue(savedId);
        audit.addBindValue(row.materialCode + QStringLiteral(" - ") + row.materialName);
        if (!audit.exec()) {
            setImportError(errorMessage, audit.lastError().text());
            rollbackIfOwned();
            return false;
        }
        if (exists) ++updated;
        else ++created;
    }
    if (manageTransaction && !database.commit()) {
        setImportError(errorMessage, QStringLiteral("提交物料导入失败：%1").arg(database.lastError().text()));
        database.rollback();
        return false;
    }
    if (createdCount) *createdCount = created;
    if (updatedCount) *updatedCount = updated;
    return true;
}
} // namespace

bool MaterialExcelImporter::importRows(QSqlDatabase database,
                                       qlonglong operatorId,
                                       const QList<MaterialImportRow> &rows,
                                       int *createdCount,
                                       int *updatedCount,
                                       QString *errorMessage)
{
    return importMaterialRows(database, operatorId, rows, createdCount, updatedCount,
                              true, errorMessage);
}

bool MaterialExcelImporter::importRowsInCurrentTransaction(QSqlDatabase database,
                                                           qlonglong operatorId,
                                                           const QList<MaterialImportRow> &rows,
                                                           int *createdCount,
                                                           int *updatedCount,
                                                           QString *errorMessage)
{
    return importMaterialRows(database, operatorId, rows, createdCount, updatedCount,
                              false, errorMessage);
}

QString MaterialExcelImporter::statusText(MaterialImportStatus status)
{
    switch (status) {
    case MaterialImportStatus::Ready: return QStringLiteral("可导入");
    case MaterialImportStatus::Warning: return QStringLiteral("警告");
    case MaterialImportStatus::Error: return QStringLiteral("错误");
    case MaterialImportStatus::Skipped: return QStringLiteral("跳过");
    }
    return {};
}

bool BomExcelImporter::parseFile(const QString &filePath,
                                 BomImportResult *result,
                                 QString *errorMessage)
{
    if (!result) {
        setImportError(errorMessage, QStringLiteral("BOM导入结果容器无效。"));
        return false;
    }
    *result = BomImportResult();
    QList<WorkbookSheet> sheets;
    if (!loadWorkbook(filePath, &sheets, errorMessage)) return false;

    const WorkbookSheet *bomSheet = nullptr;
    int headerRow = 0;
    int codeColumn = 0;
    int specificationColumn = 0;
    int unitColumn = 0;
    int quantityColumn = 0;
    int processingColumn = 0;
    for (const WorkbookSheet &sheet : std::as_const(sheets)) {
        for (auto rowIt = sheet.cells.cbegin(); rowIt != sheet.cells.cend(); ++rowIt) {
            int candidateCode = 0;
            int candidateQuantity = 0;
            int candidateSpecification = 0;
            int candidateUnit = 0;
            int candidateProcessing = 0;
            for (auto cellIt = rowIt.value().cbegin(); cellIt != rowIt.value().cend(); ++cellIt) {
                const QString title = cellIt.value().trimmed();
                if (title.contains(QStringLiteral("料号"))) candidateCode = cellIt.key();
                if (title == QStringLiteral("用量") || title == QStringLiteral("单台用量"))
                    candidateQuantity = cellIt.key();
                if (title.contains(QStringLiteral("规格型号")) || title == QStringLiteral("规格"))
                    candidateSpecification = cellIt.key();
                if (title == QStringLiteral("单位")) candidateUnit = cellIt.key();
                if (title == QStringLiteral("加工方式")) candidateProcessing = cellIt.key();
            }
            if (candidateCode > 0 && candidateQuantity > 0) {
                bomSheet = &sheet;
                headerRow = rowIt.key();
                codeColumn = candidateCode;
                specificationColumn = candidateSpecification;
                unitColumn = candidateUnit;
                quantityColumn = candidateQuantity;
                processingColumn = candidateProcessing;
                break;
            }
        }
        if (bomSheet) break;
    }
    if (!bomSheet) {
        setImportError(errorMessage,
                       QStringLiteral("Excel中找不到同时包含“料号”和“用量”的BOM清单。"));
        return false;
    }

    const QRegularExpression materialCodePattern(
        QStringLiteral("^[PWMO][A-Z0-9-]{3,}$"),
        QRegularExpression::CaseInsensitiveOption);
    QMap<int, int> lastIndexAtLevel;
    int rootIndex = -1;
    const int lastRow = bomSheet->cells.isEmpty() ? 0 : bomSheet->cells.lastKey();
    for (int sourceRow = headerRow + 1; sourceRow <= lastRow; ++sourceRow) {
        const QString code = cell(bomSheet->cells, sourceRow, codeColumn).trimmed().toUpper();
        if (!materialCodePattern.match(code).hasMatch()) continue;

        BomImportRow row;
        row.sourceRow = sourceRow;
        row.materialCode = code;
        const QChar type = code.at(0);
        if (type == QLatin1Char('P')) row.categoryCode = QStringLiteral("FINISHED");
        else if (type == QLatin1Char('W')) row.categoryCode = QStringLiteral("SEMI");
        else if (type == QLatin1Char('M')) row.categoryCode = QStringLiteral("RAW");
        else row.categoryCode = QStringLiteral("CONSUMABLE");

        if (codeColumn == 3 && specificationColumn >= 8) {
            const int nameColumn = type == QLatin1Char('P') ? 4
                : type == QLatin1Char('W') ? 5
                : type == QLatin1Char('M') ? 6 : 7;
            row.materialName = cell(bomSheet->cells, sourceRow, nameColumn);
        } else {
            const int lastNameColumn = specificationColumn > codeColumn
                ? specificationColumn - 1 : codeColumn + 4;
            for (int column = codeColumn + 1; column <= lastNameColumn; ++column) {
                row.materialName = cell(bomSheet->cells, sourceRow, column);
                if (!row.materialName.isEmpty()) break;
            }
        }
        if (type == QLatin1Char('P')) {
            const QRegularExpression productNamePattern(
                QStringLiteral("产品名称\\s*[：:]\\s*(.*?)\\s+产品型号\\s*[：:]"));
            for (int titleRow = 1; titleRow < headerRow; ++titleRow) {
                for (const QString &title : bomSheet->cells.value(titleRow)) {
                    const QRegularExpressionMatch match = productNamePattern.match(title);
                    if (match.hasMatch() && !match.captured(1).trimmed().isEmpty()) {
                        row.materialName = match.captured(1).trimmed();
                        break;
                    }
                }
                if (!row.materialName.isEmpty()
                    && row.materialName != cell(bomSheet->cells, sourceRow, 4)) break;
            }
        }
        row.specification = specificationColumn > 0
            ? cell(bomSheet->cells, sourceRow, specificationColumn) : QString();
        row.unit = unitColumn > 0 ? cell(bomSheet->cells, sourceRow, unitColumn) : QString();
        if (row.unit.isEmpty() || row.unit == QStringLiteral("/"))
            row.unit = (type == QLatin1Char('P') || type == QLatin1Char('W'))
                ? QStringLiteral("套") : QStringLiteral("个");
        row.processingMethod = processingColumn > 0
            ? cell(bomSheet->cells, sourceRow, processingColumn) : QString();
        if (row.processingMethod == QStringLiteral("/")) row.processingMethod.clear();

        const QString rawQuantity = cell(bomSheet->cells, sourceRow, quantityColumn);
        bool quantityOk = false;
        const double quantity = rawQuantity.toDouble(&quantityOk);
        if (quantityOk && quantity > 0.0) {
            row.quantity = quantity;
        } else if (type == QLatin1Char('P') || type == QLatin1Char('W')) {
            row.quantity = 1.0;
        } else {
            setImportError(errorMessage,
                QStringLiteral("工作表“%1”第%2行物料 %3 的用量不是大于0的数字。")
                    .arg(bomSheet->name).arg(sourceRow).arg(code));
            return false;
        }
        if (row.materialName.isEmpty()) {
            setImportError(errorMessage,
                QStringLiteral("工作表“%1”第%2行物料 %3 缺少名称。")
                    .arg(bomSheet->name).arg(sourceRow).arg(code));
            return false;
        }

        if (rootIndex < 0) {
            if (type != QLatin1Char('P')) continue;
            row.level = 0;
            row.parentIndex = -1;
            rootIndex = result->rows.size();
            result->productCode = code;
            result->rows.append(row);
            lastIndexAtLevel.insert(0, rootIndex);
            continue;
        }
        if (type == QLatin1Char('P')) {
            setImportError(errorMessage,
                QStringLiteral("工作表“%1”包含多个成品根节点，请每个BOM文件只保留一个成品。")
                    .arg(bomSheet->name));
            return false;
        }

        const int outlineLevel = bomSheet->rowLevels.value(sourceRow, 0);
        row.level = outlineLevel <= 1 ? 1 : outlineLevel;
        if (row.level == 1) {
            row.parentIndex = rootIndex;
        } else {
            int parentLevel = row.level - 1;
            while (parentLevel > 0 && !lastIndexAtLevel.contains(parentLevel)) --parentLevel;
            row.parentIndex = lastIndexAtLevel.value(parentLevel, rootIndex);
        }
        const int rowIndex = result->rows.size();
        result->rows.append(row);
        if (outlineLevel > 0) {
            const QList<int> levels = lastIndexAtLevel.keys();
            for (int level : levels) if (level > row.level) lastIndexAtLevel.remove(level);
            lastIndexAtLevel.insert(row.level, rowIndex);
        }
    }

    if (rootIndex < 0 || result->rows.size() < 2) {
        setImportError(errorMessage,
                       QStringLiteral("BOM表中没有识别到成品根节点及其下级物料。"));
        return false;
    }
    result->sourceSheet = bomSheet->name;
    return true;
}

bool BomExcelImporter::replaceHierarchyInTransaction(QSqlDatabase database, qlonglong productMaterialId,
                                                     const BomImportResult &result,
                                                     const QHash<QString, qlonglong> &materialIds,
                                                     QString *errorMessage)
{
    QSqlQuery removeOld(database);
    removeOld.prepare(QStringLiteral(
        "DELETE FROM material_bom_items WHERE product_material_id=?"));
    removeOld.addBindValue(productMaterialId);
    if (!removeOld.exec()) {
        setImportError(errorMessage,
                       QStringLiteral("清理原BOM失败：%1").arg(removeOld.lastError().text()));
        return false;
    }

    QHash<int, qlonglong> itemIds;
    for (int index = 1; index < result.rows.size(); ++index) {
        const BomImportRow &row = result.rows.at(index);
        QVariant parentItemId;
        if (row.parentIndex > 0) {
            if (!itemIds.contains(row.parentIndex)) {
                setImportError(errorMessage,
                               QStringLiteral("第%1行的上级BOM节点无效。")
                                   .arg(row.sourceRow));
                return false;
            }
            parentItemId = itemIds.value(row.parentIndex);
        }
        QSqlQuery insert(database);
        insert.prepare(QStringLiteral(
            "INSERT INTO material_bom_items(product_material_id,parent_item_id,"
            "component_material_id,quantity,sort_order,source_sheet,source_row) "
            "VALUES(?,?,?,?,?,?,?)"));
        insert.addBindValue(productMaterialId);
        insert.addBindValue(parentItemId);
        insert.addBindValue(materialIds.value(row.materialCode));
        insert.addBindValue(row.quantity);
        insert.addBindValue(index);
        insert.addBindValue(result.sourceSheet);
        insert.addBindValue(row.sourceRow);
        if (!insert.exec()) {
            setImportError(errorMessage,
                           QStringLiteral("导入第%1行BOM关系失败：%2")
                               .arg(row.sourceRow).arg(insert.lastError().text()));
            return false;
        }
        itemIds.insert(index, insert.lastInsertId().toLongLong());
    }
    return true;
}

bool BomExcelImporter::importRows(QSqlDatabase database,
                                  qlonglong operatorId,
                                  const BomImportResult &result,
                                  int *createdMaterialCount,
                                  int *updatedMaterialCount,
                                  QString *errorMessage,
                                  bool processBom)
{
    if (!database.isOpen() || operatorId <= 0 || result.rows.size() < 2) {
        setImportError(errorMessage, QStringLiteral("数据库、当前用户或BOM数据无效。"));
        return false;
    }
    if (!database.transaction()) {
        setImportError(errorMessage, QStringLiteral("无法开始BOM导入事务：%1")
                                       .arg(database.lastError().text()));
        return false;
    }

    int created = 0;
    int updated = 0;
    QHash<QString, qlonglong> materialIds;
    const QString now = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
    for (const BomImportRow &row : result.rows) {
        if (materialIds.contains(row.materialCode)) continue;
        QSqlQuery category(database);
        category.prepare(QStringLiteral(
            "SELECT id FROM material_categories WHERE code=? AND is_active=1"));
        category.addBindValue(row.categoryCode);
        if (!category.exec() || !category.next()) {
            setImportError(errorMessage,
                           QStringLiteral("物料 %1 对应的分类 %2 不存在或已停用。")
                               .arg(row.materialCode, row.categoryCode));
            database.rollback();
            return false;
        }

        QSqlQuery existing(database);
        existing.prepare(QStringLiteral("SELECT id FROM materials WHERE code=?"));
        existing.addBindValue(row.materialCode);
        const bool exists = existing.exec() && existing.next();
        qlonglong materialId = exists ? existing.value(0).toLongLong() : 0;
        QSqlQuery save(database);
        if (exists) {
            save.prepare(QStringLiteral(
                "UPDATE materials SET name=?,specification=?,category_id=?,unit=?,"
                "processing_method=?,is_active=1,updated_at=? WHERE id=?"));
        } else {
            save.prepare(QStringLiteral(
                "INSERT INTO materials(code,name,specification,category_id,unit,unit_usage,"
                "processing_method,is_active) VALUES(?,?,?,?,?,0,?,1)"));
            save.addBindValue(row.materialCode);
        }
        save.addBindValue(row.materialName);
        save.addBindValue(databaseText(row.specification));
        save.addBindValue(category.value(0));
        save.addBindValue(row.unit);
        save.addBindValue(databaseText(row.processingMethod));
        if (exists) {
            save.addBindValue(now);
            save.addBindValue(materialId);
        }
        if (!save.exec()) {
            setImportError(errorMessage,
                           QStringLiteral("保存物料 %1 失败：%2")
                               .arg(row.materialCode, save.lastError().text()));
            database.rollback();
            return false;
        }
        if (!exists) materialId = save.lastInsertId().toLongLong();
        materialIds.insert(row.materialCode, materialId);
        if (exists) ++updated;
        else ++created;
    }

    const qlonglong productMaterialId = materialIds.value(result.productCode);
    if (processBom) {
        // The worksheet is in parent-before-child order. Assemble subtrees from the bottom up.
        QList<ProcessBomItem> nodes(result.rows.size());
        for (int i = result.rows.size() - 1; i > 0; --i) {
            const auto &row = result.rows.at(i);
            if (row.parentIndex < 0 || row.parentIndex >= i) {
                setImportError(errorMessage, QStringLiteral("第 %1 行的上级节点无效。").arg(row.sourceRow));
                database.rollback();
                return false;
            }
            auto &node = nodes[i];
            node.code = row.materialCode;
            node.name = row.materialName;
            node.quantity = row.quantity;
            nodes[row.parentIndex].items.prepend(std::move(node));
        }
        ProcessBom bom;
        bom.productCode = result.productCode;
        bom.groups = std::move(nodes[0].items);
        QString error;
        if (!bom.store(database, productMaterialId, nullptr, error)) {
            setImportError(errorMessage, error);
            database.rollback();
            return false;
        }
    } else {
        if (!replaceHierarchyInTransaction(database, productMaterialId, result, materialIds, errorMessage)) {
            database.rollback();
            return false;
        }
    }

    QSqlQuery audit(database);
    audit.prepare(QStringLiteral(
        "INSERT INTO audit_logs(user_id,action,entity_type,entity_id,detail) "
        "VALUES(?,?,'material',?,?)"));
    audit.addBindValue(operatorId);
    audit.addBindValue(processBom ? QStringLiteral("PROCESS_BOM_IMPORT") : QStringLiteral("MATERIAL_BOM_IMPORT"));
    audit.addBindValue(productMaterialId);
    audit.addBindValue(QStringLiteral("%1：导入%2个BOM节点")
                           .arg(result.productCode).arg(result.rows.size() - 1));
    if (!audit.exec() || !database.commit()) {
        setImportError(errorMessage, audit.lastError().text().isEmpty()
            ? database.lastError().text() : audit.lastError().text());
        database.rollback();
        return false;
    }
    if (createdMaterialCount) *createdMaterialCount = created;
    if (updatedMaterialCount) *updatedMaterialCount = updated;
    return true;
}

bool OfficePreviewExtractor::previewXlsx(const QString &filePath,
                                         QList<SpreadsheetPreviewSheet> *sheets,
                                         QString *errorMessage)
{
    if (!sheets) {
        setImportError(errorMessage, QStringLiteral("Excel预览结果容器无效。"));
        return false;
    }
    sheets->clear();
    QList<WorkbookSheet> workbookSheets;
    if (!loadWorkbook(filePath, &workbookSheets, errorMessage)) return false;
    constexpr int MaximumPreviewRows = 200;
    constexpr int MaximumPreviewColumns = 30;
    for (const WorkbookSheet &source : std::as_const(workbookSheets)) {
        SpreadsheetPreviewSheet preview;
        preview.name = source.name;
        const int lastRow = source.cells.isEmpty()
            ? 0 : qMin(source.cells.lastKey(), MaximumPreviewRows);
        int lastColumn = 0;
        for (auto iterator = source.cells.cbegin(); iterator != source.cells.cend(); ++iterator) {
            if (!iterator.value().isEmpty())
                lastColumn = qMax(lastColumn, iterator.value().lastKey());
        }
        lastColumn = qMin(lastColumn, MaximumPreviewColumns);
        for (int row = 1; row <= lastRow; ++row) {
            QStringList values;
            for (int column = 1; column <= lastColumn; ++column)
                values.append(cell(source.cells, row, column));
            preview.rows.append(values);
        }
        sheets->append(preview);
    }
    return true;
}

bool OfficePreviewExtractor::previewDocx(const QString &filePath,
                                         QString *text,
                                         QString *errorMessage)
{
    if (!text) {
        setImportError(errorMessage, QStringLiteral("Word预览结果容器无效。"));
        return false;
    }
    text->clear();
    const QFileInfo info(filePath);
    if (!info.isFile() || info.suffix().compare(QStringLiteral("docx"), Qt::CaseInsensitive) != 0) {
        setImportError(errorMessage, QStringLiteral("请选择有效的 .docx 文件。"));
        return false;
    }
    QTemporaryDir temporary;
    if (!temporary.isValid() || !extractArchive(info.absoluteFilePath(), temporary.path(), errorMessage))
        return false;
    QFile document(temporary.filePath(QStringLiteral("word/document.xml")));
    if (!document.open(QIODevice::ReadOnly)) {
        setImportError(errorMessage, QStringLiteral("Word文件缺少正文内容。"));
        return false;
    }
    QXmlStreamReader xml(&document);
    QString result;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement() && xml.name() == QStringLiteral("t")) {
            result += xml.readElementText();
        } else if (xml.isStartElement() && xml.name() == QStringLiteral("tab")) {
            result += QLatin1Char('\t');
        } else if (xml.isEndElement() && xml.name() == QStringLiteral("p")) {
            result += QLatin1Char('\n');
        }
    }
    if (xml.hasError()) {
        setImportError(errorMessage, QStringLiteral("Word正文格式错误：%1").arg(xml.errorString()));
        return false;
    }
    *text = result.trimmed();
    return true;
}
