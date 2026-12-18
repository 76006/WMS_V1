#pragma once

#include <QString>

// Evaluate after updating the notice lines, from an UPDATE on inspection_notices.
inline QString inspectionNoticeStatusSql()
{
    return QStringLiteral(
        "CASE WHEN EXISTS(SELECT 1 FROM inspection_notice_items i WHERE i.notice_id=inspection_notices.id "
        "AND i.quantity-i.qualified_quantity-i.refund_quantity>0.0000001) THEN 'PENDING' "
        "WHEN EXISTS(SELECT 1 FROM inspection_notice_items i WHERE i.notice_id=inspection_notices.id "
        "AND i.qualified_quantity-i.inbound_quantity>0.0000001) THEN 'QUALIFIED' "
        "WHEN EXISTS(SELECT 1 FROM inspection_notice_items i WHERE i.notice_id=inspection_notices.id "
        "AND i.inbound_quantity>0.0000001) THEN 'USED' ELSE 'UNQUALIFIED' END");
}
