# 施工清单（总数 2）

Task 1 — 内置站点全工具换名、隔离与在途重配还原 | 直接依赖：无

Task 2 — 对齐 v0.9.0 构建、注册与加载版本 | 直接依赖：无

## 边界与命令约定（不挂牌）

- 依据 `D:\cliproxyapi\docs\spec-xingchi-gpt-all-tools-prefix.md:4-33`。路径及行号相对 `D:\cliproxyapi\cpa-plugin-turn-fold` 的 `main@90c59ce`（v0.8.0，无 `.codegraph/`）。基线仅未跟踪 `docs/spec-boundary-system-messages.md`，禁止改动、清理或暂存它。本轮仅规划；方案审查 PASS **且另获施工授权**后才可在原目录原分支顺序实施，不建分支/worktree，不逐项提交。
- 下列命令均为后续施工契约。L1 每轮 RED/GREEN、L2 各由 **tester** 在隔离沙盒独立 PowerShell 5.1 进程先执行公共前缀；收尾主视口另起一次前缀，全量与实链沿用同一产物。仅在本轮作业临时区创建全新目录，缺失即停。

```powershell
$ErrorActionPreference = 'Stop'
$build = 'D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1'
$jobTmp = Join-Path $env:CLAUDE_JOB_DIR 'tmp'
if (-not (Test-Path -LiteralPath $jobTmp -PathType Container)) { throw 'missing job tmp' }
$run = (New-Item -ItemType Directory -Path (Join-Path $jobTmp ('xctf09-'+[guid]::NewGuid().ToString('N')))).FullName
$env:TEMP = (New-Item -ItemType Directory -Path (Join-Path $run 'tmp')).FullName
$env:TMP = $env:TEMP
$out = Join-Path $run 'build'
```

- `build.ps1:42-75`、`tests/test_main.cpp:9479-9611`：`-Case` 精确选例；RED 须编译成功、目标断言 `[FAIL]` 且退出 1，编译失败、未知用例（2）、崩溃或超时均不算。GREEN 须同命令、同范围、`ALL TESTS PASSED.` 且退出 0。只改既有 `tests/test_main.cpp`，不删边界、不用被测输出生成预期。`:90-142` 的 `CHECK` 不短路且计数非原子，解析、类型和长度失败先返回，工作线程只返结果，容器比较用 `CHECK(a == b)`。

## Task 1 — 内置站点全工具换名、隔离与在途重配还原

**目标**：仅内置命中改写全部有效声明，按实际映射还原；同 ID 重试、跨 ID 并发和重配均不误还原。**直接依赖**：无。

**Files**：改 `src/gpt_compat.cpp:75-146`、`src/plugin_core.cpp:1483-1487`、`tests/test_main.cpp:6158-6784,6802-7290,7292-7310,7459,8071-8129,9547-9555`。只读接口 `src/gpt_compat.hpp:15-34`、`src/plugin_core.hpp:65-68,137-165,217`。

**前序接口与方向**：现有 `PluginCore::handle_call(method,request,out) → int`（`src/plugin_core.cpp:1748`）→ before `:791` 建 `RouteContext` → after `:1223,1359-1392` 经 `src/management.cpp:767,1039` 解析凭据、路由模型与手动名单。保持 `gpt_client_compat` 开、`claude`、解析名 `gpt-` 前缀、`compat_matched` 原门禁；`compat_builtin` 来自同一命中项的 `built_in_site`（无歧义、`api-keys.codex`、名称以「星驰API」起始），与手动重叠仍为内置。折叠 `src/folder.cpp:1087` 先于 `src/plugin_core.cpp:1443-1480` 的兼容调用；不从折叠命中推断站点。

1. **写失败测试**。复用 `ZeroConfigFixture:5823`、`make_gpt_intercept_event:6034`、`make_gpt_response_event:6081`、`mapping_providers:6786`、`mapping_request/response:6858,6873`；两路各用独立 ID，流式 before/after 均传 true。RPC 验 `rc==0`、`ok==true`、解码后的整包。新增以下两例并在 `:9547` 同组注册，其余原位更新。
   - `test_gpt_tool_mapping_all_names`：用 `make_claude_tool_req(1,true,19)`（`:479`）配下文 19 项定义、逐项同名历史调用及对象 choice。期望由原体副本按固定下标只改三处 name；`CHECK_EQ(decoded,json_stringify(expected))`，逐项 `CHECK_EQ(json_stringify(*after),json_stringify(*before))` 比描述与嵌套 schema，保全顺序、结果、正文、`id/call_id/tool_use_id/input`。另加第 20 个任意新名，混入缺名、空串、非字符串对象，前三种无效名称原样；无有效声明且无身份替换时 `CHECK(!r.changed && r.tool_aliases.empty() && r.error.empty())`。用 `mapping_reply:6957` 及 `:7076-7093` 的帧式样验全部 19 名非流 `content[]`、SSE 每个 `content_block_start` 和完整消息；整包只还原对应名，非工具、参数里同名、`data:`、delta、CRLF、`[DONE]` 不动。
   - `test_gpt_tool_mapping_request/roundtrip`：`[Foo,Foo,_Foo] → [__Foo,__Foo,___Foo]`，换序 `[_Foo,Foo] → [__Foo,___Foo]`；直接断言 `r.tool_aliases` 等于两对固定反向表，重复定义、choice、历史同名复用。仅声明 Foo，choice 独占 `_Foo`、已撤下历史独占 `__Foo` 时发 `___Foo`，两占位引用不改；两路回程混排，只还原实际别名。原字符串 choice、大小写变体、未声明历史、仅参数/结果/折叠文本含潜在别名均保留测试；`read/SKILL/Toolsearch/Edit` 自身现在也须加 `_`。普通块全还原；`server_tool_use/mcp_tool_use` 仅原名恰为 `ToolSearch` 才还原，覆盖 `__ToolSearch → ToolSearch` 和原名 `_ToolSearch`、Read、Bash 等负例。
   - 修正夹具 `:6802-6847`：`mapping_body()` 是 **4 个定义、3 个历史调用**，保留三项调用向量，`mapped_names`/`occupied_names` 第三项分别为 `_ToolSearch`/`__ToolSearch`。让 `expect_mapping_names` 分别接收定义和末轮调用的固定期望，不能按定义总数访问 calls。默认定义还含 `_Edit`；追加三项 `mapped_names` 占位时四项为 `__Read,__Skill,__ToolSearch,_Edit`，追加者自身变 `___Read,___Skill,___ToolSearch`；仅历史占位不产生这三对新映射。`:6929` 的 `_Read,__Read,_Skill,tool_search` 也都是声明，依次发 `____Read,_____Read,___Skill,_tool_search`，原 Read 发 `___Read`。保留 `:7047` 三种模式、裸 JSON 和特殊块，联动 `:7262,8074` 期望。
   - `test_gpt_compat_request_response_rpc` 与 `test_gpt_tool_mapping_routes`：拆开内置/手动共享的 expected、response、SSE 和折叠预期（`:6178-6244,6368-6442,6537,6582,6591-6607,6648,6741,6993-7016`），不要全局替换。内置默认及重复入手动名单均发 `_ToolSearch`；`tool_search/cpa_tool_search` 同时声明时二者也加 `_`，无 warn，回程分别恢复各自原名；同步更新 `:6258-6321,7032-7037,7306-7309,7459`。保留内置身份句、近似模型、来源/执行名不符、旧目录格式、未入列及关闭开关的正反例。95 轮显式 95/40，以独立 `fold_request_body("claude",raw,PluginConfig{})` 得到 `Folded` 后构造保留结构的新预期，关闭兼容则 `CHECK_EQ(decoded,fold.body)`。
   - 将被取代的旧主备与双占失败边界落实在**已选非内置**站点：以 `:6976-6987` 当前 revision 经 `PUT /gpt-compat` 选 Manual，主名空闲/被声明占用分别发 `tool_search/cpa_tool_search`，仅历史占名不切备用，其他名称不改，两路回程混排内置名只还原本次主或备。双占且声明 ToolSearch 时短请求、同 ID 重试及 `:6732` 已有折叠规则的手动站 95 轮均回**折叠前原体**、一条脱敏 warn、无残表；未声明 ToolSearch 则不因双占失败。手动重配即使有匹配证据也沿旧规不再还原。
   - `test_gpt_tool_mapping_isolation:7127` 保留 A/B 并发及交叉回包，混排单、双、三下划线别名，`CHECK_EQ(mapping_decoded(ra.get().checked()),reply_a)`，B 验不同预期；保留完成/失败/取消、重复完成、陌生 ID、重试换表/未命中、迟到发布、quiesce/shutdown、Read/Skill 重配。`:7172` 内置双占重试应成功换表，再以非法 choice 重试验清表；`:7227` 仅 ToolSearch 改为匹配时只还原 `_ToolSearch`。保留 `test_gpt_tool_mapping_failures` 坏 Base64、坏 JSON、非法结构、断帧、先好后坏整块回退和三路抛异常；逐次原样、一次脱敏 warn，坏响应后合法块仍还原。保留 `test_gpt_tool_mapping_reconfigure_windows:8071` 四种发布交错、原看门狗及 `RefreshTestGate:8058`，超时失败也放门、收回 future。
   - `test_gpt_tool_mapping_reconfigure_singletons`：仅声明 Bash、仅声明 ToolSearch 各独立跑非流和流，先验**准确改写体**。仿 `:7190-7226` 调 `plugin.reconfigure(mapping_config(f))`，`RequestBody` 用 after 的实际 `result.Body`（已 Base64），错证用同 ID 改写前的编码。非流依次省略、错证、正证，`CHECK_EQ(decoded,wire)`、`CHECK_EQ(decoded,wire)`、`CHECK_EQ(decoded,restored)`。流头为 `ChunkIndex=-1,Body=null`；重配后无头、头缺证/错证时后续 `>=0` 块原样，正证后无 RequestBody 的 SSE 块还原；另测先验头并出块再重配，下一块仍还原。新错头、重试、完成后旧证不起效。用真实 RPC 和独立预期，不直接写上下文。
2. **验证 RED（L1）**：tester 执行下列命令。旧版仍发 `tool_search`、不改 Bash/Edit，内置旧双占回退；应命中整包、别名或回程断言。
   ```powershell
   & $build -TestOnly -OutputDir $out -Case @('test_gpt_tool_mapping_all_names','test_gpt_tool_mapping_request','test_gpt_tool_mapping_routes','test_gpt_tool_mapping_roundtrip','test_gpt_tool_mapping_isolation','test_gpt_tool_mapping_reconfigure_singletons','test_gpt_tool_mapping_failures','test_gpt_tool_mapping_reconfigure_windows','test_gpt_compat_request_response_rpc','test_gpt_compat_nonstream_response_failure_passthrough','test_gpt_compat_settings_persistence_and_failure')
   ```
3. **最小实现与行为**：
   - `src/gpt_compat.cpp:75` 保持 `rewrite_named_references(JsonValue&,bool,GptToolAliases&,std::string&) → bool`。沿用 `names` 与 `occupied`，只收非空字符串；校验完全部定义记下 `names.size()` 作为声明段终点。仅 `!built_in_site` 按**声明集**选 ToolSearch 主备或双占报错；手动无目标、内置无有效声明均沿旧早退。再收对象 choice 与 `messages[].content[]` 的 `type=tool_use` 引用占位，保持原结构错误校验。仅内置按声明段原序遍历，先跳过 forward 已有原名，再从 `_`+原名逐个前置 `_` 直到 `occupied.insert` 成功，无固定名单、长度截断或数量上限。分配结束才对所有指针单次精确查正向表替换，不改容器结构，不遍历无序集合分配；成功后生成实际别名→原名反向表。
   - tester 先原样复跑第 2 步，确认单工具请求已正确换名但匹配重配证据仍回别名，再将 `src/plugin_core.cpp:1483` 的 Read/Skill 枚举判据改为 `zero_config && compat_builtin && !compat.tool_aliases.empty()`。仍由 `make_body_envelope:33` 对**最终发出的 Base64 字符串**取摘要；无映射、只换身份句、手动站不扩权。`:1288-1294,1499-1529` 保留重试清空、ID/entry_seq/尝试号与双生命周期校验、锁内整表和摘要一起发布，失效不发无表别名。
   - 不改 `rewrite_gpt_compat_request(string_view,const vector<GptIdentityReplacement>&,bool)` 和 `restore_gpt_compat_response(string_view,const GptToolAliases&,bool) → GptCompatResult`。`src/gpt_compat.cpp:148-220,236-301` 已按反向表原名区分特殊块。沿用 `src/plugin_core.cpp:41,596-695,838-935` 本地有效重配保留有摘要的表并撤销直接还原资格、非流逐包比证、流头验后沿用；`:1171-1187,136-161,1759-1779` 完成移除、停机清空。无新全局状态、持久化或 ABI。
4. **验证 GREEN / Expected（L1）**：tester 原样重跑第 2 步，11 例全绿；内置全量、手动仅旧 ToolSearch、其他零改名，重配有证精确还原、无证不猜，失败不泄露半包。

## Task 2 — 对齐 v0.9.0 构建、注册与加载版本

**目标**：生成与注册、既有版本标签一致的本地候选，不发布。**直接依赖**：无。**前序接口**：独立复用 `PluginCore::build_register_result_json() const → std::string`、现有 HTML、`get_dll_path_beside_exe() → std::string` → `LoadLibraryA`，不依赖映射接口。

**Files**：`tests/test_main.cpp:1754,1786,2338-2346,2349,2394-2397,2442,8908,8925`、`build.ps1:42`、`src/plugin_core.cpp:535-541`、`src/panel_html.hpp:10`。

1. **写失败测试**：两处注册断言改为 `CHECK_EQ(version->as_string(),std::string("0.9.0"))`，面板契约要求 `插件版本 v0.9.0`；先保留旧 DLL 定位。
2. **验证 RED（L1）**：tester 真构建并成功加载旧 DLL，断言实际 `0.8.0`、缺新版标签；不能用 `-TestOnly`。
   ```powershell
   & $build -OutputDir $out -Case @('test_rpc_register_and_reconfigure','test_dll_c_abi_end_to_end','test_panel_html_zero_config_and_auth_contract')
   ```
3. **最小实现与行为**：构建产物和测试相邻/备用路径同改 `xingchi-turn-fold-v0.9.0.dll`，注册 `metadata.Version=0.9.0`，仅同步既有页头的版本数字。不增改 UI 交互、配置、插件 ID、schema 7、ABI 或无版本字段的 `registry.json`。
4. **验证 GREEN / Expected（L1）**：tester 原样重跑第 2 步，三例全绿，实际加载新目录的 v0.9.0 DLL。

## 检查与收尾（不挂牌）

**L2 施工内局部回归**：Task 1 GREEN 后、Task 2 前，由 tester 用公共前缀执行，须全绿。检验模型、上下文、计轮/折叠和重配互锁；不证明宿主实际回传证据。

```powershell
& $build -TestOnly -OutputDir $out -Case @('test_model_resolution_is_unique_or_passthrough','test_route_context_lifecycle','test_fold_turn_thresholds_and_step','test_fold_tool_boundary_and_role_alternation','test_request_probe_decode_and_tree_counters','test_zero_config_manual_refresh_waits_for_reconfigure')
```

**L3 正常收尾**：全部 Task 绿灯后由主视口经 `workflow-finish` 亲跑。新前缀后不筛用例，须全量 `ALL TESTS PASSED.`、退出 0，记录候选哈希，不重编替换。

```powershell
& $build -OutputDir $out
if ($LASTEXITCODE -ne 0) { throw 'full suite failed' }
$dll = Join-Path $out 'xingchi-turn-fold-v0.9.0.dll'
Get-FileHash -LiteralPath $dll -Algorithm SHA256
```

**真实本机 CPA + 本地 mock**：仍由主视口在同轮执行。已核实旧模板 `C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xctf-tool-mapping-verify\verify_stream.py:6-36,39-86,88-177`（SHA256 `723bdcfdba5744d993ce0392de5b6a7031dae15138a66d68262c32804afa049a`）。它固定 v0.8.0、12 定义/4 调用，不能直接充当验收。仅在获授权的收尾阶段据此准备 UTF-8 临时副本 `$run\verify_all.py`，不改原件、不入库；模板缺失/变更或 `python -I` 缺 `psutil/jsonschema` 时停验，不联网补装。

- 副本保留 `--root/--cpa/--dll`，更新 DLL 名与注册日志 `version=0.9.0`；限定 `--tools all|Bash|ToolSearch`、`--reload normal|before|middle|nonstream`。**完整合成集**为旧 12 项 `Read,Skill,ToolSearch,Bash,Edit,Write,Glob,Grep,Agent,AskUserQuestion,WebFetch,WebSearch` 加 `DeferredToolPlaceholder,mcp__local__lookup,PowerShell,NotebookEdit,TaskCreate,TaskList,TaskUpdate`。Spec 未列抓包全部原名，按其数量与必含类型构造，不接触用户流量或声称复刻。每项有描述、非空结构化 schema 和符合 schema 的独立参数，仅模拟调用、不执行工具。
- 每场新 root，保留 `:12-25,88-136` 的独立 auth/data/profile、仅候选 DLL、宿主副本哈希校验、双层启用、合成 v8 配置和一次性假 client/upstream/管理口令。仅 `127.0.0.1`，mock 先绑定端口 0 保持监听，CPA 另取独立空闲端口并核验监听 PID；唯一 `星驰API-Local`、`gpt-6.1-sol`、上游为 mock `/v1`，`--local-model -config <本场配置>`，禁目录外源、面板更新、代理外联及请求重试。禁止读取生产配置、凭据、插件目录或联系真实上游。启动须见注册版本、首次加载与 watcher，合成 Bearer 访问本场 `GET /v0/management/plugins/xingchi-turn-fold/state` 返回 200、ready、目录与兼容均 true、路径在本场 data、唯一内置站和模型正确，候选哈希等于 L3。
- `POST /v1/messages`，normal/before/middle 流式，nonstream 客户端非流；mock 每场仅收一次 `/v1/responses`，先验 model、上游 stream、定义数和按独立原名表预设的全部前缀名，再按收到的每个名字逐项发 Responses `function_call`，含唯一 call_id、output_item、分段 arguments、completed。下游须 200，流式从 `message_start` 到 `message_stop` 无 error，按 index 核齐每个 start/stop 并拼 delta；非流查 `content[]`。两路断言 19/19 或 1/1 原名、ID、参数全等且逐项通过原 schema 校验，不用跨协议字节相等代替。
- normal 不重配；before/nonstream 在 mock 收到请求、发送响应头前重配；middle 用下游逐行读取与有界事件握手，确认首个 `content_block_start` 已到再放行重配，完成后才发第二个调用，不能只靠写出上游帧猜时序。重配沿 `:39-54` 只对本场合成配置设置既有 `refresh_interval_seconds=61`，记录先前日志偏移和 `/state.catalog_epoch`，等待新 `full client load complete`、同 PID、目录重新 ready 且 epoch 至少推进两次（`src/plugin_core.cpp:606-607,687-701,2052-2053,2119-2120,2158`：回调与非周期发布），不得重启代替。单工具两路额外验收，防止完整集中的 Read/Skill 掩盖漏存摘要。

```powershell
$verify = Join-Path $run 'verify_all.py'
foreach ($set in @('all','Bash','ToolSearch')) {
    $modes = if ($set -eq 'all') { @('normal','before','middle','nonstream') } else { @('before','nonstream') }
    foreach ($mode in $modes) {
        $caseRoot = Join-Path $run ($set+'-'+$mode)
        python -I $verify --cpa 'D:\cliproxyapi\cli-proxy-api.exe' --dll $dll --root $caseRoot --tools $set --reload $mode
        if ($LASTEXITCODE -ne 0) { throw "CPA mock failed: $set $mode" }
    }
}
```

- **失败、中断与释放**：8 场均须退出 0。就绪和重配轮询各沿模板最多 200 步；单场 mock 改单次有超时的 `handle_request()`，SSE 按本场固定事件量设显式读取步数并在超限/早 EOF 时断言失败。沿模板本地读写 10/15 秒、回收 5 秒的测试预算，握手也须有界，不改产品参数。`finally` 释放门闩、连接，仅按本单 PID 终止并等待 CPA，关闭 mock、join 并断言无残留；单次处理不用 `serve_forever` 的 `shutdown()`。端口冲突、超时、缺证、失败均停在原检查，不打印口令/原包，不转真实上游。
- **恢复与回滚**：先核基线、实际 diff、当前项及最后红绿证据；缺 RED 回该项测试先行，候选或源码变动重验受影响项并重跑全量、重新取哈希和实链。仅回撤本单可辨片段、清理本单临时资源，保留脱敏证据；不重置工作区、不碰他人文件、既有状态或线上实例。
- **终审与交付**：全量及实链新鲜绿灯后才交实际 diff 终审。有限交错及 mock 不证明所有时序或真实站点放行；重点核对声明顺序与指针有效期、手动旧边界、重试/代次守卫、摘要和流头归属、异常原子性及测试未减弱。整改由主视口直接复测再交原审查员。全票 PASS 后 `workflow-finish` 同步 `README.md:1,23,42` 的版本、内置全量/手动主备与 DLL 名，仅显式暂存本方案及本单文件/片段，核 `git diff --cached --check` 与暂存 diff 后一次本地提交。推送、标签、PR、发布、部署均须另获对外授权；本单禁止用户 key 和任何真实上游探针。
