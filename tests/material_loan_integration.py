"""Exercise the loan RPC and public stock page on disposable business databases."""
from contextlib import closing
from pathlib import Path
import sqlite3
import tempfile
import uuid

import lan_integration as base
from legacy_import_integration import fixture, running


def check_legacy_loan(product, database, env):
    # ID 1 is already occupied by the host's opening document and first renewal.
    executable = 'IceBeautyWms.exe' if product == 'ICE_BEAUTY' else 'MeiJingLingWms.exe'
    with tempfile.TemporaryDirectory(dir=base.DATA_ROOT) as directory:
        source = Path(directory) / 'offline-loan.db'
        fixture(source, executable)
        with closing(sqlite3.connect(source)) as db, db:
            db.executescript("""
                INSERT INTO business_documents(id,document_no,document_type,stock_direction,document_date,status,created_by)
                VALUES(1,'OFFLINE-LOAN','MATERIAL_LOAN_OUT','OUT','2026-02-10','POSTED',41);
                INSERT INTO business_document_items(id,document_id,line_number,material_id,quantity,batch_no,warehouse_id,location_id)
                VALUES(102,1,1,71,3,'B-OLD',51,61);
                INSERT INTO inventory_ledger(business_type,document_id,document_item_id,material_id,batch_no,quantity_out,
                    quantity_before,quantity_after,warehouse_id,location_id,operator_id)
                VALUES('MATERIAL_LOAN_OUT',1,102,71,'B-OLD',3,100.125,97.125,51,61,41);
                UPDATE stock_balances SET quantity=97.125 WHERE id=111;
                INSERT INTO material_loans(id,department,borrower,reason,initial_due_date,due_date)
                VALUES(1,'Lab','J','sample','2026-02-11','2026-02-15');
                INSERT INTO material_loan_renewals(id,loan_id,days,previous_due_date,new_due_date,created_at,
                    operator_id,submission_token) VALUES(1,1,4,'2026-02-11','2026-02-15','2026-02-11',41,'offline-token');
            """)
        for _ in range(2):
            base.run([base.BUILD / 'WmsServer.exe', '--product', product, '--import-mode', 'merge',
                      '--import-legacy', source], env=env, input_text='MERGE\n', timeout=120)
            assert base.sql("""SET search_path=wms_business,public;
                SELECT count(*) FROM material_loan_renewals r JOIN material_loans l ON l.id=r.loan_id
                JOIN business_documents d ON d.id=l.id JOIN business_document_items i ON i.document_id=d.id
                JOIN stock_with_loans b ON b.material_id=i.material_id AND b.batch_no=i.batch_no
                    AND b.warehouse_id=i.warehouse_id AND b.location_id=i.location_id
                WHERE d.document_no='OFFLINE-LOAN' AND d.id<>1 AND r.id<>1 AND r.days=4 AND l.due_date='2026-02-15'
                AND b.quantity=97.125 AND b.loaned_quantity=3 AND b.total_quantity=100.125""", database).splitlines()[-1] == '1'
    print('PASS:', product, 'offline loan and renewal associations survive ID collisions and repeated merges')


def check_profile(product):
    database = 'wms_loan_test_' + uuid.uuid4().hex
    role = 'wms_icebeauty_business_demo'
    env = base.ENV | {
        'WMS_PG_HOST': '127.0.0.1', 'WMS_PG_PORT': base.PG_PORT,
        'WMS_PG_DATABASE': database, 'WMS_PG_USER': role, 'WMS_PG_PASSWORD': base.CREDS['app'],
        'WMS_DEMO_ADMIN_PASSWORD': '123456', 'WMS_LAN_TEST_PASSWORDS': '1',
    }
    base.sql(f'CREATE DATABASE {database} OWNER {role}')
    try:
        for flag in ('--init-lan-empty', '--init-business'):
            base.run([base.BUILD / 'WmsServer.exe', '--product', product, flag], env=env)
        base.sql("""SET search_path=wms_business,public;
            INSERT INTO warehouses(id,code,name) VALUES(50,'W','Warehouse');
            INSERT INTO locations(id,warehouse_id,code) VALUES(51,50,'L');
            INSERT INTO materials(id,code,name,unit,require_batch) VALUES(52,'LOAN-M','Loan test','pcs',1);
            INSERT INTO users(role_id,username,display_name,password_hash)
            SELECT r.id,'viewer','Reader',u.password_hash FROM users u,roles r
            WHERE u.username='admin' AND r.code='PRODUCTION';""", database)
        with running(env, product) as port:
            def login(username):
                code, data = base.api(port, '/api/v2/login', {
                    'username': username, 'password': '123456', 'product': product})
                assert code == 200, data
                return data['token']

            admin, viewer = login('admin'), login('viewer')

            def rpc(method, arguments, *, token=admin, request_id=None, error=False):
                code, reply = base.api(port, '/api/v2/data', {
                    'kind': 'rpc', 'method': 'InventoryService.' + method, 'arguments': arguments,
                    'requestId': request_id or str(uuid.uuid4())}, token)
                if token == viewer and error:
                    assert code == 403, reply
                else:
                    assert code == 200 and ('error' in reply) == error, reply
                return reply

            def check_stock(expected):
                code, stock = base.api(port, '/stock?q=LOAN-M')
                assert code == 200, stock
                by_batch = {row['batch']: tuple(float(row[field]) for field in
                            ('quantity', 'loanedQuantity', 'totalQuantity')) for row in stock['items']}
                assert by_batch == expected, by_batch

            line = {'materialId': '52', 'warehouseId': '50', 'locationId': '51', 'batchNo': 'A', 'quantity': 10}
            date = '2026-01-02'
            rpc('postStockDocument', {'inbound': True, 'request': {
                'documentType': 'QTRK', 'documentDate': date, 'submissionToken': str(uuid.uuid4()),
                'lines': [line, line | {'batchNo': 'B', 'quantity': 1}]}})
            loan = line | {'quantity': 3, 'documentDate': date, 'dueDate': '2026-01-03',
                'department': 'Lab', 'borrower': 'Borrower', 'reason': 'test',
                'notes': 'profile loan', 'submissionToken': str(uuid.uuid4())}
            rpc('postMaterialLoan', {'request': loan}, token=viewer, error=True)
            rid = str(uuid.uuid4())
            opened = rpc('postMaterialLoan', {'request': loan}, request_id=rid)
            assert opened == rpc('postMaterialLoan', {'request': loan}, request_id=rid)
            rpc('postMaterialLoan', {'request': loan}, error=True)
            loan_id = opened['postedDocument']['documentId']
            rpc('postMaterialLoan', {'request': loan | {'quantity': 8, 'submissionToken': str(uuid.uuid4())}},
                error=True)
            rpc('postMaterialLoan', {'request': loan | {'batchNo': 'B', 'quantity': 1, 'submissionToken': str(uuid.uuid4())}})
            check_stock({'A': (7,3,10), 'B': (0,1,1)})
            renew = {'loanId': loan_id, 'days': 5, 'submissionToken': str(uuid.uuid4())}
            rpc('renewMaterialLoan', renew, token=viewer, error=True)
            rid = str(uuid.uuid4())
            renewed = rpc('renewMaterialLoan', renew, request_id=rid)
            assert renewed == rpc('renewMaterialLoan', renew, request_id=rid)
            rpc('renewMaterialLoan', renew, error=True)
            assert base.sql(f'SELECT due_date FROM wms_business.material_loans WHERE id={int(loan_id)}',
                            database) == '2026-01-08'
            args = {'loanId': loan_id, 'returner': 'Colleague', 'returnedAt': '2026-01-07T09:10:00.000'}
            rpc('returnMaterialLoan', args, token=viewer, error=True)
            rid = str(uuid.uuid4())
            closed = rpc('returnMaterialLoan', args, request_id=rid)
            assert closed == rpc('returnMaterialLoan', args, request_id=rid)
            rpc('returnMaterialLoan', args, error=True)
            rpc('renewMaterialLoan', renew | {'submissionToken': str(uuid.uuid4())}, error=True)
            check_stock({'A': (10,0,10), 'B': (0,1,1)})
            assert base.sql("SELECT count(*) FROM wms_business.inventory_ledger "
                            "WHERE business_type='MATERIAL_LOAN_RETURN'", database) == '1'
            print('PASS:', product, 'loan lifecycle, permissions, retries and public available/loaned/total stock')
        check_legacy_loan(product, database, env)
    finally:
        base.sql(f'DROP DATABASE {database} WITH (FORCE)')


if __name__ == '__main__':
    for profile in ('ICE_BEAUTY', 'MEI_JING_LING'):
        check_profile(profile)
