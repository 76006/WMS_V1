"""Check the embedded web page against a disposable business database."""
import io
import json
import secrets
import socket
import subprocess
import time
import urllib.error
import urllib.parse
import uuid
import zipfile
import xml.etree.ElementTree as ET

import lan_integration as base


def workbook(raw):
    with zipfile.ZipFile(io.BytesIO(raw)) as book:
        names = [s.attrib['name'] for s in ET.fromstring(book.read('xl/workbook.xml')).findall('.//{*}sheet')]
        return {name: ET.fromstring(book.read(f'xl/worksheets/sheet{i}.xml')).findall('.//{*}row')
                for i, name in enumerate(names, 1)}


def verify_web(port, rpc, viewer, db_name, issue_id=None):
    def read(path, expected=200, **params):
        url = f'http://127.0.0.1:{port}{path}?' + urllib.parse.urlencode(params)
        try:
            response = base.HTTP.open(url, timeout=50)
        except urllib.error.HTTPError as exc:
            response = exc
        with response:
            raw = response.read()
            assert response.status == expected, (path, params, response.status, raw[:240])
            if response.headers.get_content_type() == 'application/json':
                return json.loads(raw)
            return raw

    def check_modules(menu):
        for item in menu['modules']:
            key = item['key']
            page = read('/web/list', key=key, year='2026') if key == 'statistics' else read('/web/list', key=key)
            assert page['tables'][0]['headers'], key
            table = page['tables'][0]
            for meta in table['meta'][:2]:
                if meta.get('id'):
                    assert read('/web/detail', key=key, id=meta['id'])['tables'], key
            if table['rows']:
                opts = {'year':'2026'} if key == 'statistics' else {}
                assert workbook(read('/web/export', key=key, **opts)), key

    before = read('/web/menu')
    assert len(before['modules']) == 20
    assert {m['key'] for m in before['modules'] if not m['view']} == {'attachments', 'audit'}
    flags = {m['key']:{f:m[f] for f in ('view','detail','export')} for m in before['modules']}
    version = before['version']

    def save():
        nonlocal version
        args = {'version': version, 'permissions': flags}
        reply = rpc('WebPermissions.save', args)
        version = reply['version']
        assert read('/web/menu')['version'] == version
        assert 'error' in rpc('WebPermissions.save', args, allow_error=True)

    assert 'error' in rpc('WebPermissions.save', {'version':version, 'permissions':flags},
                          session=viewer, allow_error=True)
    assert rpc('WebPermissions.read', {}) == before
    assert 'error' in rpc('WebPermissions.read', {}, session=viewer, allow_error=True)
    assert 'error' in rpc('WebPermissions.save', {'version': version, 'permissions':{}}, allow_error=True)
    assert read('/web/menu') == before
    read('/web/list', 403, key='audit')
    read('/web/list', 403, key='attachments')
    read('/web/list', 400, key='stock', offset=-1)
    assert not read('/web/list', key='stock', q='%')['tables'][0]['rows']
    for key in flags:
        flags[key] = dict(view=True, detail=True, export=True)
    save()
    snapshot = """SELECT count(*),sum(quantity),sum(reversed_quantity),
                  (SELECT count(*) FROM wms_business.inventory_ledger),
                  (SELECT sum(quantity) FROM wms_business.stock_balances),
                  (SELECT sum(current_sequence) FROM wms_business.number_rules),
                  (SELECT count(*) FROM wms_business.attachments),
                  (SELECT count(*) FROM wms_business.document_forms)
                  FROM wms_business.business_document_items"""
    balances = base.sql(snapshot, db_name)
    check_modules(read('/web/menu'))
    read('/web/list', key='statistics', year='2026', month='11')
    overview = workbook(read('/web/export', key='inbound', q='TEST-RAW'))
    assert list(overview) == ['单据汇总', '物料明细']
    invoice = read('/web/list', key='inbound', material='TEST-RAW')['tables'][0]
    first_id = invoice['meta'][0]['id']
    assert base.sql(snapshot, db_name) == balances
    if db_name.startswith('wms_web_test_'):
        stock = read('/web/list', key='stock', q='00001')['tables'][0]
        selection = next(x for x in stock['meta'][0]['links'] if x['key'] == 'ledger')['filters']
        assert selection == {'stockId':stock['meta'][0]['id']}
        movements = read('/web/list', key='ledger', **selection)['tables'][0]
        assert len(movements['rows']) == 2
        assert read('/web/list', key='ledger', **selection, **{'from':'2026-12-01'})['tables'][0]['rows']
        detail = read('/web/detail', key='inbound', id=first_id)['tables']
        line = dict(zip(detail[1]['headers'], detail[1]['rows'][0]))
        assert [line[k] for k in ('原单数量','累计撤销量','撤销后数量')] == [5,2,3]
        doc_link = next(x for x in detail[0]['meta'][0]['links'] if x['key']=='ledger')
        assert len(read('/web/list', key='ledger', **doc_link['filters'])['tables'][0]['rows']) == 2
        assert len(overview['物料明细']) == 3
        filtered = workbook(read('/web/export', key='inbound', batch='00001'))
        assert len(filtered['物料明细']) == 2
        assert '00001' in ''.join(filtered['物料明细'][1].itertext())
        assert len(workbook(read('/web/export', key='inbound', id=first_id))['物料明细']) == 3
        assert read('/web/list', key='stock')['hasMore']
        assert len(read('/web/list', key='stock', offset=40)['tables'][0]['rows']) == 5
        assert len(workbook(read('/web/export', key='stock'))['库存查询']) == 46
        assert not read('/web/list', key='inbound', batch='00001', location='QA02')['tables'][0]['rows']
        assert read('/web/list', key='inbound', batch='00002', location='QA02')['tables'][0]['rows']
        base.sql("UPDATE wms_business.materials SET notes=repeat('X',32768) WHERE code='TEST-RAW'", db_name)
        assert 'Excel' in read('/web/export', 413, key='materials')['error']
        base.sql("UPDATE wms_business.materials SET notes='' WHERE code='TEST-RAW'", db_name)
    else:
        def check_issue(include_return):
            rows = read('/web/detail', key='issue', id=issue_id)['tables'][1]
            line = dict(zip(rows['headers'], rows['rows'][0]))
            assert [line[x] for x in ('原单数量','累计撤销量','撤销后数量')] == [10,8,2]
            assert ('累计退料数量' in line) == include_return

        check_issue(True)
        sale_id = read('/web/list', key='shipment')['tables'][0]['meta'][0]['id']
        flags['returns']['detail'] = False
        flags['outbound']['export'] = False
        save()
        check_issue(False)
        assert '物料明细' not in workbook(read('/web/export', key='shipment', id=sale_id))
        read('/web/export', 403, key='shipment', material='TEST-SN')
        flags['outbound'] = dict(view=False, detail=False, export=False)
        save()
        shipping = read('/web/detail', key='shipment', id=sale_id)['tables']
        assert len(shipping) == 1 and '收货地址' in shipping[0]['headers']
        assert '单号' not in shipping[0]['headers'] and '测试目的地' in shipping[0]['rows'][0]
        assert not read('/web/list', key='shipment', q='TEST-SN')['tables'][0]['rows']
        read('/web/list', 400, key='shipment', material='TEST-SN')
        flags['outbound'] = dict(view=True, detail=True, export=True)
        flags['shipment']['export'] = False
        save()
        result = workbook(read('/web/export', key='outbound', id=sale_id))
        assert '收货地址' not in ''.join(result['单据汇总'][0].itertext())
        flags['shipment']['detail'] = False
        save()
        assert '收货地址' not in read('/web/detail', key='outbound', id=sale_id)['tables'][0]['headers']
        assert not read('/web/list', key='outbound', q='测试目的地')['tables'][0]['rows']
    flags['inbound']['detail'] = False
    flags['stock']['export'] = False
    save()
    assert list(workbook(read('/web/export', key='inbound'))) == ['单据汇总']
    assert list(workbook(read('/web/export', key='inbound', id=first_id))) == ['单据汇总']
    assert not read('/web/list', key='inbound', q='TEST-RAW')['tables'][0]['rows']
    read('/web/detail', 403, key='inbound', id=1)
    read('/web/export', 403, key='stock')
    read('/web/export', 403, key='ledger', stockId=1)
    flags['stock'] = dict(view=False, detail=False, export=False)
    save()
    for route in ('/stock', '/stock/filters', '/web/list', '/web/export'):
        read(route, 403, key='stock')
    read('/web/list', 403, key='ledger', stockId=1)
    material_list = read('/web/list', key='materials')['tables'][0]
    assert '库存合计' not in material_list['headers']
    if db_name.startswith('wms_web_test_'):
        for can_detail, can_export in [(True, False), (False, True), (False, False)]:
            for key in flags:
                flags[key] = dict(view=True, detail=can_detail, export=can_export)
            save()
            for key in flags:
                table = read('/web/list', key=key)['tables'][0]
                if not can_detail:
                    read('/web/detail', 403, key=key, id='1')
                    assert all(set(m) <= {'id'} for m in table['meta'])
                if not can_export:
                    read('/web/export', 403, key=key)
                elif table['rows']:
                    book = workbook(read('/web/export', key=key))
                    assert len(book) == 1 and len(next(iter(book.values()))[0]) == len(table['headers'])
        base.expect(True, 'all modules respect independent view, detail and export switches')
    for key in flags:
        flags[key] = dict(view=False, detail=False, export=False)
    save()
    for key in flags:
        read('/web/list', 403, key=key)
        read('/web/detail', 403, key=key, id=1)
        read('/web/export', 403, key=key)
    flags['stock'] = dict(view=True, detail=True, export=True)
    save()
    assert read('/stock')['items']
    base.expect(True, 'web modules, workbooks, live revocation, stale and unauthorized admin changes')


def main():
    name = 'wms_web_test_' + uuid.uuid4().hex
    owner = base.sql("SELECT rolname FROM pg_roles WHERE rolname IN "
                     "('wms_icebeauty_business_demo','wms_icebeauty_demo') ORDER BY rolname LIMIT 1")
    assert owner
    password = secrets.token_hex(24)
    server = base.BUILD / 'WmsServer.exe'
    env = base.ENV | dict(WMS_PG_HOST='127.0.0.1', WMS_PG_PORT=base.PG_PORT, WMS_PG_DATABASE=name,
                          WMS_PG_USER=owner, WMS_PG_PASSWORD=base.CREDS['app'], WMS_DEMO_ADMIN_PASSWORD=password)
    base.sql(f'CREATE DATABASE {name} OWNER {owner}')
    process = None
    try:
        for flag in ('--init-lan-empty', '--init-business'):
            base.run([server, flag], env=env)
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        def start():
            nonlocal process
            process = subprocess.Popen([server, '--port', str(port)], env=env, creationflags=base.FLAGS)
            for _ in range(100):
                try:
                    if base.api(port, '/health')[0] == 200:
                        return
                except OSError:
                    time.sleep(.1)
            raise RuntimeError('Web server did not start')

        start()
        with base.HTTP.open(f'http://127.0.0.1:{port}/web/menu') as res:
            assert len(json.load(res)['modules']) == 20
        credentials = {'username':'admin', 'password':password, 'product':'ICE_BEAUTY'}
        admin = base.api(port, '/api/v2/login', credentials)[1]['token']

        def rpc(method, args, session=admin, allow_error=False):
            data = dict(kind='rpc', method=method, arguments=args, requestId=str(uuid.uuid4()))
            status, result = base.api(port, '/api/v2/data', data, session)
            assert allow_error or (status == 200 and 'error' not in result), (method, result)
            return result

        base.sql("""SET search_path=wms_business,public;
            INSERT INTO users(username,display_name,password_hash,role_id)
                SELECT 'web_qa','QA',password_hash,(SELECT id FROM roles WHERE code='QUERY')
                FROM users WHERE username='admin';
            INSERT INTO warehouses(code,name) VALUES('WQA','QA仓库');
            INSERT INTO locations(warehouse_id,code,name) SELECT id,'QA01','QA库位' FROM warehouses WHERE code='WQA';
            INSERT INTO locations(warehouse_id,code,name) SELECT id,'QA02','第二库位' FROM warehouses WHERE code='WQA';
            INSERT INTO materials(code,name,unit,category_id) SELECT 'TEST-RAW','测试物料','件',id
                FROM material_categories WHERE code='RAW';
            INSERT INTO stock_balances(material_id,warehouse_id,location_id,batch_no,quantity)
                SELECT m.id,l.warehouse_id,l.id,'PAGE-'||n,1 FROM materials m, locations l, generate_series(1,43) n
                WHERE m.code='TEST-RAW' AND l.code='QA01';""", name)
        viewer = base.api(port, '/api/v2/login', credentials | {'username':'web_qa'})[1]['token']
        ids = base.sql("""SELECT m.id,w.id,l.id FROM wms_business.materials m,wms_business.warehouses w
            JOIN wms_business.locations l ON l.warehouse_id=w.id
            WHERE m.code='TEST-RAW' AND w.code='WQA' AND l.code='QA01'""", name).split('|')
        other = base.sql("SELECT id FROM wms_business.locations WHERE code='QA02'", name)
        line = dict(materialId=ids[0],warehouseId=ids[1],locationId=ids[2],batchNo='00001',quantity=5)
        doc = dict(documentType='QTRK',documentDate='2026-11-01',handlerName='QA',
                   submissionToken=str(uuid.uuid4()),lines=[line, line | {'batchNo':'00002','locationId':other}])
        rpc('InventoryService.postStockDocument', {'request':doc, 'inbound':True})
        item = base.sql("SELECT id FROM wms_business.business_document_items WHERE batch_no='00001'", name)
        rpc('InventoryService.reverseItem', {'request':dict(sourceItemId=item, documentDate='2026-12-01',
            quantity=2, handlerName='QA', notes='跨月部分撤销')})
        verify_web(port, rpc, viewer, name)
        saved = base.api(port, '/web/menu')[1]
        process.terminate()
        process.wait(timeout=10)
        start()
        assert base.api(port, '/web/menu') == (200, saved)
        base.sql("UPDATE wms_lan.web_permissions SET permissions='{}'::jsonb", name)
        for route in ('/web/menu', '/web/list?key=stock', '/web/export?key=stock'):
            assert base.api(port, route)[0] == 503, route
        assert base.api(port, '/stock')[0] == 403
        base.expect(True, 'restart keeps saved permissions and unreadable settings deny public requests')
    finally:
        if process:
            process.terminate()
            process.wait(timeout=10)
        base.sql(f'DROP DATABASE {name} WITH (FORCE)')


if __name__ == '__main__':
    main()
