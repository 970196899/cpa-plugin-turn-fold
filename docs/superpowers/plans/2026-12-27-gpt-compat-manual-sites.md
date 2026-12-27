# GPT 兼容改写手动站点施工方案

> **施工边界：** 本计划只适用于 `D:\cliproxyapi\cpa-plugin-turn-fold`。获准按已批准 Spec 实施，但必须先通过方案审查；施工按 Task 严格红绿验证。不得触碰 CPA 配置、192 实机、其他插件仓库、`D:\cliproxyapi\docs\spec-boundary-system-messages.md` 及本仓库同名未跟踪文件 `D:\cliproxyapi\cpa-plugin-turn-fold\docs\spec-boundary-system-messages.md`。本计划不授权 192 写入或部署。

## 目标、实证与关键接口

- **目标：** 在既有「星驰 gpt 模型兼容改写」下增加 Codex 供应商手动名单。生效条件仍为 `SourceFormat == "claude"`、CPA 解析别名后的实际模型名以 `gpt-` 开头；适用站点是既有「星驰API」前缀内置集合与手动精确身份集合的并集。名单与折叠规则、自动收录、开关和替换表独立。
- **当前事实：** 两个 `.codegraph` 目录均不存在；源码事实由仓库原生只读检索核对。当前功能已在 `/gpt-compat` 实现开关、替换表及严格 CAS 保存：`src/plugin_core.cpp:2381-2459`；运行时只按「星驰API」名前缀过滤：`src/plugin_core.cpp:1310-1332`。请求折叠后独立进行兼容改写：`:1347-1453`。注册/响应 callback 与生命周期位于 `:508-566,760-894,1672-1725`。
- `ProviderEntry::provider_key` 由 `src/provider_autodetect.cpp:2227-2234` 按 `[provider_type, provider_name, base_url, prefix]` 精确序列化；`from_api_keys_codex` 仅 v8 `api-keys.codex` 置真（`:2300-2303`）。重复 key 或跨供应商重复 `identity_digest` 置 `ambiguous`（`:2572-2588`）；`by_auth_id` 是向量，但 `StableIDGenerator::next`（`:1819-1841,2422,2562`）给重复 ID 追加序号。真实配置歧义与人工构造多 owner 是两类证据，不混用。
- **状态/API：** `src/state_store.hpp:16,35-45` 保持 schema 1，新增 `std::vector<GptCompatSite> gpt_compat_sites` 默认空，元素三个字符串 `provider_key`（原四元组串）、`provider_name`、`base_url`（经 `display_base_url`）。只在 zero-config 的 GET `/state` 增加 `gpt_compat_catalog_ready`、`providers[]` 的 `from_api_keys_codex`/`gpt_compat_selectable` 与 `gpt_compat_sites:[{provider_key,provider_name,base_url,status}]`，返回键一律 `public_provider_key`（`management.cpp:1024-1037`），不回显原键。`status=active` 仅指身份当前匹配，不承诺已选路或开关开启；否则 `invalid_provider`。PUT `/gpt-compat` 接受 `{ui_revision,gpt_compat_sites:[公共键字符串]}`；可同存原开关/替换表，缺某字段不改该字段。
- **名单保存决策：** 空数组合法；重复键、未知键、非 v8 Codex 键、零凭据、无效身份、新增歧义键均拒绝。目录暂停/未就绪时不得把目录缓存中的供应商当成当前可添加候选；旧失效项仍以快照显示，可原样保留或移除，只有目录就绪且身份精确匹配后才能新增。目录已消失、被改名或变为歧义的既有名单项，可凭完整已保存键与快照原样保留，状态显示失效；不能借同名/同地址新项重绑。供应商恢复原完整身份键后重新激活。
- **错误语义必须区分：** UI `ui_revision` 过期是拒绝过期页面写入并返回当前状态，不自行置 `disk_conflict_`；CAS 磁盘版本冲突沿现有逻辑置 `disk_conflict_` 并阻止名单写入/手动名单新匹配，不把内存旧名单描述为仍在运行，目录刷新不能悄悄解除该保护；仅显式现有状态恢复路径可处理冲突。普通原位写盘失败未改变磁盘/内存名单，原先运行名单仍有效。已落盘但换库交接失败是另一个已有结果：服务端可能返回 500 且状态已包含新名单与 `handover_unconfirmed`，不能冒称回滚成功；UI 必须采用完整错误响应中的服务端状态并显示其恢复警告，缺完整状态时提示重新读取。
- **请求交错决策：** 兼容名单单独保存不会更改折叠规则、折叠参数或认证目录，因此只名单变动不得重建折叠快照、推进请求 generation 或使已开始折叠的 RequestID 失效。与开关/替换表同次提交仍遵循既有路径，不借本工单改变其行为。只有未达到折叠阈值的请求可用请求体逐字节透传作为断言；已达到阈值但不适用兼容改写的请求仍照现有规则折叠。
- **运行时决策：** 手动项仅在当前目录 `catalog_ready_`、无 `disk_conflict_`、唯一 `by_auth_id` owner、非歧义 v8 Codex 供应商、原始 `provider_key` 与已保存键逐字相等且实际模型解析唯一为 `gpt-*` 时改写；catalog 暂停时旧缓存不算有效目录。既有内置星驰匹配条件和折叠匹配范围不变。名称/地址快照只用于显示。未入名单但已配置折叠的站点仍按原规则折叠，不执行兼容改写。
- **生命周期验收决策：** 保存名单→新建/重启 `PluginCore` 并等待目录有限步数就绪→GET 复读→该名单供应商新请求实际改写，是一条完整正向闭环。供应商改名、删除、同名异址或只改 prefix 均保留旧身份快照并失效；它可随其他名单变更原样保存，恢复原身份后复活；手动移除后即使原供应商恢复也不再匹配。对 auth ID 多 owner，测试分成真实 YAML 能构造的目录歧义和人工合成 ProviderCatalog 的纯匹配入口边界；每个合成断言先验证 owner 列表确有两个不同 index，不声称该状态可由当前解析器自然产生。
- **版本决策：** `0.6.0` → `0.7.0`（`src/plugin_core.cpp:514`、`src/panel_html.hpp:10`、`build.ps1:42`、`README.md:1,41`、`tests/test_main.cpp:1772,2330,2332,2428,7704`）；`README.md:22-23` 同步名单、范围、失效和折叠独立性。插件 schema 7、状态 schema 1 与插件 ID 不变；`registry.json` 无版本字段，不改。
- **执行约束：** 依 `D:\cliproxyapi\docs\spec-xingchi-gpt-compat-manual-sites.md:9-33` 和 `D:\cliproxyapi\docs\spec-xingchi-gpt-compat.md:10-19`。每 Task 的 RED/GREEN 均由 tester 隔离运行（Windows PowerShell 5.1，独占新输出目录）；只扩展 `tests/test_main.cpp` 已注册用例（`:8317-8319,8343`），`CHECK` 失败不终止（`:107-128`），缺字段先断言再保护性返回，禁止崩溃、编译错误、未注册或缺 DLL 冒充 RED。测试轮询限 `max_steps=200`，耗尽 `CHECK(false)` 并退出；实际产品不新增超时或限额。

## Task 1：状态持久化与严格名单保存

**Files**
- `D:\cliproxyapi\cpa-plugin-turn-fold\src\state_store.hpp`、`src\state_store.cpp`
- `D:\cliproxyapi\cpa-plugin-turn-fold\src\management.hpp`、`src\management.cpp`
- `D:\cliproxyapi\cpa-plugin-turn-fold\src\plugin_core.cpp`
- `D:\cliproxyapi\cpa-plugin-turn-fold\tests\test_main.cpp`

**前序接口与范围：** 复用 `management_call`（测试 :3580）、`ZeroConfigFixture`（:5809）、零配置 `/state` 和 `/gpt-compat`（`src/plugin_core.cpp:1534-1545,2052,2381`）及插件状态文件 CAS。不改共享 `management_state()` 输出（legacy/zero 调用点 :1478,2079）、路由注册、恢复或折叠状态机。

1. **写失败测试：** 扩展已注册 `test_gpt_compat_settings_persistence_and_failure`（:6539），此步只通过已有 JSON、管理 RPC、磁盘接口断言，不引用未实现的 C++ 成员。手动命中请求断言留 Task 2。
   - 在 `serialize_persisted_state` 的 JSON 中填入一条真实四元组键及快照，反序列化再序列化逐项相等；缺字段的 schema 1 及默认态输出 `[]`，原 rules/records/阈值保留；非数组、坏四元组、非 Codex、重复原键、非字符串快照均 `CHECK(!deserialize_persisted_state(...))`。
   - 用真实 YAML 建 KeyRuo、OmniAi、星驰、零凭据及歧义组；混合家族按名称和地址定位，根级旧 `codex-api-key` 用独立 fixture。GET 断言来源标记、有效 KeyRuo 可选而旧来源/非 Codex/歧义/零凭据均 `gpt_compat_selectable=false`；PUT KeyRuo 200，复读原始磁盘 key 等于 `ProviderEntry.provider_key`、GET 等于 `public_provider_key`，名称与脱敏地址一致。用含合成 userinfo、query、fragment 的地址检查名单回包不泄露这些标记或原始键。再分别提交空串、未知/重复键、非 Codex、根级旧 Codex、零凭据、歧义、非字符串、伪造快照对象，含一组同时修改开关/替换表的无效名单。每次 `CHECK_EQ(r.status,400)` 且 GET 的三项设置/`ui_revision`、磁盘版本/内容均不变；合法 `[]` 仅清手动名单。
   - 保留 :6670-6678 移走文件的**读错误**测试。另建原位替换失败夹具：先成功存 KeyRuo；以 RAII 持有 `CreateFileA(path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,...,OPEN_EXISTING,...)`，不分享 DELETE。先 `load_state_file==Ok`，用相同预期版本和临时副本调 `save_state_cas`，断言 `WriteFailed` 且错误前缀 `replace_state_failed:`（`state_store.cpp:776-800,853-862`）；保持占用，真实 PUT 替换为 OmniAi，断言 502、`write_failed=true`、`disk_conflict=false`、GET/磁盘旧名单、折叠规则、UI 和磁盘版本均不变；关闭句柄后可正常保存，清理无残留。把占用及 PUT 封成此测试文件内的局部可复用夹具，Task 2 在解除占用重试前加运行断言。
   - 分开测：一次成功保存后重放旧页面版本 → 409 `stale_ui_revision` 且无磁盘冲突；外部 `save_state_cas` 推进版本并追加规则/记录，再以**当前**页面版本 PUT → 409 `disk_version_conflict`，内存不发布候选，磁盘保留外部版本和数据。
   - 纯名单保存的折叠交错：`ZeroConfigFixture(providers,{"gpt-6.3-astra"},false,false,95,40)`，第 0 组为已启用折叠的非星驰 KeyRuo；用 :6020 的事件发 before → 只存另一站 OmniAi（200、revision 前进）→ 同 ID 发 after，断言 `CHECK(gpt_compat_callback_body(out,decoded))` 且 `CHECK_EQ(decoded,expected_fold.body)`，其中 `expected_fold=fold_request_body("claude",raw95,cfg95_40)` 且 `status==Folded`。
2. **验证红灯：**
   ```powershell
   & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -TestOnly -OutputDir (Join-Path $env:TEMP 'xctf-gpt-sites-task1-red') -Case @('test_gpt_compat_settings_persistence_and_failure')
   ```
   **Expected：** 编译成功，已注册断言显示字段缺失、名单未落盘或失败路径违反约束（exit 1）；不得以编译失败或未知用例作为红灯。
3. **最小实现：**
   - `src/state_store.cpp:584,631` 序列化/反序列化上述可选数组。键须能解出恰四个字符串、类型为 `codex`、地址非空、`json_stringify` 与原键相等且不重复（允许空 prefix）；快照字段均须字符串。读取不依赖当前目录。沿用 `:483-535,751,977-1025` 的状态路径、CAS 及换库交接，不增第二套存储。
   - 在 `src/management.hpp:119`、`src/management.cpp:1016` 旁加纯函数 `bool manual_gpt_compat_site_matches(const ProviderCatalog& catalog, const std::string& provider_key, const std::string& auth_id)`。`by_key` 指向合法下标、原键逐字相等、非歧义 v8 Codex、`by_auth_id[auth_id]` 恰有同一个 owner 且该组有此凭据才为真（只读 find，空键/ID 拒绝）。GET/新增判定用此函数核实该组至少一个有效凭据；Task 2 对实际选中的凭据复用此入口。
   - `src/plugin_core.cpp:1909-1918` 暂停只撤快照，不清 `catalog_`。在 :2052、:2241-2253 各自已有 `mu_` 锁内按相同条件取 `gpt_compat_catalog_ready = catalog_ready_ && active_snapshot_ && active_snapshot_->ready && !restart_required_ && !disk_conflict_ && lifecycle_valid_ && !shutdown_requested_`。它表示目录可信，不把 `directory_status` 的交接警告误作目录失效。仅 :2079 后按 `management_state` 的同序 `providers` 行（`management.cpp:1085-1107`）补来源标记和只读 `gpt_compat_selectable`（目录可信且满足上述新增资格，供前端复用）；按保存顺序用快照输出，地址再脱敏，只有目录可信且身份有效才 active；不持 `mu_` 调 `error_resp` 或磁盘 I/O。
   - :2381-2459 在现有 `state_op_mu_`、版本检查和 `disk_conflict_` 拒绝路径下，以 `state_` 副本构造完整候选。先校验类型/重复；已存公共键只复制对应旧项，缺席即删除；新键遇目录不可用返回 409（目录未就绪），否则要求恰好一个匹配的有效供应商，失败 400。用服务器原键/名称/脱敏地址生成新项；全部字段通过后才一次 `save_state_cas`，不走 :2256 的 `commit_next` 内存兜底。保留 409/502 及 :2438-2459「CAS 已成功、原有 pending 且交接发布失败」的 500 + 新状态 + `handover_unconfirmed`。
   - :791 记录入场代次，:919-927 重建会递增 `cache_gen_`，:1294-1301 会丢弃旧代请求。仅在 :2457 对只带名单、未带开关或替换表的 PUT 跳过 `rebuild_active_snapshot_locked()`（已更新 `state_`、disk/UI 版本与交接）；不改其它路径、快照匹配和代次保护。
4. **验证绿灯：** tester 在隔离输出目录运行：
   ```powershell
   & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -OutputDir (Join-Path $env:TEMP 'xctf-gpt-sites-task1-green') -Case @('test_gpt_compat_settings_persistence_and_failure','test_state_store_cross_instance_cas_and_faults','test_management_routes_and_redaction')
   ```
   **Expected：** `ALL TESTS PASSED.` / exit 0；旧状态兼容、拒绝伪造值、原位替换失败的磁盘和内存、两类 409 以及在途折叠交错均通过。此步不以管理状态推断手动请求是否改写。

## Task 2：运行时精确命中与折叠隔离

**Files**
- `D:\cliproxyapi\cpa-plugin-turn-fold\src\plugin_core.cpp`
- `D:\cliproxyapi\cpa-plugin-turn-fold\tests\test_main.cpp`

**前序接口与范围：** 依赖 Task 1 的保存、目录可信判定和 `manual_gpt_compat_site_matches()`；复用 `resolve_selected_model()`（`src/management.cpp:767-832`）、`ProviderCatalog::by_auth_id` 和 RequestID/generation。替换表、响应别名与折叠算法不变。

1. **写失败测试：** 扩展已注册 `test_gpt_compat_request_response_rpc`（:6144）及 `test_gpt_compat_settings_persistence_and_failure`（:6539）。新增夹具明确 `ZeroConfigFixture(providers,selected,false,false,95,40)`（默认是 4/2），KeyRuo 为第一组，另有 OmniAi 与星驰。各组配相同真实模型 `gpt-6.3-astra`，别名 `route-k` 等可区分；每个请求新 ID、真实选中 auth ID、before `Model=路由别名`，after `Model=执行名`，两次 `RequestedModel` 相同。均检查 RPC 成功；低轮未命中用 `check_gpt_request_passthrough`（:6052）验证无替换 Body 或解码逐字节相同。
   - **手动回程及重启：** 空名单 KeyRuo 低轮透传，PUT 仅 KeyRuo 200，下一条 `make_gpt_compat_body()` 请求解码后 `CHECK_EQ(rewritten,json_stringify(expected))`，按 :6164-6172 独立期望核对身份、定义、choice、历史工具引用与普通正文。用 :6020、:6067 各发一组 `Stream=true/false` 的独立 before/after，确认各自产生 `tool_search`；用各自 ID 调 `response.intercept_stream_chunk`（完整 `content_block_start`）和 `response.intercept_after`（完整 message），解码工具调用 `name=="ToolSearch"`，无别名泄漏，未关联 ID 不还原。`shutdown/reset/start` 保持同一状态路径，最多 200 步确认目录 ready（:6094）后 GET 对比公共键、快照和 active，再用新 ID 重做上述双向验证。OmniAi、非 `gpt-`、解析不符、`openai/openai-response/codex` 均低轮透传；内置星驰在手动增删前后仍命中。
   - **目录生命周期：** 在 `inputs_mu` 内同步更新 `yaml` 和 `host_models.result.credentials`（仿 :5848-5857,6842，重新 `extract_provider_catalog` 取真实 auth/alias；不要用旧 `fixture.auth()` 代表新组），解锁再 POST `/refresh`。逐一改名、删除、同名异址、仅改 prefix、增加重复四元组、异名同凭据摘要；每轮断言旧项 `status=="invalid_provider"`、公共键和快照不变，新身份用新凭据/前缀路由低轮不改，删除用旧 ID 不改。把另一有效项加入并保留失效键，GET/磁盘逐字段核旧快照，另一项确实改写，星驰不受影响；恢复原目录再刷新 → 原项 active 且实际改写。最后再次删除供应商时 PUT 移除该失效键，恢复身份后仍不命中。歧义用例先断言两个 provider 均 `ambiguous`，同摘要例 auth ID 实际不同。另复制正常目录，先 `CHECK(manual_gpt_compat_site_matches(cat,key,id))`，只给 `by_auth_id.at(id)` 追加另一个有效下标，断言 size=2、下标不同、原组非歧义，随后 `CHECK(!manual_gpt_compat_site_matches(cat,key,id))`；此为纯函数人工防线，不伪称真实 RPC。
   - **目录暂停：** 另存 A/B，C 未选。设 `host_models.ok=false` 后 `/refresh`，确认缓存 providers 尚含 C 但 `gpt_compat_catalog_ready=false`、A/B 均失效且低轮透传；PUT 加 C → 409 不变，原样保留 A/B、删除 B、独立保存开关与替换表分别 200。恢复开关/原表和 host models，刷新后仅 A 复活、B/C 不命中。断言非当前目录不能用缓存补绑。
   - **95/40 与在途保存：** 复用 :6354-6405 的带身份句及 ToolSearch 的 95 轮体和明确期望。无规则、仅手动名单时改写且 `CHECK_EQ(count_claude_assistant_turns(decoded),95)`、`rules` 仍空；启用 KeyRuo 折叠规则后发 before → 仅存 KeyRuo 名单 → 同 ID after，比较先折叠再改写的完整 `expected_fold_json`；再发另一 before → 仅移除 KeyRuo → 同 ID after，`CHECK_EQ(decoded,expected_fold.body)`（只有折叠，无兼容），下一低轮原样。重新加入，保留名单关闭总开关，低轮原样、95 轮同样等于纯折叠结果，规则/自动收录不变。
   - **实际故障请求：** 每条独立从可信目录、旧名单 A 命中和 B 未命中起步；无效名单 400、过期 UI 409、Task 1 原位占用替换 A→B 失败 502 之后，`disk_conflict=false`，下一低轮仍 A 改 B 不改。真实外部 CAS 保留 A 但追加规则/记录，当前 UI 版本 PUT B → 409，`disk_conflict=true`，内存仍 A 而 A/B 均不改；再 `/refresh` 仍冲突、均不改；显式 POST `/state/confirm-recover` 携当前版本和 `action:"reload_disk"` 后才按实际磁盘 A 恢复。核对外部规则/记录未被覆盖。
2. **验证红灯：**
   ```powershell
   & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -TestOnly -OutputDir (Join-Path $env:TEMP 'xctf-gpt-sites-task2-red') -Case @('test_gpt_compat_request_response_rpc','test_gpt_compat_settings_persistence_and_failure')
   ```
   **Expected：** 编译成功，Task 1 的合法 PUT 已 200，但 KeyRuo 低轮无改写 Body、手动回程未还原，出现行为断言失败（exit 1）。
3. **最小实现：** 只在 `src/plugin_core.cpp:1310-1332` 现有 `mu_` 内扩大兼容站点谓词：原星驰分支不变；新增分支须 zero-config、状态已加载且 Task 1 目录可信，从已存名单按 `site.provider_key == provider.provider_key` 找精确项，再以 `manual_gpt_compat_site_matches(catalog_,site.provider_key,auth_id)` 核实当前 owner 和凭据。两分支共用开关、`claude`、上下文、逐凭据 `resolve_selected_model` 与 `resolved.rfind("gpt-",0)==0`，不按请求别名或名称快照匹配。以 after 取锁时为匹配点；已发出的请求仍按其实际别名还原。保留 :1347-1453 先折叠后改写、失败透传和请求关联，不修改 `FoldRule`、自动收录、折叠快照或原响应逻辑。真实磁盘冲突时手动分支立即停用；:1439-1442 原折叠保护与 :1964-1985 刷新撤快照照旧，不能清冲突或给旧表另开通道。
4. **验证绿灯：** tester 运行：
   ```powershell
   & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -OutputDir (Join-Path $env:TEMP 'xctf-gpt-sites-task2-green') -Case @('test_gpt_compat_request_response_rpc','test_gpt_compat_nonstream_response_failure_passthrough','test_gpt_compat_settings_persistence_and_failure','test_zero_config_execution_name_and_enrollment','test_hot_refresh_per_credential_readiness','test_zero_config_atomic_refresh_and_handover')
   ```
   **Expected：** 全部通过 / exit 0；95/40 手动站点独立请求、流/非流响应、纯名单保存交错、重启、directory pause/recovery、stale revision 和 disk conflict 分支均以该功能自己的 request ID 和具体 request Body 断言通过。所有测试里的 refresh/readiness 和手工多步 callback 轮询必须用显式 `max_steps`，超步数主动失败，禁止无界循环。

## Task 3：面板、版本与真实本地 CPA 隔离验收

**Files**
- `D:\cliproxyapi\cpa-plugin-turn-fold\src\panel_html.hpp`
- `D:\cliproxyapi\cpa-plugin-turn-fold\src\plugin_core.cpp`
- `D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1`
- `D:\cliproxyapi\cpa-plugin-turn-fold\README.md`
- `D:\cliproxyapi\cpa-plugin-turn-fold\tests\test_main.cpp`

**前序接口与范围：** 依赖 Task 1 GET/PUT 数据契约和 Task 2 生效规则。当前面板已用 `/state`、`ui_revision`、`/gpt-compat`（`panel_html.hpp:314-377,449-450,531-534`）；测试无 JS/browser harness，仅有 C++ 管理/API/面板合同测试。不得增加第三方 UI 测试依赖或测试文件。

1. **写失败测试：** 扩展 `test_panel_html_zero_config_and_auth_contract`（:7687），`CHECK(html.find(...)!=std::string::npos)` 覆盖「手动追加站点」、添加/移除/保存/失效、`state.gpt_compat_sites`、`gpt_compat_catalog_ready`、`gpt_compat_selectable`、`prefix`、站点独立 PUT 与错误状态处理（`handover_unconfirmed`、`save_warning`），保留口令隔离断言。同步 :1772、:2428、:7704 的版本断言到 `0.7.0`；此步不运行 ABI，静态 HTML 合同不代替浏览器验收。
2. **验证红灯：**
   ```powershell
   & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -TestOnly -OutputDir (Join-Path $env:TEMP 'xctf-gpt-sites-task3-red') -Case @('test_panel_html_zero_config_and_auth_contract','test_rpc_register_and_reconfigure')
   ```
   **Expected：** 编译成功，现面板缺站点控件、注册版本仍为 0.6.0，断言失败 exit 1。
3. **最小实现：** `src/panel_html.hpp:16,32,314-377,449,531-534` 新增独立站点草稿和保存按钮。仅从 `state.providers` 取目录可信且 `gpt_compat_selectable` 的未选项（非歧义 v8 Codex、有凭据）；名称、脱敏地址、prefix 同屏显示，禁用零凭据。存量行按公共键显示服务端快照、有效行按同键带出 prefix；失效项标「失效」可移除，保留项也随完整名单提交。不依赖折叠规则。用 `textContent`/`.value`，不拼 HTML。断开/清口令清空名单草稿；同 revision 的 `/refresh` 也重算失效与候选；名单保存只发 `ui_revision` 与公共键数组，不夹带开关/替换表，复用 `busy` 与既有认证。
   - 仅在 `apiJson`（:272-289）名单 PUT 分支处理错误回读：成功用新状态；400/409/502 及带 `handover_unconfirmed` 的 500 若含完整 `ui_revision`、`providers`、`gpt_compat_sites`，以返回值重建草稿（即使 revision 相同），显示 `error`/`save_warning`，不报成功。明确区分过期、目录不可用、磁盘冲突、未落盘和已落盘待确认。无完整响应、网络异常或中断时不重发 PUT，在原登录代次内复读一次 GET，无法确认就提示刷新、禁用旧草稿提交；401/403、清口令和过时代次沿原停发逻辑，`finally` 释放 busy。其它调用行为不变。
   - 按上方版本清单同步构建、注册、面板与 README；`get_dll_path_beside_exe()` 的相邻 exe 和备用路径 :2330,2332 均改为 `xingchi-turn-fold-v0.7.0.dll`，绿灯全新构建后再跑 ABI。
4. **验证绿灯：** tester 运行：
   ```powershell
   & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -OutputDir (Join-Path $env:TEMP 'xctf-gpt-sites-task3-green') -Case @('test_panel_html_zero_config_and_auth_contract','test_rpc_register_and_reconfigure','test_dll_c_abi_end_to_end','test_gpt_compat_settings_persistence_and_failure','test_gpt_compat_request_response_rpc')
   ```
   **Expected：** `xingchi-turn-fold-v0.7.0.dll` 与 `tests.exe` 新鲜构建，测试 exit 0、输出 `ALL TESTS PASSED.`。随后在真实 CPA 程序的临时隔离实例完成下列验收；不得把模拟 `PluginCore` 作为真实宿主证据：
   - 只在 `%TEMP%` 生成完整合成 CPA 配置、专属插件目录和独立 state/data 目录，确认配置文件与目录存在且均由本任务创建后再写。把新 DLL 放入该独立 `plugins/windows/amd64`，以 `D:\cliproxyapi\cli-proxy-api.exe -config <临时绝对配置路径>` 启动。仅绑定 loopback 的空闲端口，使用 dummy 管理 key/client key/上游 key、本地 mock Codex `gpt-*` 站点与独立 state 目录；不得读取、复制或引用 `D:\cliproxyapi\config.yaml` 的任何字段/凭据。调用前确认选定端口无人监听。宿主/mock readiness 都有显式 `max_steps=200`，超过步数直接失败并清理，不无限轮询。
   - 宿主进程工作目录、配置、插件、auth、浏览器 profile 都指向该临时实例；用 `D:\cliproxyapi\config.example.yaml:24-35,119-149,811-861,1115,1464-1501` 核准合成结构，启用全局及目标插件，配置 KeyRuo 等不同可路由别名。核对加载版本及 `/v0/management/plugins/xingchi-turn-fold/state` 就绪，用 `/v0/resource/plugins/xingchi-turn-fold/open` 实页添加 KeyRuo、保存复读、移除再添加；重启隔离 CPA 使用同一状态目录，核对仍 active。双页同版先后提交，后者 409 应显示第一份名单；目录失效时旧快照可移除，异 prefix 候选可分辨。仅隔离浏览器用一次性响应替身将一次真实成功名单 PUT 的新状态呈现为 500 + `handover_unconfirmed=true` + 测试 `save_warning`，断言显示新表与交接警告、不报成功、不重写；另断开一次响应验证复读或提示未知及 busy 释放。移除替身后 GET 核实真实值；替身只证 UI 分支，不称实际交接失败。
   - 不带替身，经真实本地 CPA `/v1/messages` 分别发低轮流式和非流式 KeyRuo 请求。环回上游逐一核对 `/v1/responses` 身份句及工具名已改，返回 Codex Responses 的完整 `function_call`（`name=tool_search`、唯一 `call_id` 和可识别参数，SSE 含工具事件及最终 `response.completed`；上游按宿主实际协议出流，非流客户端也可能由宿主聚合 SSE）。客户端按同一次调用核对 SSE `content_block_start` 和非流 `content[].tool_use` 中 `name=ToolSearch` 及参数对应，不能只看 200 或上游 dump。字节保真在插件拦截点验证，不能把 CPA 翻译后的请求与入口原文对比。只留脱敏结果，不输出完整请求、口令或密钥。
   - 若宿主未加载隔离 DLL、真实面板保存失败或回程未恢复，记为本地真实宿主阻塞，不改 192 补救。mock 按场景限定请求数，超出即失败，测试超时或中断均 `finally` 关闭监听、释放临时句柄/浏览器、停止仅本单 CPA/mock 子进程并清理专有 TEMP 物料。

## 最终验证、部署边界、故障回退与终审

- Task 局部 RED/GREEN 由 tester 在隔离沙盒执行；完成全部 Task 后，主视口新鲜运行全量构建和测试：
  ```powershell
  & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -OutputDir (Join-Path $env:TEMP 'xctf-gpt-sites-final')
  ```
  **Expected：** 新 DLL 与测试均构建成功、全部注册测试通过，`ALL TESTS PASSED.` / exit 0。全库测试不得由 tester 代跑；若修改后全量失败，回到所属 Task 重走红绿，再重新全量。
- **192 是明确独立阻塞，不是本地替代验收：** 当前已提供事实为 KeyRuo `excluded-models: ["*"]`，它无法承接本次真实 gpt 路由。实施时只读复核线上目录；若仍为 `*`，不得调整 excluded-models、其他供应商/插件配置或 CPA 本体，不得发伪造的 192 改写证据。当前授权也不包含 192 写入/部署；只回报「本地真实 CPA 通过/阻塞」与「192 KeyRuo 路由/部署未验收及其证据缺口」。如之后由用户另行授权线上部署或配置变更，再按新授权独立计划；本任务不等待线上路由而不实结单。
- **回滚边界：** 单元或本地验收失败，停止临时 CPA/mock、删除仅本工单 TEMP 物料；不写/回滚 root `config.yaml` 或任何 192 文件。普通写盘失败必须维持此前的磁盘/内存名单与未冲突运行行为；UI revision 冲突仅刷新页面；真实 CAS 磁盘冲突保留现有保护性暂停，不能假报旧名单仍在运行；若已落盘而 handover 未确认，显示已落盘的新服务器状态与明确警告。不以把整份 state.json 回拷旧快照作为回滚。修复业务代码后重新跑所属红绿与全量测试。
- **代码终审攻击点：** 确认只名单 PUT 不重建折叠 generation，begin→PUT→after 仍能按原规则折叠；只有低于阈值的兼容未命中请求作逐字节原样断言。核查方向包括：current directory ready gate、v8 来源标记、raw 四元组精确绑定、同名异址/异 prefix、真实身份歧义与人工 multi-owner 分离、旧失效项原样保存/复活/移除、服务端拒绝伪造 snapshot、固定 95/40 无规则不折叠/有规则照折叠、手动名单自身流/非流响应还原、原位替换失败与真实 CAS 冲突运行语义、handover 错误回读、面板不泄露原始 key/URL userinfo/query/fragment/口令及旧 schema 无损。
- **硬顺序：** 全量测试 exit 0 → 派发当前工单最终 diff 代码终审 → 所有适用终审 PASS → 仅显式暂存本计划列出的变更文件和本计划 → 核对暂存区后 `git commit`。不得先提交后终审；不得暂存整个目录，不得触碰 `D:\cliproxyapi\docs\spec-boundary-system-messages.md`、本仓库未跟踪 `D:\cliproxyapi\cpa-plugin-turn-fold\docs\spec-boundary-system-messages.md` 或其他工作区内容。最终只回报本地提交与上述 192 真实阻塞/证据，不宣称未发生的线上验收。

## 执行证据（2026-12-27）
- 方案审查：首轮 REJECT 后由原 Plan 整改，原 reviewer 复核 PASS；剩余 Minor 已按 A/B/C 均非星驰、内置星驰独立对照落实。
- Task 1（177）完成：状态/管理测试 RED 编译成功且新增行为断言失败（exit 1）；实现后持久化、CAS、管理脱敏 3 个目标用例 `ALL TESTS PASSED.`（exit 0）。期间修正测试错误：JSON 整数访问器、独立 legacy 夹具、磁盘原始格式与公开视图分别比较，未删除旧边界。
- Task 2（178）完成：运行时测试 RED 为新增手动匹配/回程行为断言失败（exit 1）；6 个目标用例 GREEN（exit 0），含身份生命周期、目录暂停、真实 CAS 冲突、95/40 与无折叠规则对照、手动站点流/非流回程。
- Task 3（179）完成：面板/注册版本 RED 为 12 条目标断言失败（exit 1）；0.7.0 面板、注册、DLL ABI、状态和请求回程 5 个目标用例 GREEN（exit 0）。
- 本地真实宿主：`python -I C:\Users\Administrator\.claude\jobs\b6c83409\tmp\manual-sites-e2e.py` exit 0；唯一合成配置、独立环回端口与插件/auth/state/profile，实际启动本机 `cli-proxy-api.exe`，仅加载本单 DLL。
- 宿主 8 项：面板添加保存/前缀区分、双页过期 409 复读、移除重加、进程重启持久化及口令记忆、流/非流上游 Responses 改写及客户端工具名/参数还原、500 已落盘告警 UI、丢响应后复读、改名失效与原身份恢复。
- 证据目录（本 job 临时保留）：`C:\Users\Administrator\.claude\jobs\b6c83409\tmp\manual-sites-e2e-7d2e9931`，含 `result.json`、CPA 日志及主视口已查看的 `panel-final.png`；两次真实上游请求。500 仅用浏览器响应替身验证 UI，不声称发生真实换库故障。
- 首次本地宿主验收在 Edge 全页截图超时；改用 Chrome 视口截图并修补脚本异常清理后完整通过，未修改产品断言/业务配置。本单 CPA、mock、浏览器已关闭。
- 主视口最终全量：同进程补入 VS Installer 目录到 PATH 后执行 `build.ps1 -OutputDir C:\Users\Administrator\.claude\jobs\b6c83409\tmp\manual-sites-final`；DLL/测试新鲜构建，全部注册用例 `ALL TESTS PASSED.`，exit 0。
- 192 边界：未部署、未改配置、未实时复核线上目录；KeyRuo 排除全部模型的事实来自正式工单，不当作本轮在线证据。真实 192/KeyRuo 上游验收仍缺路由与部署授权。
