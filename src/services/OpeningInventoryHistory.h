#pragma once

#include <QString>

namespace OpeningInventoryHistory {
inline QString reversedImports()
{
    return QStringLiteral("SELECT id FROM business_documents WHERE status='REVERSED' "
                          "AND document_type='QTRK' AND purpose='期初库存导入'");
}

// 整单撤销移除原库存流水，逐行全部撤销则保留原流水和关联的 CX 单。
inline QString reversedHistoryCte()
{
    return QStringLiteral("WITH reversed_imports AS (%1), reversed_history AS ("
                          "SELECT id FROM reversed_imports UNION ALL SELECT id FROM business_documents "
                          "WHERE document_type='CX' AND source_document_id IN (SELECT id FROM reversed_imports)) ")
        .arg(reversedImports());
}
}
