"""Exercise opening-stock retries against the business RPC and stock ledger."""

def verify_opening_reimport(rpc, scalar, warehouse, location, date):
    def opening(token, lines, expect_error=False):
        request = dict(documentDate=date, handlerName="test", sourceFile="期初库存.xlsx",
                       submissionToken=token, warehouseId=str(warehouse), locationId=str(location),
                       lines=[dict(materialCode=code, materialName=code, unit="个", categoryCode="RAW",
                                   batchNo="", quantity=qty) for code, qty in lines])
        reply = rpc("InventoryService.importInitialInventory", {"request": request}, allow_error=expect_error)
        if expect_error:
            assert "error" in reply, reply
        else:
            return reply["postedDocument"]["documentId"]

    def reverse(doc):
        rpc("InventoryService.reversePostedDocument", dict(documentId=doc, handlerName="test", reason="重复入库"))

    def on_hand(code):
        return float(scalar("SELECT COALESCE(SUM(s.quantity),0) FROM stock_balances s JOIN materials m "
                            "ON m.id=s.material_id WHERE m.code=? AND s.warehouse_id=? AND s.location_id=?",
                            [code, warehouse, location]))

    a, b = "TEST-OPENING-RETRY-A", "TEST-OPENING-RETRY-B"
    first = opening("legacy-import:original", [(a,10),(b,5)])
    reverse(first)
    assert on_hand(a)==0 and on_hand(b)==0
    # Previous releases retained both the empty balance and the original submission token.
    split = opening("legacy-import:split", [(a,7)])
    assert on_hand(a)==7
    opening("legacy-import:original",[(b,5),(a,10)],expect_error=True)
    assert on_hand(b)==0 and on_hand(a)==7
    reverse(split)
    second = opening("legacy-import:original", [(a,10),(b,5)])
    opening("legacy-import:original", [(a,10),(b,5)], expect_error=True)
    opening("legacy-import:second-copy", [(a,10)], expect_error=True)
    assert second!=first and on_hand(a)==10 and on_hand(b)==5
    assert scalar("SELECT status FROM business_documents WHERE id=?",[first])=="REVERSED"

    # An opening that was used up through a normal issue is still an active posting.
    material=scalar("SELECT id FROM materials WHERE code=?",[a])
    outbound=dict(documentType="QTCK",documentDate=date,handlerName="test",submissionToken="test-opening-issue",
                  lines=[dict(materialId=str(material),warehouseId=str(warehouse),locationId=str(location),
                              batchNo="",quantity=10)])
    rpc("InventoryService.postStockDocument",{"request":outbound,"inbound":False})
    assert on_hand(a)==0
    opening("legacy-import:used-up",[(a,10)],expect_error=True)
    assert on_hand(a)==0

    c = "TEST-OPENING-ITEM-RETRY"
    original = opening("legacy-import:item", [(c,8)])
    item = scalar("SELECT id FROM business_document_items WHERE document_id=?",[original])
    def undo(quantity):
        rpc("InventoryService.reverseItem", {"request":dict(sourceItemId=str(item), documentDate=date,
            handlerName="test", notes="重复期初", quantity=quantity)})
    undo(3)
    opening("legacy-import:item", [(c,8)], expect_error=True)
    assert on_hand(c)==5
    undo(5)
    assert on_hand(c)==0
    opening("legacy-import:item", [(c,8)])
    assert on_hand(c)==8

    # Each confirmation is a new operation; a transport retry retains its token.
    def excel(mode, token, lines, expect_error=False):
        request = dict(documentDate=date, handlerName="test", sourceFile="库存.xlsx",
                       submissionToken=token, quantityMode=mode, warehouseId=str(warehouse),
                       locationId=str(location), lines=[dict(materialCode=code, materialName=code,
                           unit="个", categoryCode="RAW", quantity=qty, materialOnly=archive)
                           for code, qty, archive in lines])
        reply = rpc("InventoryService.importExcelInventory", {"request": request}, allow_error=expect_error)
        if expect_error:
            assert "error" in reply, reply
        else:
            return reply["postedDocument"]["documentId"]
    d = "TEST-EXCEL-STOCK"
    excel("ADD","opening-add-100",[(d,100,False)])
    excel("ADD","opening-add-30",[(d,30,False)])
    assert on_hand(d)==130
    excel("ADD","opening-add-30",[(d,30,False)],expect_error=True)
    assert on_hand(d)==130
    set_doc=excel("SET","opening-set-30",[(d,30,False),(b,0,True)])
    assert on_hand(d)==30 and on_hand(b)==5
    assert scalar("SELECT document_type FROM business_documents WHERE id=?",[set_doc])=="PD"
    assert float(scalar("SELECT SUM(quantity_out) FROM inventory_ledger WHERE document_id=?",[set_doc]))==100
    reverse(set_doc)
    assert on_hand(d)==130
    excel("SET","opening-explicit-zero",[(d,0,False)])
    assert on_hand(d)==0 and on_hand(b)==5
    excel("SET","opening-set-30-again",[(d,30,False)])
    same=excel("SET","opening-unchanged",[(d,30,False)])
    assert on_hand(d)==30 and int(scalar("SELECT COUNT(*) FROM inventory_ledger WHERE document_id=?",[same]))==0
    excel("SET","opening-rollback",[(d,11,False),(d,-1,False)],expect_error=True)
    assert on_hand(d)==30

    # The regular inventory-count page still checks that its displayed balance is current.
    counted_id = scalar("SELECT id FROM materials WHERE code=?",[d])
    count_request = dict(documentDate=date, handlerName="test", submissionToken="opening-ordinary-count",
                         lines=[dict(materialId=str(counted_id),warehouseId=str(warehouse),locationId=str(location),
                                     batchNo="",systemQuantity=29,actualQuantity=31,differenceReason="实盘")])
    assert "error" in rpc("InventoryService.postInventoryCount", {"request":count_request}, allow_error=True)
    assert on_hand(d)==30
    count_request["lines"][0]["systemQuantity"]=30
    rpc("InventoryService.postInventoryCount", {"request":count_request})
    assert on_hand(d)==31
