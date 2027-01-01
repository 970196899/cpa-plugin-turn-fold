# 施工清单（总数 1）

Task 1 — 统一延迟工具声明与结构化引用的请求别名 | 直接依赖：无

## 依据、边界与实证状态（不挂牌）

- 已完整读取并服从 `D:\cliproxyapi\docs\spec-xingchi-deferred-tool-reference-alias.md:1-25`（独立审查 PASS、原工单已授权施工）。本次交付仅为方案；主视口完成方案审查前，源码、测试、构建文件只读，不调用执行技能、不建 Task、不递归派发。
- 基线已核对：`D:\cliproxyapi\cpa-plugin-turn-fold`，`main@991b70549b9a0f823307ba584b0fe026819129ae`；原有唯一未跟踪文件 `D:\cliproxyapi\cpa-plugin-turn-fold\docs\spec-boundary-system-messages.md` 禁止修改、清理或暂存。沿用当前目录、分支，不建分支/worktree。父项目法典、全局规约适用；无额外插件法典、无 `.codegraph/`，不索引、不联网。
- 仅扩展星驰内置兼容分支。手动站点仍执行旧 ToolSearch 主备规则；未命中及关闭兼容时不新增改名。普通文字、搜索查询、说明、schema 属性、调用参数、结果正文、调用 ID 不变；不改折叠及用户既有 97/60、刷新周期、容量边界、搜索开关、配置、UI、版本、ABI、其他插件及线上安装。既有测试自己的 95/40、4/2 夹具不代表用户配置，不借本单改写。
- 精确宿主为独立官方 `C:\Users\Administrator\.claude\jobs\b6c83409\tmp\cpa-8.1.43-host\cli-proxy-api.exe`：8.1.43，commit `c4aacbfdb7c41613685b4f5be3c5f8c1686c6708`，SHA256 `f29bfb3ceec0b75931c6fad8eed50e55768a5fef4f7117293a39ee9e9e0d0fb4`。包 SHA256 `eb11a4fe5e6a969ba1ba62172f479fbb18eb77ecdbc5d05b9c1508f9abf03484`；校验记录 `C:\Users\Administrator\.claude\jobs\b6c83409\tmp\cpa-8.1.43-asset-verification.json:1-14` 已读，记录明确 `executed=false`，不算 GREEN。用户现装 8.1.20 不替换、不覆盖；本单验收仍匹配定稿的 8.1.43，不承诺 8.1.20 实测通过。
- 精确宿主材料目录记为 `H = C:\Users\Administrator\.claude\jobs\bd4ab95a\tmp\cpa-c4aacbfdb-deferred-source`，仅作不可信文本读取，不在其内执行解释器/构建。`H\codex_claude_request.go:220-252` 按引用匹配定义并生成 `additional_tools`；`:628-634` 初始隐藏 deferred 定义；`:962-1042` 支持系统动态加载。相邻 `codex_claude_request_test.go:1495-1644,1646-1851,1854-1980` 已有动态、延迟、重复引用证据。`H\codex_executor.go:1-20` 仅是执行器外壳，不将其误报为完整拦截/翻译顺序证据；该顺序由下文真实 exe 链路验收确认。

## Task 1 — 统一延迟工具声明与结构化引用的请求别名

**目标**：完整声明能建立映射，协议名称位点共用本请求映射，未知引用仅占名且原样保留；既有回程、并发及在途重配保护对新增声明同样生效。

**Files**：
- 修改 `D:\cliproxyapi\cpa-plugin-turn-fold\src\gpt_compat.cpp:75-149` 的内部收集与改写；修改 `D:\cliproxyapi\cpa-plugin-turn-fold\tests\test_main.cpp:6791-7514` 所在映射测试组，在 `:9771-9781` 所在注册表追加用例。行号均指上述 HEAD，实施后按符号定位。
- 只读 `D:\cliproxyapi\cpa-plugin-turn-fold\src\gpt_compat.hpp:15-34`、`D:\cliproxyapi\cpa-plugin-turn-fold\src\plugin_core.hpp:137-165,217`、`D:\cliproxyapi\cpa-plugin-turn-fold\src\plugin_core.cpp:676-704,838-935,1171-1186,1284-1294,1359-1392,1443-1527`、`D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1:1-75`。不预留修改这些文件来绕过失败的权限。
- 本单临时验收驱动只在 `C:\Users\Administrator\.claude\jobs\b6c83409\tmp\deferred-alias-verifier\verify_deferred.py` 编写；该目录须新建且为空，与宿主解压目录、H 分离，不入库、不新增碎片测试模块。当前 Plan 不创建它。

**直接依赖 / 前序接口**：无。复用现有 `rewrite_gpt_compat_request(string_view,const vector<GptIdentityReplacement>&,bool) -> GptCompatResult`、`restore_gpt_compat_response(string_view,const GptToolAliases&,bool) -> GptCompatResult`；保持内部 `rewrite_named_references(JsonValue&,bool,GptToolAliases&,string&) -> bool` 签名。调用方向为 `PluginCore::handle_call` → after-auth 门禁 → 先折叠 → 请求改写 → 锁内同时发布 Body/反向表/执行请求摘要 → 按 RequestID 回程恢复。`:1483` 已对内置非空映射存摘要；`:1511-1521` 已检查请求序号、尝试号及双生命周期，无需新增上下文或改回程算法。

**行为白名单**（仅新位置受 `built_in_site=true` 控制；路径中的数组成员须为对象，type/role 须精确相等）：

| 类别 | 唯一允许收集的路径 | 字段 / 宿主证据 |
| --- | --- | --- |
| 既有声明 | `tools[]` | 非空字符串 `name`，原序不变 |
| 既有引用 | 对象 `tool_choice`；`messages[].content[]` 中 `type=tool_use` | `name`，维持原校验与历史占名规则 |
| 搜索引用一 | 非 system 消息的 `content[]` 中 `type=tool_reference` | `tool_name`、`name`；H 请求源码 `:454-464` |
| 搜索引用二 | 非 system 消息的 `content[]` 中 `type=tool_search_tool_result` → 对象 `content` → 数组 `tool_references[]` 中 `type=tool_reference` | `tool_name`、`name`；`:465-483` |
| 搜索引用三 | 非 system 消息的 `content[]` 中 `type=tool_result` → 数组 `content[]` 中 `type=tool_reference` | `tool_name`、`name`；`:484-528` |
| 动态完整声明 | `messages[role=system].content[type=tool_addition].tool` 为对象，`tool.type=tool_definition` → 对象 `definition` | `definition.name`；`:974-988` |
| 动态兜底完整声明 | 同上，但 `tool.type` 不是 `tool_definition`、`tool_reference`（含缺省），且 `tool.definition` 是对象 | `definition.name`；`:999-1009`；不能把 reference 附带的 definition 当声明 |
| 动态引用 | 同一系统 `tool_addition.tool`，`tool.type=tool_reference` | `name`、`tool_name`；`:989-998` |

- 引用节点的两个名称字段各自仅收非空字符串并精确查表；不补字段、不删除影子字段、不改空白/大小写或宿主字段优先级。两字段同时存在时都属于该节点的名称位点，分别占名/复用映射，未知者保持原值；绝不以其中一个名称猜测另一个。搜索宿主优先 `tool_name`，动态引用优先 `name`，两者的回退及原有空值保持不变。
- 动态声明资格为允许路径中的 definition 对象及非空字符串 name；不额外强制 description/schema，也不把孤立引用升级为声明。不扩展 `tool_removal`、非 system 的 `tool_addition`、顶层 `system` 中的伪动态块、嵌套 tool_result 内的搜索结果对象、字符串化 JSON 或任意递归位置。

### 1. 写失败测试

只向既有 `tests/test_main.cpp` 追加以下三个 `void test_*()` 并注册，不删改既有边界。复用 `ZeroConfigFixture:5823`、`mapping_providers:6791`、`mapping_request/response:6865-6882`、`mapping_reply/start/frames:6969-6991`、`MappingHook/MappingRpcResult/mapping_worker:7247-7268`、`mapping_config:7271`。预期从输入副本按固定下标填写，不能由实际改名结果反推。

- **`test_gpt_tool_mapping_deferred_references`**：白名单三种搜索入口逐个覆盖 `tool_name`、`name`、双字段及重复引用。定义 Read（deferred）/ToolSearch，断言 `CHECK_EQ(result.body,json_stringify(expected))`、`CHECK(result.tool_aliases == GptToolAliases({{"_Read","Read"},{"_ToolSearch","ToolSearch"}}))`；精确预期同时改声明、choice、历史调用及该入口的已知引用。仅声明 Foo、未知搜索引用 `_Foo`、已撤下历史调用 `__Foo` 时必须发 `___Foo`，反向表**只有** `___Foo→Foo`，两占位名称和重复引用原样。无任何声明、仅未知引用时，`CHECK(!r.changed && r.error.empty() && r.tool_aliases.empty())` 且 `CHECK_EQ(r.body,raw)`，本例 replacements 为空。
- **`test_gpt_tool_mapping_dynamic_additions`**：typed definition、default/fallback definition、动态引用及 name/tool_name 两字段逐项覆盖；顶层 tools 分别缺失、空数组、只有缺名/空串/非字符串名对象，动态完整声明仍建表。仅内联 InlineRun 时断言反向表只有 `_InlineRun→InlineRun`；同请求声明前后的同名引用及历史调用都变 `_InlineRun`。`tools=[Foo,Foo,_Foo]` 固定期望 `[__Foo,__Foo,___Foo]`；`tools=[Foo]` 再内联 `_Foo` 固定期望 `[__Foo,___Foo]`，重复完整声明和引用复用原映射，定义其余内容原样。仅未知动态引用、reference 附带伪 definition、非 system addition、tool_removal、错 type/容器/空名均不建表。以整包预期覆盖 schema.properties 中的 name/tool_name、description、query、input、结果文字、文本 JSON 和上述排除结构不动。`rewrite_gpt_compat_request(raw,{},false)` 验新节点全部原样，旧 ToolSearch 改名仍按旧规则。
- **`test_gpt_tool_mapping_deferred_rpc`**：用真实 PluginCore RPC 和新增混合夹具，不直接写 RouteContext。每次先断言 `rc==0`、`ok==true` 和 after 的整包解码结果，再发固定预期回包。覆盖下列有限矩阵。
  - 内置命中：搜索结果已知引用和 inline-only 声明（无顶层 tools）分别跑非流、裸 JSON 流块和 SSE；`CHECK_EQ(decoded,expected_response)`，只恢复映射命中的 `tool_use.name`，逐项核 ID/input/结果；未知别名、普通块、delta 及非 ToolSearch 的 server/mcp 特殊块不改。
  - 手动已选站点仍只改原有声明/choice/tool_use 的 ToolSearch，不因新增引用占名切换主备、不改新增节点；未选 Other、非 claude 来源、非 gpt 模型及关闭兼容均 `check_gpt_request_passthrough(out,raw)`，回程不借用内置表。开关/手动名单沿 `test_gpt_tool_mapping_routes:7056-7066` 取当前 revision 后保存，不改配置法典。
  - A/B 并发各发 inline InlineRun；B 多一个**未知引用** `_InlineRun`，固定期望 A 发 `_InlineRun`、B 发 `__InlineRun`。用同一混排回包交叉返回，分别精确恢复 InlineRun，不恢复另一请求别名；工作线程只返回 `MappingRpcResult`，断言在收回 future 的主线程执行。完成/失败/取消、陌生 ID、同 ID 重试后旧表均失效。
  - inline-only 单独覆盖非流重配前发出、流头前重配、已收到首块后重配：RequestBody 必须取实际 after `result.Body` 的 Base64 字符串。省略/改写前错证时 `CHECK_EQ(decoded,wire)`，正证时 `CHECK_EQ(decoded,restored)`；流头为 `ChunkIndex=-1,Body=null`，通过后后续 `>=0` 块无需重复证据。新尝试换体后拒绝旧证、接受新证；完成后正证也不得复活映射。
  - 有效混合请求后同 ID 发坏 JSON、非法 tools、非法 choice；断言整包原样、一条脱敏 warn、旧表清空。新引用容器/definition 类型不符按宿主忽略，不把它们变成新的整包拒绝条件。`MappingHook` 在请求发布前抛异常或触发完成/重配，断言未发布半包/残表；响应异常或好帧后坏帧整块透传，下一合法响应仍按原表恢复。保留原失败测试，不扩大错误日志内容。
- 测试访问 JSON 前先验解析、类型、长度，失败立即 return；CHECK 本身不短路，容器比较用 `CHECK(a == b)`。并发用既有 `ScopedTestWatchdog(20000)`；门闩沿既有 2 秒进入/4 秒释放检查，失败也释放并收回 future；就绪轮询调用 `wait_for_gpt_compat_ready(...,200)`。任何新循环/生成器均遍历固定矩阵或显式 max_steps，耗尽必须 CHECK(false)/抛异常。
- 同步准备下节临时驱动的正向断言；它只负责本单独立宿主验收，不复制旧凭据或硬编码旧 DLL 哈希。旧 `C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xctf09-36f5ce8a30aa4a2bb4ad13efa091bdea\verify_all.py:12-25,51-164` 的隔离、帧和 v8 合成配置逻辑可参考，旧 8.1.15 结果不可当证据。

### 2. 验证 RED

以下为**后续施工**命令，当前 Plan 不运行。Task 内 L1、宿主 RED/GREEN、L2 均由 tester 在隔离沙盒进程运行；只读冻结的仓库源码，产物独立，不创建 git worktree。公共前缀由该轮执行者在 PowerShell 5.1 中执行一次；把 `$run` 绝对路径连同四要素战报（范围/命令、退出码、关键断言、证据路径）交回主视口，后续沿用，不重新猜路径。

```powershell
$ErrorActionPreference = 'Stop'
$repo = 'D:\cliproxyapi\cpa-plugin-turn-fold'
$build = Join-Path $repo 'build.ps1'
$job = 'C:\Users\Administrator\.claude\jobs\b6c83409\tmp'
Get-ChildItem -LiteralPath $job | Out-Null
$run = (New-Item -ItemType Directory -Path (Join-Path $job ('deferred-alias-'+[guid]::NewGuid().ToString('N')))).FullName
$env:TEMP = (New-Item -ItemType Directory -Path (Join-Path $run 'temp')).FullName
$env:TMP = $env:TEMP
$old = Join-Path $run 'baseline'
$unit = Join-Path $run 'unit'
$candidate = Join-Path $run 'candidate'
$host843 = 'C:\Users\Administrator\.claude\jobs\b6c83409\tmp\cpa-8.1.43-host\cli-proxy-api.exe'
$verify = 'C:\Users\Administrator\.claude\jobs\b6c83409\tmp\deferred-alias-verifier\verify_deferred.py'
$cases = @('test_gpt_tool_mapping_deferred_references','test_gpt_tool_mapping_dynamic_additions','test_gpt_tool_mapping_deferred_rpc')
& $build -BuildOnly -OutputDir $old
if ($LASTEXITCODE -ne 0) { throw 'baseline build failed' }
& $build -TestOnly -OutputDir $unit -Case $cases
if ($LASTEXITCODE -ne 1) { throw 'unit RED must exit 1 on target assertions' }
python -I $verify --cpa $host843 --dll (Join-Path $old 'xingchi-turn-fold-v0.9.0.dll') --root (Join-Path $run 'host-red') --entry result --transport nonstream --reload none
if ($LASTEXITCODE -ne 1) { throw 'host RED must be the target discovery assertion' }
```

**Expected RED**：原实现编译成功，选例可识别；出现新增断言 `[FAIL]` 和 `FAILED:`、退出 1（未改搜索引用、未收内联声明/未知引用占位）。旧 DLL 宿主首轮确实完成搜索调用及回程恢复，第二轮真实上游请求缺少目标 `additional_tools`，驱动记录 `failure_kind=additional_tools_missing_at_discovery` 后退出 1。构建失败、未知选例（2）、宿主未就绪、端口冲突、超时、错误版本、驱动异常均不算目标 RED；先修验收设施，不能开始最小实现。保留 `$old` DLL 及哈希，不用新产物覆盖它。

### 3. 最小实现

- 只在 `gpt_compat.cpp:75` 内扩展收集。手动分支保持现有 tools 缺省/空声明早退、按顶层声明选 ToolSearch 主备、原有 choice/tool_use 占位及错误边界；新增位置绝不能流入手动的 occupied 或 names。
- 内置分支：tools 若存在仍沿旧规验证数组及对象项；不能再以“缺少 tools / 顶层无有效名字”提前返回。先收顶层定义，再按 messages/content 原序收白名单两类动态完整声明，将其组成**声明段**；声明段为零才沿旧无声明逻辑返回。再收对象 choice、历史 tool_use、三类搜索引用和动态引用，所有有效原名先进入 occupied；引用没有建表资格。只在明确路径访问对象/数组，不递归通扫 name/tool_name，不解析 text/query/input/schema/字符串结果。
- 保持原 `vector<JsonValue*> names` 与声明段终点思路，允许一个局部“引用两字段”收集器，但不新增公开类型/模块。采集与分配期间不增删 JSON 容器；按声明段首次出现顺序建 forward，同名完整声明复用。每名从 `_`+原名开始前置 `_`，直到 occupied 插入成功，不排序、不遍历无序表决定顺序、不设置长度/数量 cap。
- 最后才逐指针用**原名**一次查 forward 改写；未知引用原样，不二次连锁替换。成功后返回实际 alias→original 表；出错沿现有整包原样与告警策略，不返回半套改名结果。`gpt_compat.hpp`、PluginCore 的锁、摘要、重试清表、重配和回程逻辑不变；新增完整声明自然进入现有非空映射摘要路径。

### 4. 验证 GREEN / Expected

同一 tester 进程环境、同一 `$cases`，原样重跑 L1，再用新 DLL 原样执行同一个宿主目标断言。

```powershell
& $build -TestOnly -OutputDir $unit -Case $cases
if ($LASTEXITCODE -ne 0) { throw 'unit GREEN failed' }
& $build -BuildOnly -OutputDir $candidate
if ($LASTEXITCODE -ne 0) { throw 'candidate build failed' }
python -I $verify --cpa $host843 --dll (Join-Path $candidate 'xingchi-turn-fold-v0.9.0.dll') --root (Join-Path $run 'host-green') --entry result --transport nonstream --reload none
if ($LASTEXITCODE -ne 0) { throw 'host GREEN failed' }
```

**Expected**：三例 `ALL TESTS PASSED.`、exit 0；完整声明和白名单引用一致，未知引用防撞但不建表；手动及未命中负例不变，异常无半包，非流/流式、并发和在途重配通过。新 DLL 在真实 8.1.43 上通过三次请求的同一断言，`host-green/result.json` 为 pass，不能以单次改名字符串代替。

## 独立真实宿主验收契约（不挂牌）

**驱动接口与证据**：`verify_deferred.py --cpa <精确exe> --dll <本轮DLL> --root <不存在的新目录> --entry result|standalone|search_result|definition|fallback|dynamic_reference --transport nonstream|stream --reload none|before|middle`。本节参数为确定的临时驱动接口，不声称驱动现已存在。所有请求/预期、运行配置、进程和证据由此驱动生成；以 UTF-8 留存 root 下 `config.yaml`、`host.log`、`upstream-0.json` 至 `upstream-2.json`、`client-0.json` 至 `client-2.json`、`result.json`（case/版本/commit/宿主及DLL与驱动SHA256/PID/端口/断言/重配前后epoch/退出码/释放状态）。配置与包只含虚构数据；共享战报不附任何口令。

1. **隔离与版本**：先核验传入 exe SHA256 等于本方案固定值，复制至新 root，再核对副本；DLL 名维持 `xingchi-turn-fold-v0.9.0.dll`，复制到 `root/plugins/windows/amd64/`，仅此一 DLL，记录来源及副本同哈希。脚本放在上述独立 verifier 目录，`python -I` 从受信仓库/作业临时目录运行，不在解压目录或 H 内运行。root 中另建空 auth/data/profile/home/tmp。子进程 cwd=root，只从环境继承 Windows 运行必需项；覆盖 HOME/USERPROFILE/TEMP/TMP 到 root，清除生产/代理/数据库/远程存储配置入口，代理环境使用不可达环回、NO_PROXY 仅 localhost/127.0.0.1；显式设置子环境 `ENABLE_TOOL_SEARCH=true`。不读取/更改 `D:\cliproxyapi\.claude\settings.local.json`。
2. **端口和合成配置**：mock 先绑定 `127.0.0.1:0` 并保持监听；宿主另以 bind(0) 选独立空闲端口，启动后用 psutil 核对该监听确属新 PID。若抢占直接失败，不杀占用者、不换用户端口。生成 config-version=8 的最小 JSON/YAML：`server` 含新 UUID server-id、环回 host/新 port、discovery.enabled=false、kv-store.disabled=true；`models.catalog/codex-catalog/devin-catalog=''`；`management` 为新假 secret-key、allow-remote=false、disable-control-panel=true、disable-auto-update-panel=true；`access.api-keys` 是新假客户端 key，`oauth.auth-dir` 指向本场空目录，`routing.retry.request-retry=0`。唯一 `api-keys.codex` 站点名「星驰API-Local」，模型 `gpt-6.1-sol`，base-url 为本场 mock `/v1`，keys 中新假 upstream key、proxy-url=direct。`plugins.enabled=true,dir=root/plugins,configs.xingchi-turn-fold.enabled=true`，插件 data-dir=root/data、target_name_prefix=''、trigger_turns=97、keep_turns=60。三个 key 各用 `secrets.token_hex(16)` 生成并加 local-client/local-upstream/local-admin 标识；不加载旧配置、旧 state 或真实 key。
3. **启动与门禁**：驱动实际启动 `[root/cli-proxy-api.exe,'--local-model','-config',root/config.yaml]`，stdin=DEVNULL，日志仅入本场文件。最多 200 步、每步 0.05 秒等候，逐步同时检查进程是否退出及失败日志；断言 banner 8.1.43/c4aacbfdb、plugin registered/version=0.9.0、full client load complete、file watcher started。只向本场 `/v0/management/plugins/xingchi-turn-fold/state` 使用本场假管理口令，断言 ready、gpt_compat_catalog_ready=true、gpt_client_compat=true、state_file_path 在 root/data、唯一内置站与模型正确。搜索开启不仅靠环境变量：下列实际请求必须包含可调用 ToolSearch 和 defer_loading=true 的完整待加载定义，不能关闭搜索或取消延迟来取绿。
4. **固定三轮正常链路**：客户端只 POST 本场 `/v1/messages`；mock 仅接受三次 `/v1/responses`，固定 stage=0/1/2，拒绝第四次；上游按实际 Codex 路径返回有限 Responses SSE（两段 arguments、added/delta/done/completed），客户端按 transport 解析 Messages JSON/SSE。
   - stage 0：非延迟 ToolSearch，deferred TaskRun/NeverLoaded（均有完整 object schema）；普通查询 `select:TaskRun`。typed/fallback 两场查询改为 `select:InlineRun`，InlineRun **不在顶层声明**。mock 断言顶层只有 `_ToolSearch`、无 additional_tools，返回 `_ToolSearch` 调用；客户端必须收到原名 ToolSearch、原 query 和唯一调用 ID。驱动以本地固定工具目录模拟执行该搜索，不实际运行任何任务工具。
   - stage 1：回填刚收到的 assistant 调用和配对 tool_result。result 场用 `tool_result.content[].tool_reference`；standalone 场配对结果后加独立 tool_reference；search_result 场配对结果后加 `tool_search_tool_result.content.tool_references[]`；dynamic_reference 场配对结果后加 system/tool_addition/tool_reference；definition/fallback 场分别加 system 下 typed/default 的 InlineRun 内联完整定义。引用含重复目标及未知 `GhostOnly`，同时保留 NeverLoaded 未搜索。mock 必须检查真实请求 `input[]` 中目标 additional_tools 正好一次、在首轮搜索 function_call_output 之后、role=developer、定义 type=function、名称是固定预设 `_TaskRun`/`_InlineRun`、parameters 为可解析 schema、无 input_schema/defer_loading，并用 jsonschema 校验固定参数 `{"task":"local-only","name":"TaskRun"}`。schema 为 object，task/name 为 string 且 required，两字段外不允许额外属性；name 的文字不改。顶层 tools 与 stage 0 相同，NeverLoaded/GhostOnly 不得进入任何实际工具定义。mock 返回目标工具调用及第二次 `_ToolSearch` 调用，客户端两者均恢复原名且参数/ID 全等。
   - stage 2：用 stage 1 **实际下游调用**追加历史，返回目标的固定结果正文及第二次搜索结果（重复同工具引用；内联场只重复动态 reference，不重复完整定义）。mock 断言历史 function_call 的名称与唯一补充定义相等、arguments JSON 等于固定参数、两个调用的 call_id 对应、结果正文与查询原样；整个 input 中目标补充定义仍只有一次，未搜索工具仍隐藏，既有前缀顺序不变。随后只返回最终文字 `local-complete`，客户端无错误且完整结束。不以宿主接受 HTTP 200 代替这些结构/参数断言。
5. **在途重配**：before 在 stage 1 捕获请求后、写响应头前重配；middle 仅用于 stream，先确认客户端已接收目标 `content_block_start`，再重配后发送第二个 ToolSearch 调用，不能以 mock 已写数据替代下游握手。只把本场合成配置中的既有 refresh_interval_seconds 改为 61 触发 watcher；取重配前日志偏移/epoch，最多 200 步确认新 full client load complete、同 PID、目录重新 ready 且 epoch 至少 +2；不重启代替，不改线上数值。两段回程继续恢复准确原名；无证/错证负例由 L1 的真实 RPC 覆盖。
6. **有限读取与释放**：HTTP 每次读写 timeout=10 秒；SSE 每次响应最多 `32+30*max(1,本次预设内容块数)` 行，必须见 message_start/message_stop、逐 index 成对 start/stop、arguments 拼接可解析，无 error；提前 EOF 或用尽预算即 assert 失败。mock 用固定三次有超时的 handle_request()，不启用无界 serve_forever。握手最多 10 秒。finally 无论成功/断言/中断都释放门闩、关闭连接、终止并等待**本场 PID 及其子进程**（5 秒后仅对本场进程 kill 并 wait）、关闭 mock、join 并断言无存活线程/端口；不得按进程名杀用户宿主。结果区分产品断言与启动/配置/超时错误；只有 stage 0 成功且 stage 1 捕获到请求但缺目标 additional_tools，才以目标 RED 的 failure_kind 退出 1；完整成功退出 0，其他失败退出 2。

## 分级检查、失败恢复与收尾（不挂牌）

- **L1，Task 内**：tester 按第 2/4 步，同一既有测试文件、同三选例 RED/GREEN；独立宿主目标场景各跑一次旧/新 DLL。只读核实的工具链、Python -I 可导入 psutil/jsonschema 已是输入资产；若执行时缺失立即停验，不联网安装、不寻找/下载另一宿主或 Go 构建。
- **L2，Task GREEN 后**：tester 在独立输出运行以下受影响回归；全部须 exit 0，不用它替代 RED/GREEN。

```powershell
& $build -TestOnly -OutputDir (Join-Path $run 'regression') -Case @('test_gpt_tool_mapping_request','test_gpt_tool_mapping_all_names','test_gpt_tool_mapping_routes','test_gpt_tool_mapping_roundtrip','test_gpt_tool_mapping_isolation','test_gpt_tool_mapping_reconfigure_singletons','test_gpt_tool_mapping_failures','test_gpt_tool_mapping_reconfigure_windows','test_gpt_compat_request_response_rpc','test_gpt_compat_nonstream_response_failure_passthrough','test_gpt_compat_settings_persistence_and_failure','test_route_context_lifecycle','test_fold_turn_thresholds_and_step','test_fold_tool_boundary_and_role_alternation','test_zero_config_manual_refresh_waits_for_reconfigure')
if ($LASTEXITCODE -ne 0) { throw 'affected regression failed' }
```

- **最终验收，主视口亲跑**：全部施工检查通过后交 `workflow-finish`，沿已记录 `$run` 设置独立 TEMP/TMP，执行下列完整构建/全套及真实宿主矩阵，使用同一最终 DLL，不借旧 8.1.15 或候选绿灯结单。每场 root 必须此前不存在。

```powershell
$final = Join-Path $run 'final'
& $build -OutputDir $final
if ($LASTEXITCODE -ne 0) { throw 'final full suite failed' }
$dll = Join-Path $final 'xingchi-turn-fold-v0.9.0.dll'
Get-FileHash -LiteralPath $dll -Algorithm SHA256
foreach ($entry in @('result','standalone','search_result','definition','fallback','dynamic_reference')) {
    foreach ($transport in @('nonstream','stream')) {
        python -I $verify --cpa $host843 --dll $dll --root (Join-Path $run ('final-'+$entry+'-'+$transport)) --entry $entry --transport $transport --reload none
        if ($LASTEXITCODE -ne 0) { throw "host final failed: $entry $transport" }
    }
}
foreach ($entry in @('result','definition')) {
    foreach ($transport in @('nonstream','stream')) {
        python -I $verify --cpa $host843 --dll $dll --root (Join-Path $run ('final-'+$entry+'-'+$transport+'-before')) --entry $entry --transport $transport --reload before
        if ($LASTEXITCODE -ne 0) { throw "host reload failed: $entry $transport before" }
    }
    python -I $verify --cpa $host843 --dll $dll --root (Join-Path $run ('final-'+$entry+'-stream-middle')) --entry $entry --transport stream --reload middle
    if ($LASTEXITCODE -ne 0) { throw "host reload failed: $entry stream middle" }
}
```

- **正常**：全套测试及 18 场宿主矩阵新鲜 exit 0，证据哈希与实际 DLL 一致后才发终审。无 pytest 依赖；若后续确需 pytest，必须带 `-q --tb=line --maxfail=3`，不得把本计划 C++/真实宿主断言改成 Mock 自证。
- **失败**：目标断言红灯是施工证据，其余失败按原检查定位；宿主不支持已列结构、精确 exe 变化、需要新增业务规则时停止并回传，不改宿主/Spec、不关搜索、不放宽断言、不新增自动重试或硬性 cap。任何候选变化均使其旧哈希和验收证据失效。
- **中断与恢复**：finally 先回收本场资源，保存脱敏证据；恢复前核方案摘要、HEAD/status/本单实际 diff、最后完成步骤、RED 与 GREEN 的源码/DLL归属。缺 RED 回到测试先行；不能唯一识别当前 Task/文件边界时停在施工门禁。只有一个施工 Task，禁止以旧产物或半轮测试标记完成。
- **回滚边界**：本单不部署，无需回滚用户安装。仅撤回本单可辨源码/测试片段或弃用本单候选，保留方案和必要证据；不得 reset 工作区、覆盖旧 DLL、删除其他工单/用户文件或碰生产配置。测试子进程不再需要才停止，临时驱动与记录保留至复核完成。
- **终审与提交**：主视口拿到最终新鲜 exit 0 后新建唯一 reviewer，携实际 git diff 与证据；重点审名称路径/字段优先级、声明顺序、未知引用占位、指针有效期、错误原子性、摘要归属、并发/生命周期守卫以及测试未削弱。有限交错与本地 mock 不证明全部线程时序、真实上游业务放行或 8.1.20 兼容性。REJECT 由原执行者整改，主视口亲跑受影响收尾复测及对应宿主场景，交原 reviewer 复核。
- 全票 PASS 后仍由 `workflow-finish` 做必要文档同步与一次本地提交：本单无新公共配置/模块/UI，不修改法典；在 `D:\cliproxyapi\cpa-plugin-turn-fold\README.md:23-25` 就地补充“内置延迟搜索引用及动态完整声明同表同步”，不更改版本/部署口径。显式暂存本方案、本单源码/测试及该文档片段，核 staged diff/check，排除既有未跟踪文档、临时驱动、证据、DLL及他人改动。不推送、不发布、不安装；这些检查、终审、同步与提交均不占施工编号。

## 提审前自查（不挂牌）

- 清单总数=1，连续编号，仅一个同名 Task 正文，直接依赖=无，与接口依赖一致；最终验收/终审/提交未混入 Task。
- 已覆盖完整白名单、声明资格/顺序、未知引用、精确预期、同范围 RED/GREEN、真实 additional_tools、未搜索延迟、两种回程、并发/重配、失败/中断/恢复/回滚；未新增源码、测试或配置文件。
- 本 Plan 仅完成静态核实与方案落盘；不存在本轮测试 GREEN、宿主运行或审查 PASS 的宣称。主视口提审时再次核对清单/标题/依赖，并随方案绝对路径传递本次文件 SHA256；未过方案门禁不得施工。
