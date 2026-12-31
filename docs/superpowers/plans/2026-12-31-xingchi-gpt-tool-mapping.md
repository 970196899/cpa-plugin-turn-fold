# 施工清单（总数 3）

Task 1 — 星驰三工具请求映射与双路还原 | 直接依赖：无

Task 2 — 隔离并发请求并保证异常原样透传 | 直接依赖：Task 1

Task 3 — 对齐 v0.8.0 本地构建与加载版本 | 直接依赖：无

## 边界与跑测约定（不挂牌）

- 依据 `D:\cliproxyapi\docs\spec-xingchi-gpt-tool-mapping.md:4-31`。以下相对路径及行号均锚定 `D:\cliproxyapi\cpa-plugin-turn-fold` 的 `main@84359ea`（v0.7.0）。规划时暂存区及跟踪文件无差异，已有未跟踪 `docs/spec-boundary-system-messages.md`；它与已跟踪 `docs/plan.md` 均禁止改动或暂存。方案通过审查且施工获授权后才在原分支依序实施，不逐项提交。
- 只在 `tests/test_main.cpp` 追加功能用例（通常在 `:6772` 前，重配交错例放 `:7549` 的 `RefreshTestGate` 定义后，`:8966` 附近逐一 `TEST_CASE` 注册），保留 `:6144,6772,6813` 等既有边界。`CHECK` 不会中止（`:107-128`），先验解析、类型和长度，失败短路再解引用；期望体由输入副本按固定位置手改，禁止调用被测映射生成预期。每个 RED/GREEN 由 tester 在隔离沙盒用 PowerShell 5.1 执行同一条命令，每次新输出目录；`build.ps1:42-75` 的 `-TestOnly` 跳过 DLL，`-Case` 精确选例。RED 必须编译成功、命中指定断言且退出 1；编译失败、未知用例（退出 2）不算。GREEN 均须 `ALL TESTS PASSED.`、退出 0。
- **公共命令前缀**：每次 RED、GREEN、局部回归分别在独立 PowerShell 5.1 进程中，先执行下段，紧接对应命令；收尾全量和实链共用一次新前缀并在同次调用按序执行。仅用本轮 `$env:CLAUDE_JOB_DIR\tmp`（主视口已核 `C:\Users\Administrator\.claude\jobs\b6c83409\tmp`），进程及子进程的临时文件、构建和宿主各有独立子目录；缺目录不回退系统临时区。

```powershell
$ErrorActionPreference = 'Stop'
if (-not $env:CLAUDE_JOB_DIR) { throw 'missing job root' }
$jobTmp = Join-Path $env:CLAUDE_JOB_DIR 'tmp'
if (-not (Test-Path -LiteralPath $jobTmp -PathType Container)) { throw 'missing job tmp' }
$run = (New-Item -ItemType Directory -Path (Join-Path $jobTmp ('xctf-map-'+[guid]::NewGuid().ToString('N')))).FullName
$env:TEMP = (New-Item -ItemType Directory -Path (Join-Path $run 'test-tmp')).FullName
$env:TMP = $env:TEMP
$out = Join-Path $run 'build'
```

## Task 1 — 星驰三工具请求映射与双路还原

**目标**：在已命中的内置链路上扩到三项，按实际选名往返；手动非星驰仍只有原规则。

**Files**：`tests/test_main.cpp:465,5809,5934-6142,6772,8966`；`src/gpt_compat.hpp:3,14-30`、`src/gpt_compat.cpp:10,74-214,229-304`；`src/plugin_core.hpp:16,136-161,214`、`src/plugin_core.cpp:660,807,854,1181-1463`。

**直接依赖**：无。**前序接口**：现有 `PluginCore::handle_call(method,request,out) → int`（`:1681`）分发；`request.intercept_before`（`:760`）建 `RouteContext`，after 依赖既有目录来源 `src/provider_autodetect.cpp:2302,2423`、`src/management.cpp:767,1039` 的模型解析与手动匹配，折叠入口 `src/folder.cpp:1087`。后三文件只读。

1. **写失败测试**。用 `ZeroConfigFixture`（默认 4/2，本单折叠样本显式 95/40）、`make_gpt_intercept_event`、`gpt_compat_callback_body`；每路 before 的 `Model` 为别名、after 为实际执行名，两次 `RequestedModel` 相同，各用自己的 auth ID。`send_gpt_request` 固定非流；流式须两次显式传 `stream=true`。检查 RPC 返回 0、`ok=true` 和实际解码 Body。
   - `test_gpt_tool_mapping_request`：用 `make_claude_tool_req(1,true,3)` 配三组关联调用、非空描述、含嵌套 properties/required/枚举的 schema、同名文本/参数和 `Edit` 对照。轮换对象 choice，断言定义、历史 `tool_use.name`、choice 分别为 `tool_search/_Read/_Skill`，字符串 choice 不改；`CHECK_EQ(actual,json_stringify(expected))`，逐工具 `CHECK_EQ(json_stringify(*after_schema),json_stringify(*before_schema))`、描述相等，保全顺序、`id/call_id/tool_use_id`、input、结果和正文。分别仅声明 Read、仅 Skill、无目标、大小写近似；没有 ToolSearch 也能改名，不凭引用虚造映射。将 `_Read,__Read,_Skill,tool_search` 放在目标之后，预期 `___Read,__Skill,cpa_tool_search`，占位者不变。
   - 补无占位定义的往返反例：仅声明 Read/Skill/ToolSearch，保留的历史 `tool_use` 另含已撤下的 `_Read/_Skill/tool_search`；新调用应为 `__Read/__Skill/tool_search`（ToolSearch 只看定义），历史占位原样，两路响应混排单、双下划线，仅双下划线还原。另以 `_Read` 仅见于对象 choice、`_Skill` 仅见于参数/文本/结果，断言 choice 不动、定义为 `__Read/_Skill`；95 轮中仅被折成文本的 `_Read` 也不占位。去掉 Read 定义后即便历史含 `Read` 也不改、不反解。
   - `test_gpt_tool_mapping_routes`：同组 v8 `api-keys.codex` 含星驰API开头、手动普通站、未入列普通站，均能由非 gpt 别名解析到 `gpt-6.1-sol`。先验内置单独命中，再仿 `:6480-6493` 用最新 `ui_revision`、公开 provider key 经 `PUT /gpt-compat` 同时加入内置和手动，`CHECK_EQ(status,200)`；同体分别断言三项、仅 ToolSearch、零项，前两者身份句仍按旧表替换。未入列、非 claude、解析为非 GPT、执行名不匹配用低轮 `check_gpt_request_passthrough`；各自回程不得还原未改的别名。
   - 在上述路由测试用首站已选规则、`make_claude_tool_req(95,true,3)`，早期及尾部均置目标调用。`CHECK(fold.status==FoldStatus::Folded)`，以独立 `fold_request_body("claude",raw,PluginConfig{})` 的输出为基准；开启时只改保留的结构化名称与旧身份句，早期折叠文本仍是原名（`src/folder.cpp:130`）。再加 ToolSearch 主备双占用，必须解码得到**折叠前**原始字节、仅一条脱敏 warn、回程无映射；关 `gpt_client_compat` 后另发正常 95 轮，`CHECK_EQ(actual,fold.body)`，低轮内置及手动均透传。
   - `test_gpt_tool_mapping_roundtrip`：默认、冲突两套请求各验 `response.intercept_after` 的 `content[]` 和 `response.intercept_stream_chunk` 的 SSE 多行 `data:`（`content_block_start.content_block`、完整 `content[]`）及裸 JSON 块。用 `make_gpt_response_event`，断言整包等于逐块只改命中 name 的期望；同包放原名、预占名、非工具块、嵌套 `input.name`、ID、`input_json_delta`、CRLF 与 `[DONE]` 作反证，`server_tool_use/mcp_tool_use` 中只验旧 ToolSearch 还原，新增两项同名反例保持原样。
   - 在 roundtrip 与 routes 中经真实流回调分别送带前导空白的裸 `content_block_start`（`input.path="data:abc"`）和完整裸 `content[]`（正文、参数含 `data:`、转义换行，混放三种别名和 Grep）。命中时 `CHECK_EQ(decoded,json_stringify(expected))`，未命中 `CHECK_EQ(decoded,raw)`，两者均 `CHECK_EQ(logs_after,logs_before)`；星驰按实际表还原，手动非星驰仅还原 ToolSearch 主/备别名，未入列或空表逐字节不动。另验真正 SSE 中相同文本不干扰拆帧。
2. **验证 RED**：旧实现仍发 `Read/Skill`，收到 `_Read/_Skill` 不还原；即使只有旧 ToolSearch 映射，含 `data:` 的裸 JSON 也会漏还原并误报警。
   ```powershell
   & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -TestOnly -OutputDir $out -Case @('test_gpt_tool_mapping_request','test_gpt_tool_mapping_routes','test_gpt_tool_mapping_roundtrip')
   ```
3. **最小实现与行为**：
   - `src/gpt_compat.hpp` 引入 `<unordered_map>`，定义 `GptToolAliases = std::unordered_map<std::string,std::string>`（实际新名→原名，持有字符串）；`GptCompatResult::tool_alias` 换为 `tool_aliases`。`rewrite_gpt_compat_request(std::string_view,const std::vector<GptIdentityReplacement>&,bool built_in_site)`、`restore_gpt_compat_response(std::string_view,const GptToolAliases&,bool stream_chunk)` 均返回 `GptCompatResult`。`plugin_core.hpp` 直接包含该头，将 `RouteContext::gpt_tool_alias` 换为同型 `gpt_tool_aliases`，不增全局表、持久化项或 ABI。
   - `plugin_core.cpp:1186,1310-1343` 用默认 false 的局部量，仅在同一凭据的 `resolve_selected_model` 成功且 `resolved` 前缀 `gpt-`、置 `compat_matched=true` 处同步捕获 `built_in_site`；不得取 `!manual_site` 或由折叠 `matched` 推断。保留现有开关、来源、目录与路由门禁；`:1392-1436` 仍先折叠，再把 `working_body` 和内置标志送入兼容函数。身份替换 `gpt_compat.cpp:14-72,218-257` 不改。
   - `inspect_tools` 先校验并收齐 `tools[].name` 的字符串定义集 D。**只用 D 判定是否声明和 ToolSearch 占用**：有 ToolSearch 才依次选 `tool_search`、`cpa_tool_search`，双占报错；没有则不因双占拒绝。仅内置且 D 含 Read/Skill 时，在改名前从折叠后 `working_body` 构造避让集 U：D ∪ 对象 `tool_choice.name` ∪ `messages[].content[]` 中所有 `type=tool_use` 的字符串 name（含已撤下定义的历史引用），不扫文本、参数、schema 或结果。每个已声明目标从一个 `_` 起逐个前置至不在 U，选中即加入 U，不封顶。`rewrite_named_references` 按局部正向表只改上述三处精确原名，同名引用共用一个别名。全量成功才返回反向表；无名称变化不产生映射，身份句单独变化仍返回改写体。
   - `plugin_core.cpp:1243,1452` 重试先清表，成功经原失效检查在 `mu_` 内按 ID 整表替换，不合并；保留 `gpt_compat_applied` 语义。`:807-894` 在锁内取本 ID 表副本，锁外解析；`restore_sse_response → restore_json_tool_name → restore_tool_use_name` 传同一只读表，仅命中实际别名才换名，新两项限 `tool_use`，ToolSearch 保持原三种块类型；保留 SSE 帧和空表直通，不做全文替换或剥下划线。`:660` 重配清表；沿用 `:1129-1145` 完成移除、`:1692-1714,109-139` 静默/关闭清空，不提前在首块或非流回调删表。
   - `gpt_compat.cpp:183,208-211,285-301` 去掉任意子串 `find("data:")` 分流。非空表的流块首个非 JSON 空白字符为 `{` 时，整块作裸对象解析并用 `stream_event=true` 处理，失败不改走 SSE；其他流块沿 `restore_sse_response` 只认行首 `data:`（含首行、LF/CRLF 后，允许前置 event 行）。无数据帧或任一坏帧均原块透传、一次 warn，不跨块拼接。两类站点共用帧判断，表外名称不动，非流解析不变。
4. **验证 GREEN / Expected**：tester 原样重跑第 2 步，三例全绿；三种站点分别只得到 3/1/0 项，结构化占名精确往返、裸 JSON 无误报警，折叠与旧双占兜底均有整体验证。

## Task 2 — 隔离并发请求并保证异常原样透传

**目标**：多个在途 ID 不串表，同 ID 的重试、结束或中断不复活旧映射；异常不外泄半包。

**Files**：`tests/test_main.cpp:1,28,76,5809,6772,7538-7551,8966`、`src/gpt_compat.cpp:170-214`、`src/plugin_core.cpp:18,575-591,646-663,807-894,1239-1343,1374-1377,1419-1463`。

**直接依赖**：Task 1。**前序接口**：`GptToolAliases`、`GptCompatResult::tool_aliases`、两条真实响应 RPC 及三工具请求夹具；沿用 `RouteContext::entry_seq/after_auth_count` 与 `applied_local_lifecycle_`（A）、`lifecycle_sequence_`（S）（`src/plugin_core.hpp:141,148,182,229`）。本地重配 `:579` 先递增 S，`:657-663` 才令 A=S 并清表，两段不在同一临界区。

1. **写失败测试**：
   - `test_gpt_tool_mapping_isolation`：同一个 core 的 A/B 各建 before，以 `std::async(std::launch::async,...)` 分别执行 after，再交叉并发回送相同混合别名包；A 默认，B 有 `_Read/_Skill/tool_search` 占位。两轮各起完两个任务再取结果，线程各自返回 rc/out，主测试线程逐包 `CHECK_EQ(decoded,expected_for_id)`（`:76` 的 `g_failures` 非原子），用 `:4440` 既有测试看门狗。A 成功/失败/取消 `request.complete` 后重复完成、迟到块及陌生 ID 原样，B 仍能还原。另测**不重发 before** 的同 ID 第二次 after 换表、未命中或双占失败均无旧映射；按 `:6739-6769` 分别验证重配、quiesce、shutdown 清理。
   - `test_gpt_tool_mapping_failures`：无折叠规则的内置请求破坏 Base64，断言无替换 Body 且 warn 增一；坏 JSON、非法工具元素/choice、非流坏 content、分裂块、同一 SSE 块先合法命中后非法 `data:`，逐次 `CHECK_EQ(decoded,raw)`，每次一条 warn、不含标记/原文/Base64；坏块后下一合法块仍还原。直接调用 Task 1 还原函数验混合块 `CHECK(!r.error.empty() && !r.changed)`、`CHECK_EQ(r.body,raw)`。
   - 为确定性复现，在测试文件 `:28` 前的 `namespace xctf` 定义测试专用单次回调 `void test_gpt_before_commit()`，无注入直接返回，否则由当前线程取走并清空 `thread_local std::function<void()>` 后执行，作用域退出复位。分别注入转换异常（请求、两种响应）及在旧请求发布前同步完成/同 ID 重新 before/发起新 after；断言注入实际发生、异常返回原体并 warn、旧请求不返回改名体且不覆盖新表。禁靠睡眠抢时序或无界轮询。
   - `test_gpt_tool_mapping_reconfigure_windows`：各场景用已注册且已证明会三项改名、无折叠规则的独立本地 fixture。先为目标 ID 发 before，两个 `std::launch::async` 工作者各自在线程内安装一次性钩子：P 用 `test_gpt_before_commit()` 在 after 已算出映射、提交锁前暂停；R 用同式 `void test_gpt_after_lifecycle_advance()` 在 `plugin.reconfigure` 递增 S 并释放两锁后、解析配置前暂停（`:591`，传 `:6755` 同款有效配置）。各用一个既有 `RefreshTestGate`（`:7538`），等待 `entered_signal` 有界如 `:7566`；每道门只释放一次，失败也释放并收回 future，主线程检查确已进入、无超时、RPC 成功。不可用刷新线程的磁盘读取点代替 R。
     - 窗口一：P 先到（A=S=k），再等 R（A=k、S=k+1），先放 P 并取结果，**在放 R 前**检查未发出别名、同 ID 回程无表；再放 R。另跑相同入口、反转放行顺序，等 R 完成清表后再放 P，防止只比较两次各自 A=S 而不比较前后值。
     - 窗口二：R 先到，才发 after 等 P（快照 A=k、S=k+1），放 R 并 `get()` 确认已应用清表（A=S=k+1），最后放 P。两窗口均 `check_gpt_request_passthrough(out,raw)`，包含三别名的响应逐字节不变，重配就绪后新 ID 正常往返。窗口一先放 P 的顺序再以已选规则的 95 轮重做，原折叠仍有效时 `CHECK_EQ(decoded,fold.body)`，不得混入兼容改写。
2. **验证 RED**：原 `:1375` 只在折叠命中时记录解码失败，`:191-193,201` 后段坏事件可残留 `changed=true`。先验真实断言失败；第 3 步仅接入测试钩子后用同命令再验证交错，须两门实际命中且旧请求发出改名体或回程旧表复活，钩子未接入、超时均不算交错 RED。
   ```powershell
   & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -TestOnly -OutputDir $out -Case @('test_gpt_tool_mapping_isolation','test_gpt_tool_mapping_failures','test_gpt_tool_mapping_reconfigure_windows')
   ```
3. **最小实现与行为**：
   - 先仅在 `XCTF_TESTING` 下声明并接入两钩子：`:591` 本地重配两锁外调 R，三路转换成功后、提交前的 try 内锁外调 P（DLL 无注入入口）。接线复跑 RED 时先保证注入异常由测试捕获转为失败断言，不让异常中止交错例；未取得上述交错 RED 不改发布守卫。
   - `plugin_core.cpp:1239-1343` 在同一 `mu_` 快照内取 `probe_entry_seq`、本次递增后的 `after_auth_count`、`A0=applied_local_lifecycle_`、`S0=lifecycle_sequence_`；保留兼容前折叠输出，锁外备妥改写结果。`:1438-1457` **先执行原折叠失效判断**，再用 `find` 复核同 ID、同 entry_seq 与同次 after；不得重建、覆盖或清空新上下文。本地兼容提交另须 `A0==S0 && S0==lifecycle_sequence_ && A0==applied_local_lifecycle_`，非本地不套用 A。检查、整表交换与选定返回体在同一锁内完成，不持锁调用宿主。重配不一致时不交付兼容表或改名体；同请求且原折叠仍有效只返回兼容前的折叠体，否则按原透传，不把双代次校验加到折叠门禁。
   - SSE 全块成功才提交输出与 changed，错误一律原体、空映射、未改变。请求解码失败的 warn 条件覆盖内置兼容单独命中；在兼容转换及两路还原边界捕获异常，以 `emit_log_nothrow`（`:174`）锁外记固定 warn，返回 0/成功信封和原始 Body，不能解码时不提供替换；不依赖 `src/plugin_abi.cpp:245` 的 `internal_error`。
4. **验证 GREEN / Expected**：tester 原样重跑第 2 步，三例全绿；两种重配窗口都不能复活旧表或发出无表别名，原折叠策略不变。失败请求无表，错误响应不破坏同请求后续合法块，所有线程收束、夹具释放。

## Task 3 — 对齐 v0.8.0 本地构建与加载版本

**目标**：按 v0.7.0 仓库惯例，确保本地候选的注册、面板与实际 DLL 一致，不发布。

**Files**：`tests/test_main.cpp:1740,1772,2324-2333,2335,2428,8327,8344`、`build.ps1:42`、`src/plugin_core.cpp:508-514`、`src/panel_html.hpp:10`。

**直接依赖**：无。**前序接口**：仅用现有 `build_register_result_json() const → std::string`、面板 HTML 与 `get_dll_path_beside_exe() → std::string`，不依赖映射实现。

1. **写失败测试**：仅把两处注册断言改为 `CHECK_EQ(version->as_string(),std::string("0.8.0"))`、面板必含 `插件版本 v0.8.0`；先留旧 DLL 定位，保证 RED 来自真实旧版而非文件缺失。
2. **验证 RED**：应成功加载旧 DLL，但注册值为 0.7.0、面板缺新标签。不得带 `-TestOnly`。
   ```powershell
   & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -OutputDir $out -Case @('test_rpc_register_and_reconfigure','test_dll_c_abi_end_to_end','test_panel_html_zero_config_and_auth_contract')
   ```
3. **最小实现与行为**：注册 `Version=0.8.0`、面板版本文字 `v0.8.0`；构建输出和测试定位的相邻、备用路径（`:2330,2332`）同改 `xingchi-turn-fold-v0.8.0.dll`。不改插件 ID、schema 7、ABI、持久化、面板交互或 `registry.json`。
4. **验证 GREEN / Expected**：tester 原样重跑第 2 步，三例全绿且从新目录加载新 DLL。

## 不挂牌检查、恢复与收尾

- **施工内局部回归**：Task 2 GREEN 后由 tester 在同一测试文件执行，须全绿；覆盖旧身份/手动站点、工具回程、上下文和折叠边界，不替代收尾。
  ```powershell
  & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -TestOnly -OutputDir $out -Case @('test_gpt_tool_mapping_request','test_gpt_tool_mapping_routes','test_gpt_tool_mapping_roundtrip','test_gpt_tool_mapping_reconfigure_windows','test_zero_config_manual_refresh_waits_for_reconfigure','test_gpt_compat_request_response_rpc','test_gpt_compat_nonstream_response_failure_passthrough','test_gpt_compat_settings_persistence_and_failure','test_route_context_lifecycle','test_fold_turn_thresholds_and_step','test_fold_tool_boundary_and_role_alternation','test_request_probe_decode_and_tree_counters')
  ```
- **正常路径**：全部 Task 绿灯后，主视口经 `workflow-finish` 在本轮 `$env:CLAUDE_JOB_DIR\tmp\xctf-tool-mapping-verify` 独立空目录按下述契约准备一次性 `verify_stream.py`（拟建收尾夹具，不入库，已有不明内容即停）。在同一 PowerShell 进程按公共前缀→全量→实链运行。亲跑全量须退出 0 且 `ALL TESTS PASSED.`，记录候选 SHA256，不用旧产物或重编替换。
  ```powershell
  & 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1' -OutputDir $out
  if ($LASTEXITCODE -ne 0) { throw 'full suite failed' }
  $dll = Join-Path $out 'xingchi-turn-fold-v0.8.0.dll'
  Get-FileHash -LiteralPath $dll -Algorithm SHA256
  ```
- **本机真实链路**：仍由主视口执行，单独重定向宿主和 mock 的临时目录；不启动生产实例、不读用根目录 `config.yaml`、真实凭据、既有插件目录或用户流量。
  ```powershell
  $env:TEMP = (New-Item -ItemType Directory -Path (Join-Path $run 'smoke-tmp')).FullName
  $env:TMP = $env:TEMP
  python -I (Join-Path $jobTmp 'xctf-tool-mapping-verify\verify_stream.py') --cpa 'D:\cliproxyapi\cli-proxy-api.exe' --dll $dll --root (Join-Path $run 'host')
  if ($LASTEXITCODE -ne 0) { throw 'local CPA stream failed' }
  ```
  1. 仅在空的 `--root` 合成 v8 配置（`D:\cliproxyapi\config.example.yaml:10-35,119-149,811-861,1115,1464-1501`）：独立 auth、data、`plugins/windows/amd64`，只放同哈希候选并双层启用。仅生成假 client/upstream key 和一次性合成 `management.secret-key`，`management.allow-remote=false`；子进程隔离环境但继承本轮 TMP/TEMP，禁面板下载、空外部目录源，`--local-model -config <合成配置绝对路径>`，工作目录为该 root。mock 绑定 `127.0.0.1:0` 后保留监听，CPA 另取空闲回环端口并确认归属；唯一 `api-keys.codex` 名称 `星驰API-Local`、模型 `gpt-6.1-sol`、base-url 为本机 mock 的 `/v1`。不得对外联网。
  2. **就绪证据**：确认本单 PID 监听、独立插件目录唯一候选的 SHA256 等于全量产物，再用合成管理口令作 Bearer 仅向该回环端口 `GET /v0/management/plugins/xingchi-turn-fold/state`（`src/panel_html.hpp:22,91,179`；`src/plugin_core.cpp:2061-2129`；`src/management.cpp:1105-1123`）。须 HTTP 200、`directory_status="ready"`、`gpt_compat_catalog_ready=true`、`gpt_client_compat=true`、`state_file_path` 归属本轮隔离 data，且 providers 中 `星驰API-Local` 为 `from_api_keys_codex=true` 并含指定模型。启动/就绪沿既有本机验收 `max_steps=200` 测试预算，连接读写及退出受测试执行器期限约束；证据缺失或超限即失败，不凭监听成功放行，不打印口令或原始状态。
  3. `POST /v1/messages`、`stream:true`，发送完整 12 项合成 Claude 工具定义（Read、Skill、ToolSearch、Bash、Edit、Write、Glob、Grep、Agent、AskUserQuestion、WebFetch、WebSearch，均带描述及真实结构的 input_schema，不执行工具）。Spec 未给历史 12 项原文，不声称复刻抓包。mock 只接受本场一次 `/v1/responses`，核对三项实际改名、其余不变，再按收到的名字发四个不同 `call_id` 的 Responses `function_call`（三项及 Grep），含 output_item、arguments delta/done、`response.completed`。按下游块 index 拼接并解析参数，断言 200、`content_block_start` 名称依次为原三名及 Grep、ID 可关联、参数逐项等于预设且符合原 schema、正常 `message_stop`、无错误事件、脚本退出 0。仅留脱敏证据；宿主翻译后不要求两种协议字节相同。
- **异常、中断与恢复**：`finally` 按本次 PID 停止 CPA、关闭 mock/连接和线程，清理仅本单临时物料。任何命令失败、超时、加载/回程不可证即停在该检查，不降低断言。恢复先核 `git status`、diff、当前 Task 与最后确证步骤；缺 RED 证据回该项测试先行，候选或源码变动从受影响项复验并重新全量、重取哈希和实链。回滚只撤本单自有片段，不重置工作区、不覆盖状态或他人文件；不靠远端补验。
- **未覆盖审查点与结单**：模拟上游不能证明真实站点放行；有限交错不证明全部调度。两项收尾验收新鲜绿灯后才交实际 diff 终审，查别名/引用生命周期、重配和重试的迟到写入、锁与异常出口、测试注入不进 DLL、无敏感日志、旧断言未弱化及非星驰/折叠零扩散。整改由主视口直接重跑收尾再复审。全票 PASS 后同步 `README.md:1,23,41` 的版本、内置三项/手动一项与 DLL 名；仅显式暂存本方案及本单文件/片段，核 `git diff --cached --check` 与暂存 diff 后一次本地提交。禁止推送、打标签、发布、部署及真实上游请求；外部操作须另行确认。
