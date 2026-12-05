# 历史折叠管理面板与供应商／模型规则实施方案

> **状态：方案 A 已通过方案审查，实施、验收与代码终审均已完成（PASS）。** 最终验证与保留边界见 `docs/acceptance-provider-model-panel.md`。

**路线裁决：** 纯插件，不改 CPA 8.1.15 或路由；`m` 与字面 `m(high)` 共用别名、宿主输出不能唯一反推配置模型时一律透传，两种配置顺序都不认定首项归属。CPA 路由更新、插件回调与凭据重建并非一个切换点（`sdk/cliproxy/service_config.go:228`、`:252`、`:269`）。回调前极短窗口不承诺零误折，标准操作为先停用相关规则并确认运行停用，才改宿主配置；未获停用确认不得提交变更。回调后立即暂停，确认宿主应用和目录就绪才恢复；拿不到确认即受控重启，重启后就绪再启用。

**Goal:** 为 `xingchi-turn-fold` 增加 CPA 内嵌「历史折叠」管理面板，并把运行时命中条件收敛为实际供应商与显式模型的双重匹配，同时无损迁移旧配置、保持折叠算法不变。

**Architecture:** 保留现有 C++17 DLL、`PluginCore` 和 `folder.cpp`。新增供应商目录、v2 规则配置、管理路由和静态 HTML，配置读写通过已验证的 CPA v8 管理接口完成，运行热路径只读取不可变匹配快照。供应商目录以现有插件配置中的 `management_url` 与 `management_key` 获取，浏览器令牌不转发到 CPA，也不读取宿主登录存储。

**Tech Stack:** C++17、MSVC、WinHTTP、现有 JSON/YAML 解析器、原生 HTML/CSS/JavaScript。构建入口为 `build.ps1`，单元测试为 `tests/test_main.cpp`，本地联调使用 CPA 8.1.15 合成配置。

**Spec:** `docs/spec-provider-model-panel.md`

## 全局约束

- 不修改 `src/folder.cpp`、折叠步长、内容保真、system/developer 边界、路由优先级或模型映射。
- 保留触发与保留轮数的既有合法性约束 `trigger_turns >= 2`、`keep_turns >= 1`、`keep_turns < trigger_turns`，不新增隐式上限。
- 规则和参数只写运行 CPA 的 `plugins.configs.xingchi-turn-fold`，不创建独立规则文件，不改其他插件或供应商配置。
- 继续使用已配置的 `management_url`、`management_key`；新增 `management_server_id` 由用户通过可信 CPA 插件配置页独立核实填写。缺号零连接、零口令；首次响应编号不匹配后锁住所有后续管理读写（含手动刷新），只接受插件配置页修正，不自动采信。首次鉴权仍依赖字面环回或正常校验证书的 HTTPS，浏览器口令永不转发。
- 宿主重载事件到达立即暂停规则匹配并透传；目录刷新失败或应用未确认均保持暂停。已停用的规则不自动启用。回调前极短窗口按 Spec 第 15、25 行走人工先停用再变更流程，不验收该窗口零误折。
- 敏感字段只在内存中使用并及时清零，不进入管理响应、HTML、测试日志或普通日志。
- 所有异步测试桩有最大步数和明确超时。先取得局部红灯，再实现绿灯。全量回归由主窗口执行。
- 当前仓库在 `main`。未获用户明确授权建立功能分支前不提交，不推送、不部署、不发 Release。

## 已验证的宿主事实

- 目标程序是 CPA 8.1.15，提交 `720de54a1f26acd9dc50b08ae7132ba5ba2fbc80`。合成环回实例已验证 v8 配置接口的 `ETag`、`If-Match` 和磁盘 CAS。旧 ETag 返回 412，新 ETag 更新返回 200，未知字段、旧字段、`enabled`、`priority` 和其他插件节点保持不变。目标源码确认仅通过管理鉴权后的响应返回 `X-Cpa-Server-Id`；因此新增独立配置 pin，并限定 HTTP/HTTPS 传输，但不声称 pin 可在首次 Bearer 请求前认证本机服务。信任边界仍是经用户配置的 loopback 服务或经证书验证的 HTTPS 端点。
- 现有显式管理连接在未打开插件面板时可完成首个请求的后台刷新。重启后的首个请求、凭据轮转、供应商重排和 `plugin.reconfigure` 已在合成环境中验证。
- 目标宿主的路由流程先得到认证前拦截事件，再得到认证后事件；两者提供相同 `RequestID`。认证前 `Model` 是模型路由后的执行模型，`RequestedModel` 保留客户端原始名；认证后再提供实际选中的 `selected_auth_id`、上游 `Model`、`RequestedModel`、`SourceFormat` 和 `ToFormat`。实现可按 RequestID 关联两阶段，不改变 CPA 路由。
- `Model` 可能包含宿主保留的推理后缀，且配置中也可以存在字面括号模型。必须以认证前路由后的模型为别名解析输入，再用同一认证快照中的实际认证后 `Model` 过滤候选；原始客户端名只能作为别名解析上下文，不能单独判定目标。无法唯一重建宿主针对该凭据的有效路由模型、配置顺序去重结果或后缀解释时透传，禁止无条件剥尾或把原始请求模型误作路由结果。

**本轮用户补充（2026-12-05）**：用户已明确同意新增“目标 CPA 实例编号”并在缺失/不符时拒绝后台连接和保存。字段落在原插件节点 `management_server_id`，不另建文件；由CPA插件配置表单填写，历史折叠页只显示待配置/不匹配状态。不改已批准的供应商＋模型业务范围。系统Edge/Chrome与Node24 CDP已在本机确认可用。

**新增路由实证**：临时合成router将客户端 `pa/route-a(high)` 改为 `pa/literal`；观察器捕获同RequestID的 before.Model=`pa/literal`、after.Model=`gpt-5.4(high)`、原始RequestedModel不变。隔离驱动最新exit0，记录为 `$CLAUDE_JOB_DIR/tmp/evidence8115-20261205/evidence.json`，未触碰生产路由。

## Review Focus

- 同一供应商多凭据轮转后仍全部命中，其他供应商同名模型不命中。
- 共享别名池实际选中未勾选模型时透传，配置顺序和重试不会扩大模型范围。
- 字面模型 `m(high)` 与推理后缀请求无法唯一解释时透传，不盲目去括号。
- 条件保存遇到并发修改返回冲突；任何不能证明“未落盘”的响应（包括部分 HTTP 500、取消或连接中断）都先按提交标识回读，磁盘已写但运行重载未确认时不得报告已生效。
- 失效供应商、失效模型、不可定位旧凭据和无模型规则可见但不生效，重启和再次升级不复活。

---

## 文件职责

- 修改 `src/local_http.hpp/.cpp`。保留旧 `LocalHttpGetFn`，增加带方法、请求体、`If-Match` 和响应头的本机 HTTP 请求函数，继续禁用代理、重定向，并保证取消和句柄清理。
- 修改 `src/provider_autodetect.hpp/.cpp`。复用现有 Fail-Closed YAML DOM 与 CPA 稳定凭据 ID 逻辑，增加供应商、凭据、模型和别名目录解析。旧三类匹配函数保持兼容，新增家族须以目标版本合成配置和源码逐族测试。
- 修改 `src/config.hpp/.cpp`。增加 v2 字段、规则序列、迁移标记、宿主字段保留信息、预期 `management_server_id` 及模型请求解析辅助。旧 v0.2.x 扁平配置仍可读取；缺号冷启动无任何后台连接，Legacy 仅匹配本地手填凭据，不推断名称前缀归属；已迁移配置不得回退到旧名单。
- 新增 `src/management.hpp/.cpp`。负责目录到运行快照的编译、迁移、v8 PATCH 条件写、管理路由、状态投影和敏感字段过滤。
- 新增 `src/panel_html.hpp`。嵌入单页面板，提供 Spec 要求的按钮、弹窗、状态和参数控件，不包含密钥；若 `management_server_id` 未配置，明确提示在 CPA 插件配置页填入经核实的实例编号，不执行后台管理请求。
- 修改 `src/plugin_core.hpp/.cpp`。接入 v2 配置、后台刷新、管理方法、不可变运行快照和双重匹配。保留旧构造函数适配已有测试。
- 修改 `build.ps1`。加入新增源文件，并提供 `-BuildOnly`、`-Case` 或等价的精确构建与靶向测试入口，避免干净目录加载旧 DLL。
- 修改 `tests/test_main.cpp`。保留全部既有边界用例，补充新用例和 `--case` 分发。HTTP 桩按 Content-Length 有界读完请求体。
- 施工中同步 `README.md`：只记录最终目录中的新增 management/panel 文件、历史折叠菜单操作、v2保存位置和 `management_server_id` 必填/身份校验边界、原配置迁移及测试命令；不复述规划经过、不保存真实编号或密钥。
- 不修改 `src/folder.cpp`、父项目 `AGENTS.md` 或已定稿Spec。新增实例编号是本轮用户明确批准的增量，需回告需求窗口归档。

---

## 实现接口与并发契约

- 目标身份信任边界：`management_server_id` 必须在任何自动后台管理连接前由用户从可信 CPA 管理界面独立核实并填入。请求使用该 pin 校验认证后响应。HTTP 只能连字面环回；HTTPS 才可访问其他地址且必须通过系统 CA/主机名验证。首次请求前的端点真实性来自用户显式配置的 loopback/TLS 端点，不声称响应 pin 能防住首次请求的本机服务冒充。不得静默信任首次返回的 ID。
- HTTP 类型固定为 `HttpRequest { std::string method, url, bearer_token, body, if_match, expected_server_id; }` 和 `LocalHttpResult`（原字段另加 `etag`、`server_id`）。`LocalHttpRequestFn = std::function<LocalHttpResult(const HttpRequest&, std::shared_ptr<HttpCancelState>)>`，仅支持固定管理路径与 JSON 请求体，不开放浏览器任意头或任意目标；默认 TLS 证书校验、禁重定向。HTTP 仅允许 `127.0.0.1`/`[::1]` 字面地址，HTTPS 按正常证书链验证。旧 GET 是薄封装。
- 管理客户端统一门禁：先本地验证显式地址、口令与预期 UUID；缺失或无效零连接、零口令，不回退默认地址。首个鉴权请求仅为 `GET /v8/management/server/server-id`，响应头及正文的 UUID 须与用户已核实的值相等（按 CPA 规范化）。配置 GET/PATCH 仍须核对响应身份。首次不符在短锁内置失败状态、废弃目录与旧回包、取消排队读写；背景周期、原配置重复回调、面板打开和「刷新供应商」均不得重试，也不得重新认证、迁移或保存。仅当插件配置页确实修正地址、口令或预填编号后，按新配置代次重新校验，不拿响应自报值改配置。401/403 停发并报鉴权失败。编号在首次认证响应后验证，不保证发口令前能识别错端口。
- 目录解析入口为 `bool extract_provider_catalog(std::string_view, ProviderCatalog&, std::string*)`。为配置模块暴露同一解析器的 `bool parse_yaml_to_json(std::string_view, JsonValue&, std::string*)`，AST 和含密钥临时 JSON 有 RAII 清零；不得拷贝一套 YAML 解析器。
- `FoldRule` 包含 `id, provider_key, provider_type, provider_name, base_url, models, enabled, pending_provider, legacy_auth_ids`；v2 标记为 `config_version: 2, rules_migrated: true`。模型名保留大小写和字面括号，`id` 使用随机且唯一的十六进制串，不依赖列表位置。
- 迁移函数签名为 `PluginConfig migrate_legacy_config(const PluginConfig&, const ProviderCatalog&)`，实现归 `management.cpp`，在 Task 3 建立文件并加入构建列表。已迁移的配置原样返回，删除最后一条规则也保存空数组和标记。
- 模型解析签名为 `bool resolve_selected_model(const ProviderCredential&, std::string_view routed_model, std::string_view actual, std::string& configured_name)`。`routed_model` 必须来自同 RequestID 认证前事件的 Model，不拿原始 RequestedModel 顶替。按选中凭据的有效 prefix、完整且保序的 models、宿主候选优先及后缀语义计算候选。Compat 共享别名池按宿主语义构造执行字符串，但须在宿主去重前为每个执行字符串保留所有不同实际模型名；用 actual 过滤后，仅一个实际名才可匹配。`m` 与字面 `m(high)` 共用别名并归入同一执行字符串时，两种配置顺序均透传，不因宿主保留首项而选它。其他家族按各自标量别名语义解析，不类推为池。若前置插件重写了模型正文、别名二次映射或其他路由机制导致同一上下文仍有多种解释，则透传；不得无条件剥尾。
- `RuntimeMatchSnapshot` 保存规则参数和已验证的目录，不含管理口令或明文凭据。ProviderCatalog 的 `by_auth_id` 必须支持一对多检测；同一个 selected_auth_id 出现在多个不同供应商规则中（尤其 Compat 名称/地址/凭据相同而 prefix 不同）时，所有涉及规则均不可运行匹配，不能根据顺序后缀选择归属。目录解析需保留各凭据的无密钥身份摘要，以识别 CPA 凭据 ID 依赖位置碰撞的组；发生身份碰撞时标「待选择供应商/供应商身份不明确」，不折叠。每个刷新代次使用同一目录建立完整快照，禁止跨代次拼接。
- 认证前 `request.intercept_before` 以 RequestID 保存 CPA 已完成路由后的 `Model`、`RequestedModel`、`SourceFormat` 及目录代次；认证后 `request.intercept_after` 用同一 RequestID、选中的 auth ID 和实际 `Model` 完成唯一模型解析。缺字段、关联缺失、代次变化或解析不唯一时透传。仅在 Rules 模式登记；同 RequestID 的重试共用记录，`request.complete` 幂等删除，重配、quiesce/shutdown 清空。只存模型和代次，不存正文或凭据，不新增生产 TTL、限额或超时。Task 4 须验收目标宿主在成功、失败、取消和并发重试路径的结束事件，证实关联不会累积。
- `plugin.reconfigure` 一到立即标记目录未就绪、撤下全部规则匹配并清空路由关联，保留规则、阈值和草稿；回调只记录本地代次和插件配置应用标识、唤醒线程，不等锁外 I/O。回调后刷新进行中、失败、缺应用确认均透传，旧代次结果不能发布。使用原刷新触发与重试周期，不加巡检，也不靠磁盘 ETag、重复读取或等待时长推定已应用。
- 就绪证据分两条。已就绪目录上由本插件发起、CAS 只改本插件规则／参数的保存，可用对应提交的 `plugin.reconfigure` 确认插件节点已应用；须核对完整、保序的目录与上次验证一致且没有不明重载迹象，否则不能按仅插件写入处理。对供应商／模型／别名热变更，CPA 8.1.15 没有已证实的整条路由应用信号，管理 API 落盘或扁平运行凭据列表都不能证明同名别名已切换；保持「待重启确认」，不允许通过手动刷新或启用绕过。如未另有目标宿主权威应用证据，依 Spec 转受控重启。
- 重启门禁分成进程与配置两个证据。Task 4 在 `plugin_abi.cpp` 用 `GetCurrentProcessId` 与 `GetProcessTimes` 取得 DLL 所在 CPA 进程的 `(PID, creation FILETIME)`，用 `Get/SetEnvironmentVariableW` 的专用进程内槽 `CPA_XINGCHI_TURN_FOLD_RUNTIME` 记进程标识及 `Seen/RestartRequired`；只存标识和状态，不存配置、口令或请求。初始化先读槽，同进程已有记录不得当成首次启动；进入待重启立即写 `RestartRequired`，`plugin.shutdown`、DLL 卸载、手动刷新及参数 PATCH 均不清除它。继承来的不同进程标识不算本进程记录；读取异常或无法建立门禁时不发布 Rules。该槽只属当前进程，不写系统或用户环境。
- 受控重启 SOP：维护者记录旧 `(PID, 创建时间)`、明确的本地配置路径及停用后待加载配置的原始 SHA-256，确认旧进程已退出，用 CPA `-config <同一文件绝对路径>` 启动并在核对就绪前不改该文件。首次 DLL 初始化后按 `CommandLineToArgvW` 的唯一 `-config` 实参确定本机启动文件（不猜工作目录、不跟随未核实的配置来源），以 `GetFileInformationByHandle` / 文件时间核对该文件在进程创建前已经定稿，用同一句柄计算原始 SHA-256；要求与已验证实例的配置 GET 文件 ETag 相同，启动传入的本插件配置节点与该文件一致、启动实际凭据和注册模型与目录一致。文件后写、路径不明、指纹不符、加载失败或凭据不可核实均保持透传。操作者独立核对新旧进程标识及待加载指纹；同进程重载不具备恢复资格，不能凭新 `PluginCore`、端口可达或回读磁盘解除。启动文件只读且内容及时清零，不新增规则文件、持久配置字段或专用启动脚本。
- 标准维护操作不代替用户提交宿主配置：在原面板停用对应规则、以状态中的当前运行规则确认停用，未确认则中止且不修改供应商。改完后继续保持原 `enabled=false`，待应用与目录确认（缺证据走上述新 CPA 进程路径）才在面板重新启用；UI 对目录未就绪拒绝启用，不因刷新或启动自动改写 `enabled`。回调前只验本操作流程，不宣称插件本身能消除窗口。
- `config_op_mu_` 只串行后台目录刷新与管理写操作；`mu_` 保护快照和 `cache_gen_`。HTTP 在 `mu_` 外执行，发布时核对代次，不匹配则丢弃并重新刷新。
- 保存只发送 `{config_version,rules_migrated,trigger_turns,keep_turns,rules,last_commit_id}`，不发送宿主顶层 `enabled`、`priority`、管理连接或其他节点。读取同一已校验身份的配置快照和 ETag，以完整候选 PATCH 一次；412/409 或可证明未提交的失败保留原有效配置并报失败。500、超时、取消和掉线用唯一 `last_commit_id` 加完整候选校验回读；确证落盘但未应用则显示「已写入，运行生效待确认」。落盘证据与匹配的宿主生效回调、目录就绪全部满足后才报告已生效并发布；若未能排除原操作仍在途，仅见旧磁盘不是未写证明，显示「结果未知」并冻结再次写入、不盲重写，用户刷新只用于核对且不得绕过身份门禁。
- 迁移只在实例确认、目录确认后启动；规则与迁移标记同批写入，未落盘时保留此前有效 Legacy 行为（缺号时仅本地手填命中）。落盘后、同进程待应用时不提前发布 Rules，旧归属失效则透传；新 CPA 进程启动已加载落盘标记时走 Rules 就绪核对，不再迁入旧名单，包括空规则和已删改规则。
- 管理 API 前缀固定 `/plugins/xingchi-turn-fold`，宿主前缀后为 `/v0/management/plugins/xingchi-turn-fold`。前端 `state` 带 `revision`，写请求带此值，避免陈旧页面覆盖较新规则。资源为 `/v0/resource/plugins/xingchi-turn-fold/open`。规则写入为 `POST/PUT /rules {revision,rule}`、`DELETE /rules {revision,id}`，参数为 `PUT /params {revision,trigger_turns,keep_turns}`。刷新返回新状态。完整字段由白名单投影，地址仅显示去掉 userinfo/query/fragment 的部分。
- 参数读写沿用既有整数表示和合法性约束；非法配置保留原有效态，非法表单返回 400。全新无管理连接时页面明确提示配置管理连接，继承原部署条件，不转存浏览器密钥到插件配置。
- `rules` 的空模型可保存为禁用状态，尝试 enabled=true 返回 400。失效对象可禁用或删除；编辑失效对象时用户须明确选择新供应商，不能自动替换。编辑原规则允许保留已失效模型作可见记录，有效部分继续生效。

## Task 1：构建入口与本机 HTTP 请求基础

**Files**

- Modify: `build.ps1`
- Modify: `src/local_http.hpp`
- Modify: `src/local_http.cpp`
- Modify: `tests/test_main.cpp`

**Interfaces**

- Produce `LocalHttpRequestFn`，支持 `GET`、`PATCH`、`PUT`，请求头、请求体、响应状态、响应头和取消结果。
- 保留 `winhttp_local_get`、`winhttp_local_get_with_fault` 和现有构造函数调用方式。

- [ ] 先准备可运行工具：`build.ps1` 增加 `[switch]$BuildOnly, [string[]]$Case, [string]$OutputDir`（默认原 build），默认同时构建 DLL 与测试，`-BuildOnly` 不运行测试，`-Case` 仅跑指定用例，二者同传报参数冲突。保留 `-TestOnly` 语义。`tests/test_main.cpp` 将现有全部用例统一注册到名称表，默认仍全部运行，不删除旧断言。ABI 用例 DLL 路径取当前测试 exe 同目录。tester 使用 job tmp 独立 OutputDir，禁止运行旧 DLL。
- [ ] 为 `LoopbackHttpStub` 补完整读体测试，按 Content-Length 有界读取、分片发送验证，先看到断言失败再修桩；测试 watchdog 与步数限于测试，不变更生产超时。
- [ ] 写 `test_local_http_request_headers_body_and_cancel`：PATCH 实际发送精确 JSON 与 If-Match，读回 ETag/Server ID；500 状态不伪装成功，取消后句柄为0。接口缺失时编译红灯是预期；取得红灯后实现接口。
- [ ] tester 红灯命令：`& .\\build.ps1 -OutputDir <本轮隔离目录> -Case test_local_http_request_headers_body_and_cancel`，须为新测试编译/断言失败，不得因未知 Case 或不存在开关失败。
- [ ] 实现 WinHTTP 泛化请求及响应头读取，保留旧低层 GET 包装；身份校验位于本插件管理客户端，新版生产调用必须传 pin，不能通过旧包装绕过。保持禁代理、禁重定向、异步取消和清零释放顺序。
- [ ] tester 同命令取得 exit 0，再运行既有 `test_local_http_async_no_proxy_and_cancel`。后续各 Task 固定用同一 `-OutputDir ... -Case <本Task所有新增用例>` 跑红绿与文中点名的局部回归；不在施工期运行全库。

## Task 2：供应商目录、模型和别名解析

**Files**

- Modify: `src/provider_autodetect.hpp/.cpp`
- Modify: `tests/test_main.cpp`

**Interfaces**

- `ProviderModelEntry { std::string name; std::vector<std::string> aliases; }` 是显示模型；另外保留 `OrderedModel { std::string name, alias; }` 列表供精确路由，不能合并丢顺序。
- `ProviderCredential { std::string auth_id, identity_digest, prefix; std::vector<OrderedModel> routing_models; }` 是选中凭据的有效配置（含组/key 的模型继承，不含明文密钥）。
- `ProviderEntry { std::string provider_key, provider_type, provider_name, base_url, prefix; std::vector<ProviderCredential> credentials; std::vector<ProviderModelEntry> models; bool ambiguous; }`。
- `ProviderCatalog { std::vector<ProviderEntry> providers; std::unordered_map<std::string,size_t> by_key; std::unordered_map<std::string,std::vector<size_t>> by_auth_id; }`，同 ID 多归属不得默选一组。
- Produce `bool extract_provider_catalog(std::string_view, ProviderCatalog&, std::string*)`。`provider_key` 是 JSON 字符串数组 `[family,name,base-url,prefix]` 的确定性编码（仅使用宿主已证实的 TrimSpace/prefix 归一，不擅自 URL 改写）。相同四元组或相同原始凭据身份摘要跨组碰撞时标 `ambiguous`，拒绝全部涉事归属。迁移成待选择条目，普通规则保留可见失效；不按数组次序或删除后剩余项重绑。

- [ ] 写失败测试 `test_provider_catalog_v8_families_and_rotation`。覆盖 v8 与 legacy 混合、openai-compat 多凭据、模型多别名、共享别名池、disabled、缺 models、同名跨供应商和凭据轮转。
- [ ] 写失败测试 `test_provider_catalog_fail_closed`：覆盖 Tab、标量 api-keys、错误 keys 类型；同名/地址/凭据但prefix不同的Compat两组，原始身份摘要冲突，即便实际ID分别为base和base-1也不得选一组命中；同四元组冲突、字段分隔符字面、同auth多归属均可见失效。输出不含密钥。
- [ ] 运行靶向红灯，确认新目录接口不存在。
- [ ] 复用现有 YAML DOM、`StableIDGenerator` 和各家族的目标版本规则。对 codex、claude、openai-compatibility、gemini、vertex、xai、gemini-interactions、meta 分别核对 kind、disabled 和 keys 继承。
- [ ] 解析每个供应商的实际模型名和全部别名。目录不包含 api-key、headers 或 management_key。
- [ ] 运行新目录测试和既有 `test_provider_autodetect_golden_and_yaml`，退出码 0。

## Task 3：v2 配置、迁移和唯一模型解释

**Files**

- Modify: `src/config.hpp/.cpp`、`build.ps1`
- Create: `src/management.hpp/.cpp`（本Task只实现迁移与纯模型解析，后续Task扩展）
- Modify: `tests/test_main.cpp`

**Interfaces**

- 扩展现有 `PluginConfig`，不再另造 `PluginConfigV2`：增加 `FoldRule`、`config_version`、`rules_migrated`、`rules`、`management_server_id` 及宿主字段，严格解析嵌套数组；承载迁移/模型解析的接口均按上节准确签名放在 `management.hpp/.cpp`，并将 cpp 加入 CoreSources。
- 模型后缀解析仅为候选工具，不生成独立的无条件 strip 匹配接口。空模型不匹配、待选择规则禁用；全局参数继承旧有效值，非法旧值仍按原95/40处理。

- [ ] 写失败测试 `test_v2_config_roundtrip_and_migration`。验证旧名称前缀和手填凭据迁移、当前触发/保留值继承、无法定位凭据待选择供应商、无明确模型待选择模型、空规则不重播和宿主字段保留。
- [ ] 写失败测试 `test_model_resolution_is_unique_or_passthrough`：`m` alias=a、字面 `m(high)` alias=literal，原始 a(high) 被路由至 literal 时仅字面项命中，普通 a(high)→m 命中 m；两条改为共享 a 时，对 a(high) 与实际字符串 m(high)，两种顺序均返回无唯一归属。普通池两个不同执行名、同模型多别名、key 继承、未知路由分别断言；不得用 RequestedModel 替代 captured routed_model。
- [ ] 运行红灯。
- [ ] 实现严格 v2 解析和序列化。保留旧字段读取，迁移标记成功前维持 Legacy 生效态，迁移成功后旧字段只读忽略。
- [ ] 实现迁移去重和 fail-closed。规则绑定供应商结构化键和显式模型名，无法唯一绑定则保留可见禁用条目。
- [ ] 运行绿灯及既有 `test_config_yaml_parsing`。

## Task 4：运行快照、重启确认和请求双判

**Files**

- Modify: `src/plugin_abi.cpp`、`src/plugin_core.hpp/.cpp`
- Modify: `src/management.hpp/.cpp`、`build.ps1`（DLL 与测试链接 `shell32.lib`）
- Modify: `tests/test_main.cpp`

**Interfaces**

- 产出 `std::shared_ptr<const RuntimeMatchSnapshot> build_runtime_match_snapshot(const PluginConfig&, const ProviderCatalog&)`（management模块）和 `RouteContext { std::string routed_model, requested_model, source_format; uint64_t generation; }`（PluginCore）。
- 快照按非歧义auth ID定位到各自ProviderCredential及已选实际名集合；目录未验证时不执行Rules匹配。
- 在 `PluginCore` 注册 `request_lifecycle_plugin` 并处理 before/after/complete；`handle_intercept_after` 读取已验证快照、同RequestID路由模型和 `Metadata.selected_auth_id`/`Model`/`SourceFormat`，唯一匹配才改Body。任一生命周期关联失效或目录未验证时返回空result，不改变原请求。

- [ ] 写失败测试 `test_runtime_provider_model_dual_match`。覆盖双凭据、同名跨供应商、同供应商未选模型、共享别名池、字面括号、Claude 到 OpenAI 跨协议和空模型。
- [ ] 写失败测试 `test_runtime_snapshot_invalidation`：对原可折请求，重载回调后挂起目录 HTTP、随后返回 500 或非法目录，都返回空 result；旧规则、阈值仍在。收到未确认的供应商新目录也不能恢复；迟到旧目录不发布。匹配提交的仅插件重载且已确认目录就绪才恢复；另以独立 CPA 进程完成受控重启后恢复的用例在 Task 8 验证。
- [ ] 写 `test_route_context_lifecycle`：同RequestID关联路由前后、并发请求各用自己的 Model、同请求跨凭据/模型重试、complete重复/缺失关联不误配、成功/失败/取消的complete清理、重配清空关联；记录无正文，Legacy已有after-only测试不因新模式接口被删减。测试所有等待显式步数上限。
- [ ] 写 `test_restart_gate_uses_cpa_process_identity`：旧 `(PID=4100, 创建=100)` 进入待重启，重建核心但进程标识不变，且目录与注册凭据都相同，仍不得恢复；手动刷新及仅修改轮数的匹配回调不能清除门禁。同 PID 但 OS 创建时间不同只算新进程候选，缺启动路径、文件在进程创建后写入、文件指纹与已验证实例 ETag 不同、启动节点或运行凭据不符任一项均透传。全部匹配才发布就绪快照，持久停用规则仍不命中。使用隔离进程或注入 OS 观察结果，不能在同一个请求 Mock 中直接将「已重启」置 true 代替判据。
- [ ] 运行红灯。
- [ ] 接入 v2 模式。Legacy 在完成迁移前保留有效旧行为：缺号冷启动仅本地 `target_auth_ids`，纯前缀请求透传。实例不匹配冻结期间禁用依赖远端目录的匹配。Rules 模式绝不回退到旧 prefix/auth 列表，目录暂停或未确认时透传。
- [ ] 保证请求路径只做短锁或快照拷贝，不执行 HTTP、不调用 host.auth、不等待刷新线程。
- [ ] 运行绿灯并保留所有现有折叠边界测试。

## Task 5：v8 条件持久化、失败回退和迁移原子切换

**Files**

- Modify: `src/management.hpp/.cpp`
- Modify: `src/plugin_core.hpp/.cpp`
- Modify: `tests/test_main.cpp`

**Interfaces**

- Produce `persist_plugin_config_via_host`，先 GET 当前 v8 节点取得 ETag，再以 `PATCH /v8/management/config/plugins/configs/xingchi-turn-fold` 提交插件自有键并发送 `If-Match`。
- 保留 `enabled`、`priority` 和未知宿主键。迁移标记置位后旧键可保留但必须严格忽略。
- 返回 `committed`、`conflict`、`not_written`、`outcome_unknown` 等明确结果。

- [ ] 写失败测试 `test_persist_etag_conflict_and_protection`：旧ETag 412、CAS 409未写；HTTP 500分别模拟写前失败和落盘后unlock失败，网络/取消同样分已写与未知；只有commit ID及完整候选匹配才能确认磁盘保存。未知状态拒绝下一次写、不重试、不改其他节点。
- [ ] 写 `test_persist_disk_vs_runtime_confirmation`：HTTP500但磁盘已写，未到 matching reconfigure 时显示已写入待生效；到达对应回调且目录刷新成功才显示已生效。迟到旧回调、新写入交错、不持写锁等待回调，均有显式有界桩。
- [ ] 写 `test_management_target_identity`：缺号零连接、零口令；双合成实例同口令异编号，首次只读发现不符后，后台、原配置重复回调、手动刷新、迁移保存均零调用，修正配置才校验一次新值；不自动采信。非环回 HTTP 发送前拒绝，HTTPS 验证失败不关闭证书校验。
- [ ] 写 `test_legacy_without_instance_id`：仅前缀的缺号冷启动透传；混合前缀和手填的缺号冷启动仅手填精确凭据折叠、只靠前缀的透传；两例均零连接、零口令和无迁移写入。既有后台测试仅补合成编号和响应头，不放宽断言。
- [ ] 写 `test_migration_commit_before_snapshot`：规则与标记同批提交，确定未写保持原有效 Legacy，已落盘待应用不提前启 Rules；在落盘与应用确认之间重启，按启动载荷已迁规则继续，不再发迁移 PATCH，也不复活已删改条目。
- [ ] 运行红灯。
- [ ] 实现单写锁、代次检查和结果未知回读。禁止盲重试，禁止用 SHA-256 排序异步回调。
- [ ] 运行绿灯，确认没有写入任何供应商 v0 endpoint。

## Task 6：management.register、management.handle 和状态投影

**Files**

- Modify: `src/plugin_core.cpp`
- Modify: `src/management.hpp/.cpp`（沿用Task3建立的文件）
- Modify: `tests/test_main.cpp`

**Interfaces**

- `management.register` 返回资源 `/open`、菜单「历史折叠」和六条路由。
- `management.handle` 支持 `GET state`、`POST refresh`、`POST rules`、`PUT rules`、`DELETE rules`、`PUT params`。
- `GET state` 返回 `revision`、目录状态、规则的配置 `enabled` 与当前快照的运行状态，以及保存三态；挂起、缺号、不匹配与待重启时明确区分，不用磁盘 `enabled=false` 代替运行停用确认。运行中已停用只在对应提交已应用且生效快照确实排除该规则时显示。状态投影只含必要的显示名、模型及失效信息，不返回口令、浏览器令牌、实例编号原值或认证头。

- [ ] 写失败测试 `test_management_routes_and_redaction`。覆盖注册契约、状态字段、未知路由 404、敏感信息过滤和空模型拒绝启用。
- [ ] 写失败测试 `test_management_crud_and_concurrency`。覆盖添加、编辑、删除、启停、刷新、参数保存及并发 `reconfigure`。
- [ ] 运行红灯。
- [ ] 实现管理请求解析、中文错误信息、输入校验、单写锁和状态快照。
- [ ] 按Task5提交状态机更新：确定未写保持原规则/参数；配置变动期间目录失效需透传；已写未应用和结果未知均不得显示普通保存成功。401/403停发且请求用户核对，浏览器口令不转发。ConfigFields 提供 `management_server_id`（「目标 CPA 实例编号」）配置项，历史折叠页只显示缺失／不匹配状态，不返回配置原值。
- [ ] 运行绿灯。

## Task 7：嵌入式管理面板

**Files**

- Add: `src/panel_html.hpp`
- Modify: `src/management.cpp`、`README.md`
- Modify: `tests/test_main.cpp`

**Interfaces**

- HTML resource route returns UTF-8 `text/html` and `Cache-Control: no-store`。
- 页面文案和控件必须包含「历史折叠」「添加规则」「刷新供应商」「编辑」「删除」「保存」「取消」「触发轮数」「保留轮数」「保存参数」。
- 添加/编辑弹窗使用供应商下拉和模型多选。空模型不可启用，取消不发请求，无专用快捷键。
- 页面只使用用户明确输入的管理密钥，并且只存当前页面内存，不写 localStorage 或 sessionStorage。不得读取或解码 CPA 登录存储，不得把该令牌转发到 `management_url`。

- [ ] 写 `test_panel_html_contract`：从 management.handle 真实资源响应解码并断言文案/路由/失效状态/无外链/无登录存储读取、无业务快捷键；先因资源缺失或控件缺失取得红灯，语法检查不算行为红灯。
- [ ] tester 在隔离CPA加载本Task DLL，使用系统Edge/Chrome的独立临时profile和CDP（Node24内置WebSocket）驱动页面。临时驱动仅放job tmp：添加/编辑后点击取消，断言无写请求且规则不变；修改模型保存、空选启用失败、参数85/30、保存500保留草稿并明确待核对、失效显示、401停发。先跑至少“添加规则”控件缺失的行为红灯，再实现页面。
- [ ] 实现单页 HTML/CSS/JS，跟随父窗口主题和 prefers-color-scheme；用户输入的页面认证只在内存保留。pending保存状态显示已写入待生效，用户刷新state可确认，不加永久轮询。
- [ ] tester 同一C++契约用例及浏览器行为驱动均exit0，Node脚本语法检查仅作补充；不把HTML字符串/语法成功冒充交互验收。

## Task 8：全量构建、本地 CPA 8.1.15 和真实浏览器验收

**Files**

- Modify only if needed: `build.ps1`、`tests/test_main.cpp`

- [ ] 主窗口运行 `build.ps1 -BuildOnly`，确认 DLL 和测试二进制均为新产物。
- [ ] 主窗口运行全量测试，记录退出码和失败用例。
- [ ] 在 `$CLAUDE_JOB_DIR/tmp` 启动CPA8.1.15合成配置：预置已独立核准的合成server ID与插件pin、合成多家族/双凭据、旧prefix及有效/未知手填ID、其他插件哨兵。验证迁移继承6/2、完整待选择项、单次PATCH和磁盘结构diff；变更参数4/2、删除规则、只勾选m，重启后先发代理请求再开面板，验证不重播。另加新模型，刷新后确认不自动勾选。
- [ ] 真实代理矩阵覆盖命中、未选模型、他站同名、双凭据轮转、正常共享别名池和跨协议。合成 router 重写到可区分的字面模型时仅选字面项才折叠；同凭据的 `m` 与字面 `m(high)` 共用 `a` 时，互换配置顺序后 `a(high)` 都透传，不能按首项命中。生产宿主和路由不改。
- [ ] 用浏览器从 CPA 菜单进入「历史折叠」，复用 Task 7 驱动逐项增删改、启停、刷新、保存参数、取消无写及三态反馈；验证缺号的纯前缀和混合旧配置两例零连接、零口令，错实例首次探测后手动刷新也零新增请求，配置页修正后才校验。重启夹在迁移落盘与应用确认之间时验证不重跑迁移。
- [ ] 热变更验收按 Spec 第 25 行：停用无法确认时维护驱动中止，断言宿主写入计数为 0；确认相关规则运行已停用才从 CPA 原管理界面提交变更。回调后挂起刷新，再注入刷新失败，两次发原可折请求均透传。拿不到应用证据时用目标版宿主触发同进程 DLL 替换（文件版本更新，观察确实重新初始化并且 PID／创建时间不变），再刷新及保存参数，均不解除待重启；至少保留一条原可折的未改站规则以验证运行暂停而非仅观察 `enabled=false`。
- [ ] 记录旧 CPA PID、创建时间和合成配置的 SHA-256；等待旧进程确实退出，指定该配置启动新 CPA，期间不写配置；验证新进程标识、配置文件 SHA-256 与认证后的 ETag、启动凭据及目录均相符。先确认目录就绪，再通过面板手动启用已停用规则；最后用代理请求逐项验证恢复后的命中与透传。补指纹错误或启动后改盘的负例。回调前只验操作规程，不验零误折，不用延迟代替证据。
- [ ] 10个assistant回合在4/2下核对前8轮的完整折叠文本+尾部2轮原序，保留system/developer和工具结果边界。透传的字节比较在本插件拦截输入/输出点做：未命中必须返回空result、宿主复用该原始Body；跨协议上游只与相同路由“本插件禁用”的对照请求比较规范化内容，排除宿主正常协议转换和请求ID差异，不能比较入口字节与翻译后上游字节。
- [ ] 停止所有隔离进程，清理仅本工单临时物料。

## 交付前审查与结算

1. 全量测试和本地 CPA 8.1.15 浏览器验收取得新鲜退出码 0 后，提交实际 `git diff` 给 reviewer。
2. reviewer 必须检查 `folder.cpp` 未改、既有边界测试未删、规则失败回退真实、敏感信息未暴露、v8 条件写未覆盖其他配置。
3. 若 reviewer REJECT，按问题清单整改后重跑对应测试并回原审查员复核。
4. 终审 PASS 后只暂存本工单文件。不得使用 `git add docs/`，不得带上 `docs/spec-boundary-system-messages.md` 或构建产物。
5. 当前仍在 `main`。提交前必须获得用户明确的功能分支授权，之后才可建分支和提交。未授权前只汇报，不提交、不推送、不部署。
