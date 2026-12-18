// Run with Node 20+ and Playwright. Set WMS_TEST_BROWSER to use an installed Chromium.
// Intercept both products so this test can change permissions without a live database.
const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const { chromium } = require('playwright');
const html = readFileSync(join(__dirname, '../resources/web/inventory.html'), 'utf8');
const stock = {key:'stock', name:'库存查询', group:'库存管理', filters:['q','category','module','warehouse','location'],
  view:true, detail:true, export:true};
const ledger = {...stock, key:'ledger', name:'库存流水', filters:['q','from','to','material','batch','warehouse','location']};
const materials = {...stock, key:'materials', name:'物料档案', group:'基础资料', filters:['q','material','status'], export:false};
const inbound = {...stock, key:'inbound', name:'入库记录', group:'出入库', filters:['q','from','to','number','status','supplier']};
const statistics = {...stock, key:'statistics', name:'出入库统计', group:'追溯与统计', filters:['q','year','month','material']};
const forms = {...stock, key:'forms', name:'历史表单', group:'表单与附件', filters:['q','from','to','number','status']};
const attachments = {...forms, key:'attachments', name:'附件查看'};
const loans = {...inbound, key:'loans', name:'借料管理', group:'生产与借料', detail:false, filters:['q','from','to','number','status']};
const dimensions = {
  categories:[{id:'5', label:'电子元件'}], modules:[{id:'9', label:'外壳', product:'MJ6'}],
  warehouses:[{id:'1', label:'甲仓'}, {id:'2', label:'乙仓'}],
  locations:[{id:'3', label:'A-01', warehouse:'1'}, {id:'4', label:'B-01', warehouse:'2'}]
};

async function run(browser) {
  const page = await browser.newPage({viewport:{width:1366,height:768}});
  page.setDefaultTimeout(7000);
  const requests = [], errors = [];
  page.on('pageerror', error => errors.push(error.message));
  let modules = [stock,ledger,inbound,{...stock,key:'audit',name:'操作日志',view:false}];
  let version = 1, denied = false, late;
  await page.route('**/*', route => {
    const {port,pathname,searchParams} = new URL(route.request().url());
    const params = Object.fromEntries(searchParams);
    const {key,id,offset} = params;
    requests.push({port,path:pathname,params,method:route.request().method()});
    if (pathname === '/') return route.fulfill({contentType:'text/html; charset=utf-8',
      body:html.replaceAll('{{brand}}',port==='18080'?'冰美肌':'美鲸灵')});
    if (pathname === '/web/menu') return route.fulfill({json:{version:String(version),modules:port==='18080'?modules:[inbound]}});
    if (pathname === '/stock/filters') return route.fulfill({json:dimensions});
    if (pathname === '/stock') return route.fulfill({json:{items:[],pageSize:40,hasMore:false}});
    if (pathname === '/web/file' && key === 'materials') return route.fulfill({contentType:'image/gif',
      body:Buffer.from('R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==','base64')});
    if (pathname === '/web/file') return route.fulfill({contentType:'application/pdf',
      headers:{'Content-Disposition':'attachment; filename="form-01.pdf"'},body:'form'});
    if (pathname === '/web/export') {
      if (denied) return route.fulfill({status:403,json:{error:'无导出权限'}});
      return route.fulfill({contentType:'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet',
        headers:{'Content-Disposition':"attachment; filename*=UTF-8''%E5%BA%93%E5%AD%98.xlsx"}, body:'workbook'});
    }
    if (!['/web/list','/web/detail'].includes(pathname)) return route.fulfill({status:404});
    if (params.q === 'delay') { late = route; return; }
    const result = (...tables) => route.fulfill({json:{tables,hasMore:offset==='0',pageSize:40,fetchedAt:'2026-12-15T04:05:30Z'}});
    if (key === 'forms') return result({name:'历史表单',headers:['表单类型'],rows:[['送货单']],
      meta:[id ? {id:'f11',file:'/web/file?key=attachments&id=77'} : {id:'f11'}]});
    if (key === 'materials') return result({name:'物料档案',headers:['物料名称'],rows:[['电阻']],
      meta:[id ? {id:'22',image:'/web/file?key=materials&id=22'} : {id:'22'}]});
    if (key === 'statistics') return result({name:'统计',headers:['月份','入库数量'],rows:[['2026-12',99]]});
    if (key === 'loans') return result({name:'单据汇总',headers:['借料单号','状态'],rows:[['LOAN-008','借出未还']],meta:[{id:'88'}]});
    if (key === 'stock' && id) return result({name:'库存明细',headers:['物料','批次'],rows:[['电阻','006']],
      meta:[{links:[{label:'库存流水',key:'ledger',filters:{stockId:'41'}}]}]});
    if (key === 'stock') return result({name:'库存查询',
      headers:['物料编码','物料名称','规格型号','仓库','库位','库存批次','在库可用','借出未还','库存合计','单位','物料分类','工艺模块','库位名称'],
      rows:[[offset==='0'?'00123':'00163','电阻 <AI>','150Ω ±5%','甲仓','A-01','006','7.125000','2.875000','10.000000','件','电子元件','未分模块','元件架']],
      meta:[{id:'001', links:[{label:'查看日志',key:'audit',id:'100'}]}]});
    if (key === 'ledger') return result({name:'库存流水',headers:['业务时间','单号','入库数量'],
      rows:[['2026-11-16','R-001',10]],meta:[{links:[{label:'查看原单',key:'inbound',id:'01'}]}]});
    if (id) return result({name:'单据汇总',headers:['入库单号','状态'],rows:[['R-001','部分撤销']]},
      {name:'物料明细',headers:['物料','数量'],rows:[['电阻',7],['电容',0]]});
    return result({name:'入库记录',headers:['业务日期','单据编号','状态'],rows:[['2026-11-16','IN-009','正常']],meta:[{id:'9'}]});
  });
  const button = name => page.getByRole('button',{name,exact:true});
  const visible = text => page.getByText(text,{exact:true}).first().waitFor();
  const last = path => requests.findLast(r=>r.path===path)?.params;
  const focus = () => page.evaluate(() => dispatchEvent(new Event('focus')));
  const fits = async () => assert(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth));

  await page.goto('http://wms.test:18080/');
  await page.waitForFunction(() => document.body.innerText.includes('00123') || document.body.innerText.includes('当前没有在库物料'));
  assert(last('/web/menu'), 'The public page must load product permissions before listing inventory');
  assert.deepEqual(last('/web/list'),{key:'stock',offset:'0'});
  assert(!await page.getByText('操作日志').count());
  assert(!await page.getByText('查看日志').count());
  await visible('电阻 <AI>');
  await visible('A-01 · 元件架');
  await visible('7.125 件');
  await visible('10 件');
  await fits();
  await page.locator('#term').fill('A + 01');
  await page.locator('#module').selectOption('none');
  await page.locator('#warehouse').selectOption('1');
  assert.equal(await page.locator('#location option').count(),2);
  await page.locator('#location').selectOption('3');
  await button('下一页').click();
  await visible('00163');
  const filters = {key:'stock',q:'A + 01',module:'none',warehouse:'1',location:'3'};
  assert.deepEqual(last('/web/list'),{...filters,offset:'40'});
  const download = page.waitForEvent('download');
  await button('导出筛选结果').click();
  assert.equal((await download).suggestedFilename(),'库存.xlsx');
  assert.deepEqual(last('/web/export'),filters);

  await button('详情').first().click();
  await page.locator('main').getByRole('button',{name:'库存流水'}).click();
  await visible('R-001');
  assert.deepEqual(last('/web/list'),{key:'ledger',stockId:'41',offset:'0'});
  await page.locator('#term').fill('出入库');
  await Promise.all([page.waitForResponse(r => r.url().includes('/web/list') && r.url().includes('stockId=41')),
    page.locator('#term').press('Enter')]);
  assert.equal(last('/web/list').stockId,'41');
  await button('查看原单').click();
  await visible('电容');
  await visible('部分撤销');
  assert.deepEqual(last('/web/detail'),{key:'inbound',id:'01'});
  const single = page.waitForEvent('download');
  await button('导出本单').click();
  await single;
  assert.deepEqual(last('/web/export'),{key:'inbound',id:'01'});
  await page.goBack();
  await visible('R-001');
  await page.goBack();
  await button('返回').click();
  await visible('00163');
  assert.deepEqual(last('/web/list'),{...filters,offset:'40'});
  assert.equal(await page.locator('#term').inputValue(),'A + 01');

  await button('详情').first().click();
  await page.locator('main').getByRole('button',{name:'库存流水'}).waitFor();
  modules = [{...stock,detail:false},inbound];
  version++;
  await focus();
  await visible('00123');
  assert.equal(await button('库存流水').count(),0);
  assert.equal(await button('详情').count(),0);
  denied = true;
  await button('导出筛选结果').click();
  await page.getByText(/无导出权限|权限已变更/).first().waitFor();
  modules = [{...inbound,detail:false},forms,attachments,statistics,materials,loans];
  denied = false;
  version++;
  await focus();
  await visible('IN-009');
  assert.equal(await button('详情').count(),0);
  const summary = page.waitForEvent('download');
  await button('导出本单').click();
  await summary;
  assert.deepEqual(last('/web/export'),{key:'inbound',id:'9'});
  await button('借料管理').click();
  await visible('LOAN-008');
  assert.equal(await button('详情').count(),0);
  assert(await button('导出本单').isVisible(),'Allow a single loan summary when its detail fields are disabled');
  await Promise.all([page.waitForEvent('download'),button('导出本单').click()]);
  assert.deepEqual(last('/web/export'),{key:'loans',id:'88'});
  await button('历史表单').click();
  await button('详情').click();
  const original = page.waitForEvent('download');
  await button('下载原件').click();
  assert.equal((await original).suggestedFilename(),'form-01.pdf');
  assert.deepEqual(last('/web/file'),{key:'attachments',id:'77'});
  modules = [{...attachments,export:false},forms,statistics,materials];
  version++;
  await focus();
  await button('详情').click();
  await visible('送货单');
  assert.equal(await button('下载原件').count(),0);
  await button('物料档案').click();
  await button('详情').click();
  await page.waitForFunction(() => document.images[0]?.naturalWidth === 1);
  assert.deepEqual(last('/web/file'),{key:'materials',id:'22'});
  await button('出入库统计').click();
  await visible('2026-12');
  await page.locator('#year').fill('2026');
  await page.locator('#month').selectOption('12');
  await button('查询').click();
  await visible('2026-12');
  assert.deepEqual(last('/web/list'),{key:'statistics',year:'2026',month:'12',offset:'0'});

  // A slow response must not populate another module after a permissions change.
  await page.locator('#term').fill('delay');
  const pending = page.waitForRequest(r=>r.url().includes('q=delay'));
  await button('查询').click();
  await pending;
  modules = [{...inbound,export:false}];
  version++;
  await focus();
  await visible('IN-009');
  await late.fulfill({json:{tables:[{name:'过期统计',headers:['物料'],rows:[['旧记录']]}]}});
  await page.evaluate(()=>new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(r))));
  assert.equal(await page.getByText('旧记录').count(),0);
  assert(!await page.getByText('导出筛选结果').isVisible());
  await page.setViewportSize({width:360,height:780});
  await fits();
  await button('菜单').click();
  await button('入库记录').waitFor();
  await page.keyboard.press('Escape');
  await button('筛选').click();
  await page.locator('#from').fill('2026-12-10');
  await page.locator('#to').fill('2026-12-01');
  await button('查询').click();
  await page.getByRole('alert').waitFor();
  assert.deepEqual(last('/web/list'),{key:'inbound',offset:'0'});
  await page.locator('#from').fill('2026-11-10');
  await page.locator('#status').fill('部分撤销');
  await button('查询').click();
  await visible('IN-009');
  assert.deepEqual(last('/web/list'),{key:'inbound',offset:'0',from:'2026-11-10',to:'2026-12-01',status:'部分撤销'});
  await fits();
  modules = [];
  version++;
  await focus();
  await visible('当前系统暂未开放查询');
  assert.equal(await page.getByText('IN-009').count(),0);
  await page.getByRole('link',{name:'美鲸灵'}).click();
  await visible('IN-009');
  assert.equal(new URL(page.url()).port,'18081');
  assert.deepEqual(last('/web/list'),{key:'inbound',offset:'0'});
  await fits();
  assert.deepEqual(errors,[]);
  assert(requests.every(r=>r.method==='GET'));
  console.log('PASS: inventory filters, export scope, trace links, history, permissions, mobile layout, product isolation');
}

(async () => {
  const browser = await chromium.launch({executablePath:process.env.WMS_TEST_BROWSER});
  try { await run(browser); }
  finally { await browser.close(); }
})().catch(error=>{console.error(error);process.exitCode=1;});
