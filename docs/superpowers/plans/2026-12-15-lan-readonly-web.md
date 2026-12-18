# 局域网只读网页实施计划

> 已完成本地集成与外发包验证。现场升级须在安装主机上进行。

**目标**　两套系统从现有库存入口免登录查询、追溯和导出，管理员按产品和模块授权。

**架构**　Qt 6.5 桌面管理员管理 PostgreSQL 中的独立配置。WmsServer 内嵌 HTML，按权限提供固定的只读查询及 Excel 工作簿。业务数据和桌面登录沿用现有服务。

**设计**　[选定方案](../specs/2026-12-15-lan-readonly-web-design.md)

## 约束和复核重点

保留原有两个端口与库存接口。隔离测试库覆盖存量升级、权限收回后的旧链接、分行筛选、跨月撤销、双产品数据及权限隔离。保留工作区已有业务修改，分文件集成。使用当前分支和独立测试库，避免遗漏尚未提交的业务功能。

## 任务

- [x] 在 tests/web_integration.py 建立临时库回归。先验证旧后台缺少 /web/menu。覆盖 20 个模块、详情、关联权限、双表 Excel、分页及只读操作。
- [x] 在 src/server/WebPermissions.cpp、src/server/BusinessApi.cpp 和 src/ui/pages/SystemSettingsPage.cpp 增加 20 行三项权限、版本校验、管理员写权限及初始化。测试默认 18 项开启、非管理员拒绝、冲突重载和旧库存入口权限收回。
- [x] 在 src/server/WebData.h、WebDocuments.cpp、WebCatalog.cpp 和 WebApi.cpp 实现参数化列表和详情。统一用 WebRequest、WebResult 传递筛选条件与表格。测试同一行匹配、状态、库存、追溯、历史文件权限及跨月撤销。
- [x] 扩展 resources/web/inventory.html，从 /web/menu、/web/list、/web/detail、/web/export、/web/file 读取数据。浏览器核对电脑与手机、切换品牌、权限变更、筛选和返回。
- [x] 接入 XlsxExporter 与独立导出连接。验证导出全页、按单工作簿、只允许汇总、禁用下载与关闭详情后的内容。
- [x] 构建 WmsServer 和两套联网客户端，运行隔离库网页回归及现有业务集成。更新发布说明，执行 scripts/package-windows.ps1 并核验 dist/WMS仓库系统.zip。

## 交付验证

- 在隔离 PostgreSQL 测试库里检查 20 个模块的五种权限组合。管理员配置在重启后保留，读取失败时停止公开查询。
- 在 Chrome 中实际操作库存、关联流水、原单和 Excel 下载，核对同一单据中的两行数据。另用模拟权限的浏览器测试覆盖电脑、手机和产品切换。
- 在中文路径解压正式 ZIP，以精简系统环境分别启动冰美肌、美鲸灵。验证新库初始化、匿名网页、库存、Excel 导出和桌面登录接口。
- 可运行 `tests/web_integration.py` 做网页回归。设置 `WMS_TEST_WEB=1` 后，`tests/business_integration.py` 也会对两套产品的业务样本执行网页验证。测试使用单独创建的临时数据库。
