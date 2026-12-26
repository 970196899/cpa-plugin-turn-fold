# 星驰 gpt 模型客户端兼容改写 Implementation Plan

> **For agentic workers:** 按本计划逐项执行。主视口须先为本计划新建 Task 记录并严格单线推进；不要复用、修改或完成现有 #170–#173，它们与当前源码基线不符。每个 Task 先置 `in_progress`，红灯→最小实现→绿灯及局部 tester 回归后置 `completed`。

**Goal:** 只对星驰API 凭据所选的 `gpt-*`、Claude Messages 来源请求改写身份句与 `ToolSearch`，并在响应中还原别名；不影响既有折叠及其它流量。

**Architecture:** 在独立兼容变换模块中对 Claude 请求 JSON 做全有或全无的定点改写；`PluginCore` 以请求 ID 关联采用的别名，并通过 CPA 的响应 after/stream 回调还原。兼容开关与替换表保存在插件既有独立状态文件，管理 API 与嵌入面板共同读取；不改 CPA 本体、主配置或通用折叠算法。

**Tech Stack:** Windows、C++17/MSVC、项目自有 `JsonValue`/base64、CPA schema 7 插件 RPC、嵌入式 HTML/JavaScript、现有 CAS 状态文件。

**Spec:** `D:\cliproxyapi\docs\spec-xingchi-gpt-compat.md`

## Global Constraints

- 唯一目标仓库：`D:\cliproxyapi\cpa-plugin-turn-fold`，基线 `main` / `beb312e7e4f50078c97138193debf2fc1a32fa59`；施工前重新核实 HEAD 和工作区。唯一工单外禁止读取、修改、暂存的未跟踪文件是 `docs/spec-boundary-system-messages.md`；本计划自身的未跟踪目录/文件属于本工单交付物，按最终提交清单处理。
- 本工单只准改本计划“最终提交清单”列出的插件文件；不改 CPA 本体、其它配置段、其它站点/模型、插件 ID、95/40 折叠语义、现有页面能力或无关状态机。所有构建输出放 `$CLAUDE_JOB_DIR/tmp` 对应目录，不写入仓库 `build/`。
- 生效条件必须同时满足：目录解析实际选中的 v8 `api-keys.codex` 节点满足 `family == "codex" && is_v8 == true`，凭据 `name` 以「星驰API」开头；CPA `RequestedModel` 可为请求别名，但 `Model` 必须是解析别名后的执行模型名且以 `gpt-` 开头；`SourceFormat == "claude"`。根级旧 `codex-api-key`、其它 family 或非 v8 节点一律不算 `api-keys.codex`。兼容改写不得以折叠命中为前提；关闭开关时仍按旧规则折叠，低于折叠阈值的请求 Body 逐字节不变。
- 身份替换只作用于顶层 `system` 和 `messages[]` 中 system/developer 文本；工具定义、`tool_choice`、历史 `tool_use.name` 同步处理；用户/助手/工具普通正文及整个 `tool_result`（包括 `tool_use_id`）不动。默认三条替换文本逐字采用 Spec 第 13 行。
- `tool_search` 主别名冲突时用 `cpa_tool_search`；两者都冲突时整个请求回到兼容处理前的原始 Body，包括不得保留此前折叠或身份改写结果，并留日志。变换解析/还原失败原样透传并留日志，不重试。
- 响应只还原本请求实际采用的别名；非流式处理完整 JSON，流式只处理单个 chunk 内完整事件/别名。不得跨 chunk 缓存、丢块或补发；畸形/截断 chunk 原样透传并记录日志。
- 开关默认开启；替换表默认三条，可为空；仅校验原句非空且不重复，不额外限制替换文字为空。任何校验或保存失败时旧表仍是生效值。
- **192 部署为条件授权**：只能在本地最小实现测试通过，并核实运行插件身份、加载方式、旧 DLL 与状态文件备份及实际可执行回滚步骤后，更新 192 上该插件。不得改 CPA/其它服务/配置，不读或输出不必要凭据，不使用线上配置写接口；线上日志/记录只留足以证明两种回调和 Body 生效的脱敏事实。任何前置事实无法证明即在部署前熔断。
- 本工单不得新建或重复注册测试：当前 `tests/test_main.cpp` 已有本工单 tracked red tests 且已在 `cases[]` 单次注册；施工只扩展这些既有函数/fixture和断言，保持单次注册。红灯必须是已注册测试中的行为断言失败（exit 1），不能用未知用例 exit 2 或编译失败冒充；局部回归由 tester 执行，最终全库由主视口执行。

## Review Focus

1. **身份文本只改指定节点**：system 字符串与文本块、developer 文本块要改；普通 user/assistant 内容及 `tool_result` 结构/正文必须深相等。归 Task 1，测试 `test_gpt_compat_request_response_rpc`。
2. **别名碰撞必须原子回退**：主名占用走备用名；双冲突时原始输入字节完全相等，前面已算出的身份替换/折叠不得泄漏。归 Task 1，同一测试断言 Body 原样相等。
3. **SSE 边界与 JSON 不完整**：单 chunk 完整事件还原；一个别名分散在相邻两个 chunk 时，每块分别原样返回且各留日志，不缓冲、不调用 `DropChunk`。归 Task 1，测试 `test_gpt_compat_request_response_rpc`。
4. **请求 ID 生命周期与重试隔离**：别名不能跨请求、auth/model retry、完成、reconfigure 或 shutdown 复用；无匹配上下文的响应 Body 必须原样。归 Task 1，测试 `test_gpt_compat_request_response_rpc`。
5. **旧状态、冲突与真实保存失败**：schema 1 缺新增字段时采用默认值，含新可选字段时仍可被旧 reader 忽略；rules/records/并发写入不丢失；无效表、磁盘版本冲突和状态文件读写失败均保留旧生效值。归 Task 2，测试 `test_gpt_compat_settings_persistence_and_failure`。
6. **配置来源不扩大**：名称相同的根级旧 `codex-api-key` 不是本次 `api-keys.codex` 范围，必须透传。归 Task 1，测试 `test_gpt_compat_request_response_rpc`。

---

## 施工前记录

主视口先核实本地物理基线仍是上述 HEAD、唯一 tracked diff 是 `tests/test_main.cpp`，且其已有本工单 red tests 已在 `cases[]` 单次注册；本计划目录及 `docs/spec-boundary-system-messages.md` 属未跟踪项，后者严禁触碰。若唯一 tracked diff 不是该测试文件，先停步复核，不新增/重复测试函数或注册项。已有 red 基础视为前置证据，Task 1 只扩展既有函数/fixture的最终契约，不把“新增红灯测试”当施工要求。共享 TaskList 的 #170「纯兼容变换」已完成、#171「严格状态保存恢复」进行中，与当前 HEAD 不符；不得将它们视作实现、红绿测试或可续做证据，也不得改动/完成这些记录。按下列三个 Task 新建本工单 Task 记录后，严格按顺序执行。

### Task 1：实现定点变换并接通请求/响应 RPC

**Files:**
- Create: `src/gpt_compat.hpp`, `src/gpt_compat.cpp`
- Modify: `src/provider_autodetect.hpp`, `src/provider_autodetect.cpp`（为 ProviderEntry 标记凭据是否来自 api-keys.codex，排除同名旧版 codex-api-key）
- Modify: `src/state_store.hpp`（仅新增默认开启开关及三条默认替换值的数据成员；本 Task 不写入磁盘格式）
- Modify: `src/plugin_core.hpp`, `src/plugin_core.cpp`
- Modify: `build.ps1`
- Modify: `tests/test_main.cpp`（已有本工单 tracked red tests 与单次 `cases[]` 注册；只扩展既有函数/fixture，不新增或重复注册）

**Interfaces:**
- `GptIdentityReplacement { std::string original; std::string replacement; }`；`PersistedState` 暴露 `bool gpt_client_compat = true` 与 `std::vector<GptIdentityReplacement> gpt_identity_replacements`，默认项为：`You are Claude Code, Anthropic's official CLI for Claude.` → `You are Codex, OpenAI's official CLI for coding.`；`You are a Claude agent, built on Anthropic's Claude Agent SDK.` → `You are a Codex agent, built on OpenAI's Codex agent SDK.`；`You are an agent for Claude Code, Anthropic's official CLI for Claude.` → `You are an agent for Codex CLI, OpenAI's official coding CLI.`。
- `GptCompatResult { std::string body; std::string tool_alias; std::string error; bool changed = false; }`。
- `ProviderEntry::from_api_keys_codex` 仅在目录解析器实际选中 v8 `api-keys.codex` 且该节点满足 `family == "codex" && is_v8 == true` 时为 true；根级旧 `codex-api-key`、其它 family、非 v8 节点和其它 provider 均为 false，兼容匹配必须要求该标记。
- `rewrite_gpt_compat_request(std::string_view raw_body, const std::vector<GptIdentityReplacement>& replacements) -> GptCompatResult`：返回 Body 始终可供安全透传；任何失败都令 Body 等于输入且 `error` 非空。无 ToolSearch 名称引用时 `tool_alias` 为空。
- `restore_gpt_compat_response(std::string_view raw_body, std::string_view tool_alias, bool stream_chunk) -> GptCompatResult`：只还原指定别名的工具名；stream 模式只认当前 chunk 内完整事件。
- `PluginCore::handle_call` 对外新增 `response.intercept_after`，并将已有 `response.intercept_stream_chunk` 改成实际读取/返回改写后的 `Body`；注册能力同时声明 `response_interceptor` 与既有 `response_stream_interceptor`。
- 生命周期核实依据：基线 `src/plugin_core.cpp:1537-1539` 将 register/reconfigure 分派到同一处理函数，`1545-1557` 的 quiesce 会清空 active snapshot/route contexts，`568-718` 负责 reconfigure 的 lifecycle 代次；测试必须先证明当前基线能用有效 `plugin.reconfigure` 恢复同一实例，不能在 quiesce 或无 active snapshot 时伪造新关联。若实测同一实例不能恢复，测试改用新的 `PluginCore` 实例调用 `plugin.register`，不改生命周期语义。
- 已有测试 helper 契约：只修改 tests 中真实存在的 `make_gpt_intercept_event(...)` 与 `send_gpt_request(...)`，不得新增不存在的 `make_gpt_compat_event` 符号。将 `make_gpt_intercept_event(std::string_view request_id, std::string_view requested_model, std::string_view model, std::string_view auth_id, std::string_view raw_body, bool stream) -> JsonValue` 扩展为可分别构造事件；同一个 RequestID 的事件序列必须是：`request.intercept_before` 事件 `Model="gpt-route"`、`RequestedModel="gpt-route"`，随后独立构造的 `request.intercept_after` 事件保持 `RequestedModel="gpt-route"`、仅设 `Model="gpt-6.3-astra"`，不能把同一个 JsonValue 原样同时发送两次。供应商 v8 models 明确包含 `{name:"gpt-6.3-astra", alias:"gpt-route"}` 与 `{name:"gpt-6.3-astra-extra"}`；extra 正例的 `RequestedModel` 与 `Model` 都必须是 `gpt-6.3-astra-extra`，不设 alias 且不建立任何 alias 映射。该 helper/sender 只在既有已注册测试中修改，不新增测试注册。
- 已核实的 `ZeroConfigFixture` 依据为 `tests/test_main.cpp:5819-5856,5873-5894`：构造器把供应商凭据/别名写入 `host_models.result.credentials`，`start()` 的 `host.auth.models` 返回该目录，`PluginCore::plugin.register` 依此完成 readiness；默认状态是 4/2，仅供低轮场景。ready probe helper 改为精确签名 `wait_for_gpt_compat_ready(ZeroConfigFixture& fixture, std::string_view valid_auth_id, std::string_view requested_model, std::string_view execution_model, std::string_view raw_probe_body, int max_steps) -> bool`，其中 `valid_auth_id` 必须来自 `fixture.auth()` 的实际 v8 `api-keys.codex` 凭据，`requested_model="gpt-route"`、`execution_model="gpt-6.3-astra"`、`raw_probe_body` 为低轮 Claude Body；helper 每次 ready probe 必须复用真实 `send_gpt_request` 双事件路径，并把 requested/execution 两个模型参数分别传入，使同一 RequestID 先发 before 再发 after。每步先 GET `/state`；若 `directory_status` 不是 `"ready"`，该步不得发送请求，必须 `Sleep(5)` 或 `std::this_thread::yield()` 后再进入下一步；只有状态 ready 后才用该有效 auth/真实 alias+执行模型做完整 before/after probe，并强制断言成功 envelope、`result.Body` 存在且解码后的兼容 Body 实际发生预期改写，以证明 active snapshot 可用，不得靠空 envelope 判断 ready；probe失败时递增attempt并分配一个全新的 RequestID，禁止复用已尝试 ID；按同一有限步数和每步 Sleep/yield 继续重试。超过显式 `max_steps`（例如 200）必须 `CHECK(false)`/失败退出，不能无限轮询。有效 `plugin.reconfigure` 后调用该 helper；若新 `PluginCore`+`plugin.register` 路径被采用，同样先调用该 helper，再发新 RequestID 兼容请求。

- [ ] **Step 1：扩展既有失败测试契约**
  在已有 `tests/test_main.cpp` 的已注册 `test_gpt_compat_request_response_rpc` 内扩展最终契约（不新增函数、不重复 `cases[]` 注册），只调用/修改真实的 `make_gpt_intercept_event` 与 `send_gpt_request` 双事件 sender。用实际解析为 v8 `api-keys.codex`（节点条件 `family == "codex" && is_v8 == true`）的凭据（名称 `星驰API-Test`、请求 `RequestedModel == "gpt-route"`、解析后执行 `Model == "gpt-6.3-astra"`）。按第 58 行规则，对同一 RequestID 分别构造并发送 before 与 after 事件；不得将同一 event 连续发送两次。低轮测试随后使用低于折叠阈值且不命中现有折叠规则的 Claude 请求，并断言：顶层 `system` 文本块数组和 `messages[]` developer 文本块中的三条默认身份句被替换，同时顶层 `system` 字符串也被替换；user/assistant 正文、`tool_result`（含 `tool_use_id`/正文/结构）、工具 description 中的身份句逐字不变。工具定义、`tool_choice`、历史 `tool_use.name` 改为同一别名；该低轮请求仍被兼容改写。再添加一个不同的正例执行模型 `gpt-6.3-astra-extra`（仍为 `gpt-*`，必须正常改写），并添加已配置的非 gpt 模型 `claude-sonnet-4`（必须成功 envelope 且 Body 原样，不能把 `gpt-6.3-astra-extra` 当非 gpt 负例）。再用独立的 95/40 集成 fixture（不得复用当前 `ZeroConfigFixture` 默认 `trigger_turns=4`、`keep_turns=2`；可为 fixture 增加可选 `trigger_turns`/`keep_turns` 构造参数，保留原 4/2 fixture 给低轮测试），让生产 `PersistedState` 和预期 `PluginConfig` 均明确设为 `trigger_turns=95`、`keep_turns=40`，构造达到 95 轮的 Claude 请求；断言 `expected_fold.body` 先按确定的三条身份替换和实际工具别名生成精确预期 JSON，再与输出完整结构/字段逐项比较，不只比较轮数或任意字符串。并在同一独立 95/40 fixture 的既有测试子场景 `fold_double_alias_conflict_95_40` 中构造已发生折叠的原始 95 轮 Body（含身份句、`ToolSearch`、同时占用 `tool_search` 与 `cpa_tool_search`），强制断言返回 `result.Body` 存在且解码后与折叠前 raw Body 逐字节相同，身份句、工具名和未折叠正文均没有改写/折叠泄漏；统计该请求恰一条 warn，日志不含 Body、标记或 base64。低轮双冲突原样透传断言保留。该子场景扩展现有已注册测试，不新增或重复注册 case。
主别名和备用别名分别建立独立请求并各做响应恢复：主别名至少断言非流式 `response.intercept_after` 恢复为 `ToolSearch`，备用别名同时断言非流式与 stream `response.intercept_stream_chunk` 恢复为 `ToolSearch`。双冲突时解码 Body 与原始 JSON 字节相等，并强制断言该请求恰有一条安全 warn 日志，日志不含 Body/标记/base64；低轮数下非星驰 `claude-sonnet-4`、非 `claude` 来源、非 `gpt-*` 条件均须断言 `ok == true` 且 `result.Body` 缺失或解码后逐字节等于输入；同名但来自根级旧 `codex-api-key` 的凭据、以及 `api-keys` 下 `family != "codex"` 或 `is_v8 == false` 的节点均先按实际 RPC 行为断言成功 envelope 与 Body 原样透传，避免把 RPC 错误误判为放行；`from_api_keys_codex` 字段本身只在生产字段加入后的 green/assertion 阶段验证。对请求坏 JSON 与合法但结构无效分别断言成功 envelope、`result.Body` 存在且解码后逐字节等于原请求 Body、各自恰一条 warn 日志且日志不含原文/标记/base64；对双冲突同样保留一条安全 warn 断言。断言 stream chunk 与非流式响应返回的 Body 中别名恢复为 `ToolSearch`，模型原本返回 `ToolSearch` 时不变；把别名拆在相邻两个 stream chunk，强制断言第一个 callback 的 `result.Body` 存在且逐字节等于前半段原始 Body、第二个 callback 的 `result.Body` 存在且逐字节等于后半段原始 Body；两个 callback 各自恰一条 warn（前后 delta 各一条），日志不含对应 chunk 原文/标记/base64，且没有缓存、拼接、`DropChunk` 或 Body 缺失。覆盖同 ID 的 auth/model retry 后旧别名不复活、不同 RequestID 的响应不借用前一请求别名，调用 `plugin.quiesce` 后先用旧 RequestID 的 response callback 断言无别名且原 Body 原样返回；再核实基线生命周期恢复能力，使用有效的 `plugin.reconfigure`（若该基线不能在同一实例恢复，则创建新的 `PluginCore` 并走 `plugin.register`，不得在 quiesce/无 active snapshot 状态绕过 lifecycle）重新激活并建立新 generation；由于 refresh 异步，先用 `wait_for_gpt_compat_ready(fixture, fixture.auth(), "gpt-route", "gpt-6.3-astra", low_turn_probe_body, 200)` bounded polling；该 helper 以真实 auth/alias/执行模型和低轮 Body 的完整 before/after probe 证明 `directory_status == "ready"` 且 active snapshot 可用，超过 `max_steps` 必须失败，之后才用新 RequestID 断言可建立新关联；若走新 `PluginCore`+`plugin.register` 路径也必须先完成同样 bounded ready 等待；以及 `request.complete`、reconfigure、shutdown 后不把旧别名用于任何响应；不记录原始 Body。
  在同一已有且单次注册的 `test_gpt_compat_nonstream_response_failure_passthrough` 内扩展：先以有效目标请求建立当前 RequestID 的兼容别名，再分别以含唯一标记 `__response_body_secret__` 的坏 JSON（未闭合的 `content` 数组）和合法 JSON 但无效结构（`content` 为对象而非数组）作为 base64 `Body`，直接调用 `core.handle_call("response.intercept_after", envelope, out)`，不得错调请求侧 `request.intercept_after`。每个输入使用独立 RequestID/`host_callback_id`，仅统计该响应 callback 的 `host.log`：断言返回码为 `0`、envelope `ok == true`、存在可解码的 `result.Body` 且 `CHECK_EQ(decoded_body, raw_body)`；`CHECK_EQ(response_logs.size(), size_t(1))` 且日志 `level == "warn"`。对完整日志 RPC payload 同时断言找不到原始 Body、该唯一标记和 `base64_encode(raw_body)`，证明只记一次安全错误、不泄露 Body；两个输入都分别满足全部断言，不能只测纯变换函数或无上下文早返。扩展同一已注册的 `test_rpc_register_and_reconfigure`，在本 Task 红灯/绿灯阶段断言 registration capabilities 同时含 `response_interceptor == true` 与 `response_stream_interceptor == true`；该 capability 断言不延后到 Task 3。
- [ ] **Step 2：核对既有红灯基线**
  施工前红灯已由当前 tracked `tests/test_main.cpp` 的两个已注册兼容用例建立，本步不得新增或重复注册测试。若主视口需要复核，运行：`& "D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1" -TestOnly -OutputDir "C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-compat-task1-red" -Case @('test_gpt_compat_request_response_rpc','test_gpt_compat_nonstream_response_failure_passthrough','test_rpc_register_and_reconfigure')`
  预期：以行为断言得到 exit 1；红灯基线只断言 v8 `api-keys.codex` 与根级旧 `codex-api-key` 都返回成功 RPC envelope、Body 成功透传/不误改，以及非流式响应失败安全透传和 capability 缺口，不直接引用尚未实现的 `ProviderEntry::from_api_keys_codex` 字段。不得用 `Unknown test case` 或编译失败冒充红灯；该命令调用的既有 `test_gpt_compat_request_response_rpc` 必须包含 `fold_double_alias_conflict_95_40` 子场景的行为断言。
- [ ] **Step 3：最小实现**
  在 `src/provider_autodetect.hpp/.cpp` 增加并设置 `ProviderEntry::from_api_keys_codex`，只将实际选中的 v8 `api-keys.codex` 节点且 `family == "codex" && is_v8 == true` 的凭据标 true；`PluginCore` 必须检查该标记；生产字段加入后，在同一已注册测试的 green/assertion 阶段直接断言 v8 节点 `from_api_keys_codex == true`、根级旧 `codex-api-key`/非 v8/其它 family 为 false，并以实际请求行为确认旧节点不匹配。再在 `src/gpt_compat.cpp` 实现系统提示定点替换和工具名引用同步；以原 Body 副本暂存全部请求变更，主/备用名双冲突或任何解析失败时返回原 Body。响应按 name 字段恢复，避免对普通文本做全局字符串替换。`PluginCore` 以 RequestID 关联本次 callback 实际采用的别名、auth ID、model 与 generation；每次 `request.intercept_after` 开始时先清除该 ID 上次 attempt 的兼容关联，再依据当前已核验 source/auth/model 及开关重新处理，避免 auth/model retry 沿用先前别名。响应 callback 仅读取当前 ID、generation 的当前别名；`request.complete`、reconfigure、quiesce/shutdown 均清理关联。把兼容变换放在现有折叠结果之后，但在未触发折叠时独立运行；发生兼容失败/双冲突时透传原始 Body。stream callback 对每块独立处理并返回同一块的 Body；畸形或不完整事件立即原样返回并记日志，不缓存、不调用 `DropChunk`。非流式 `response.intercept_after` 在 Body JSON 解析失败或已知 Claude 响应结构无效时，返回成功 RPC envelope，`result.Body` base64 编码原始输入字节；每个响应 callback 只发一次不带原文/编码 Body 的 warn 日志，不能误走请求侧 after-auth 处理。将新源加入 `build.ps1`；不重构通用折叠状态机。
- [ ] **Step 4：验证绿灯并做局部 tester 回归**
  tester 运行：`& "D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1" -OutputDir "C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-compat-task1-green" -Case @('test_gpt_compat_request_response_rpc','test_gpt_compat_nonstream_response_failure_passthrough','test_rpc_register_and_reconfigure','test_rpc_intercept_after_multi_format_and_error_fallback','test_fold_turn_thresholds_and_step','test_fold_tool_boundary_and_role_alternation')`
  预期：DLL 与测试编译成功，所有选定用例通过并输出 `ALL TESTS PASSED.` / exit 0；其中既有 `test_gpt_compat_request_response_rpc` 必须实际执行 `fold_double_alias_conflict_95_40` 95/40 双冲突子场景；输出目录含可供第一道宿主门禁核验的候选 DLL。

### 第一轮真实 192 宿主门禁（必须在 Task 1 绿灯后、Task 2/面板实现前）

- 在任何线上写入前，核实 192 当前「破除百限」插件的实际文件身份/哈希、宿主插件专属加载/重载方法、状态文件实际路径；备份当前 DLL 和状态文件并校验备份可读及哈希。状态备份只读保留作取证，**不得在回滚时覆盖当前 state.json**。回滚预期是通过已核验的插件专属 lifecycle 只切回旧 DLL，旧版 schema 1 reader 忽略兼容扩展、继续读取当前 rules/records；如果加载机制无法保证原状态保留或要求暂停全局流量，则部署前熔断并向用户请求新的维护决策。候选为 Task 1 绿灯产生的 `C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-compat-task1-green\xingchi-turn-fold-v0.5.0.dll`；Task 1 的 `test_rpc_register_and_reconfigure` 已先在本地断言 `response_interceptor` 与 `response_stream_interceptor` capability；部署后必须核实宿主实际加载的文件就是该候选（仅版本号、旧日志或请求成功不算身份实证）。
- 若插件身份、加载路径、可靠备份或插件专属回滚方式任一项不能核实，**不写线上、不继续替代路径**，报告熔断原因。若候选未加载或验收失败，只切回备份 DLL、保留当前状态文件并停止；若当前文件有读写错误，不拿预部署快照覆盖，停止并请求用户决策。
- 只使用已核实的插件专属加载方式更新该插件，不触碰 CPA 本体或其它配置/服务。以脱敏记录分别证明：真实宿主收到了 `response.intercept_stream_chunk` 和 `response.intercept_after`；二者返回 Body 实际被宿主采用；一条可控 Claude/星驰 gpt 流式用例上游已改写身份句/ToolSearch、下游恢复 `ToolSearch`，非流式同样恢复。不得输出请求体、凭据、管理口令或完整线上日志。
- 两种回调任一未收到、返回 Body 未生效或出现 403/不符合 Spec 的回退，只切回 DLL、保持状态文件原样并熔断。该门禁仍须在 Task 1 绿灯后、面板实现前执行，不得以本地宿主、静态源码或旧部署记录代替。

### Task 2：持久化设置并提供严格管理 API

**Files:**
- Modify: `src/state_store.hpp`, `src/state_store.cpp`
- Modify: `src/plugin_core.cpp`, `src/management.cpp`
- Modify: `tests/test_main.cpp`（沿用已有单次注册用例，不新增测试文件或注册项）

**Interfaces:**
- 状态 schema **保持 `1`**，只追加可选顶层字段；`serialize_persisted_state`/`deserialize_persisted_state` 保存/恢复 `gpt_client_compat` 和 `gpt_identity_replacements`。新增代码读入旧 schema 1 且缺字段时使用默认开关和默认三条；空替换数组合法；替换文字允许空串。
- 回滚实证依据：当前 `src/state_store.hpp:15` 把 schema 设为 `1`；`src/state_store.cpp:629-635` 仅拒绝 `sv > kStateSchemaVersion`，`622-705` 逐个解析已知字段且没有未知顶层键拒绝；序列化 `584-619` 只写固定字段。旧 v0.5.0 因而接受仍为 schema 1 的文件并忽略新增键，若旧版之后写盘，只会省略两个新兼容字段，已知 rules/records 等仍由旧 serializer 保存。**回滚只切回旧 DLL，不恢复预部署整份 `state.json`**；备份只留作恢复前检查，不能用旧快照覆盖升级期间合法数据。若现场无法证明旧插件按该实际代码兼容，或插件专属热替换会要求恢复整份旧状态/暂停全局流量，则停在部署前并向用户请求维护决策。
- `GET /v0/management/plugins/xingchi-turn-fold/state` 返回 `gpt_client_compat` 与 `gpt_identity_replacements`（元素键为 `original`、`replacement`）。新增注册路由 `PUT /v0/management/plugins/xingchi-turn-fold/gpt-compat`；请求体必须有当前 `ui_revision`，且至少含 `gpt_client_compat` 或 `gpt_identity_replacements` 一项，允许单独或同时更新。
- 仅此新路由采用严格保存：非空/唯一原句校验失败返回 400；CAS 冲突返回 409；实际保存失败返回非 2xx；以上路径不得替换 `state_`、活动快照或当前生效设置。成功 CAS 后才发布新设置及 revision。不得改变其它设置路由的现有行为。

- [ ] **Step 1：写失败测试**
  在已有且单次注册的 `test_gpt_compat_settings_persistence_and_failure` 内扩展最终契约（不新增函数或注册项）。断言 state version 始终是 1；缺字段读回默认开关/三条句子；自定义开关/表在 schema 1 round-trip；移除新增字段形成旧 v0.5 写盘形态后读回时，既有 `rules`、`records`、阈值和清理游标逐项不丢。管理 GET 返回默认值。对同一 `PluginCore` 先 PUT 关闭后立即送匹配的低轮请求，断言 Body 与输入逐字节相等；再 PUT 打开，下一请求即改写。保存自定义句 `You are Claude Code, Anthropic's official CLI for Claude.` → `__gpt_compat_custom_probe__` 后，下一次请求 Body 必须含替换句且不含原句；保存空表后磁盘读回一致。以新 `PluginCore` 对同一路径重启、GET 及下一次请求再次断言自定义 replacement 生效。空原句和重复原句返回 400 且旧值不变。通过使 fixture 的 `state.json` 暂时成为目录制造真实读取失败，断言保存返回非 2xx 且 GET 仍返回旧值。再 seed 一条 rule 和 record，利用外部 CAS 并发追加第二条 rule/record 后发旧 revision 的兼容设置写入，断言返回 409；重新 load 磁盘后四条 rule/record 项及其它已知字段逐项仍在、没有旧内存快照覆盖并发写入。测试清理须恢复/移除临时目录和备份文件。
- [ ] **Step 2：验证红灯**
  运行：`& "D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1" -TestOnly -OutputDir "C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-compat-task2-red" -Case @('test_gpt_compat_settings_persistence_and_failure')`
  预期：已注册测试以 `[FAIL]`/`FAILED: ... assertion(s) failed.` 失败并 exit 1，不是未知用例或编译错误。
- [ ] **Step 3：最小实现**
  在 `state_store.cpp` 扩展 schema 1 的序列化/反序列化，新增兼容字段保持 optional；缺省字段不覆盖 `PersistedState` 默认值，验证新增字段类型、非空且唯一原句。新增 management registration 路由并在 zero-config state 输出字段；实现 `/gpt-compat` 专用 CAS 提交分支，只有保存成功才发布新状态，失败返回旧状态和明确错误。不改 `commit_next` 的其它设置语义；状态路径仍由 `resolve_state_file_path(data_dir, config_dir, ...)` 解析为 `<data-dir或config-dir>\xingchi-turn-fold-data\state.json`。
- [ ] **Step 4：验证绿灯并做局部 tester 回归**
  tester 运行：`& "D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1" -OutputDir "C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-compat-task2-green" -Case @('test_gpt_compat_settings_persistence_and_failure','test_state_store_cross_instance_cas_and_faults','test_rpc_register_and_reconfigure','test_panel_html_zero_config_and_auth_contract')`
  预期：全部选定用例通过，输出 `ALL TESTS PASSED.` / exit 0。

### Task 3：完成面板和版本同步

**Files:**
- Modify: `src/panel_html.hpp`, `src/plugin_core.cpp`, `build.ps1`, `README.md`
- Modify: `tests/test_main.cpp`（沿用已有单次注册用例，不新增测试文件或注册项）

**Interfaces:**
- 管理面板沿用现有认证、`API`、`ui_revision` 与管理路由；不新增登录。新增兼容勾选框和可编辑替换表，沿用 `/gpt-compat`。
- 本次插件版本统一定为 `0.6.0`：注册 metadata、构建 DLL 文件名 `xingchi-turn-fold-v0.6.0.dll`、面板显示与 README 当前版本一致；插件 ID `xingchi-turn-fold` 不变。

- [ ] **Step 1：写失败测试**
  更新/扩展已注册的 `test_panel_html_zero_config_and_auth_contract`，断言面板含「星驰 gpt 模型兼容改写」「身份句替换表」「原句」「替换成」「添加」「删除」「恢复默认」「保存」、根据 `state.gpt_client_compat` 设置 checkbox、绑定 `/gpt-compat` 并在 API 失败时显示错误；保留既有安全/认证断言。实际 API 的默认值、关闭后立即生效、表增删改/恢复默认/空或重复原句拒绝/失败保旧/PluginCore 重启持久均由 Task 2 注册用例执行并由本 Task 4 步继续回归。`response_interceptor`/`response_stream_interceptor` capability 已由 Task 1 的 `test_rpc_register_and_reconfigure` 契约覆盖；本 Task 只更新该已注册测试的 metadata 版本断言为 `0.6.0`，并更新 DLL ABI 测试中硬编码的 DLL 文件名为 `xingchi-turn-fold-v0.6.0.dll`，使断言覆盖新构建产物。
- [ ] **Step 2：验证红灯**
  运行：`& "D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1" -TestOnly -OutputDir "C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-compat-task3-red" -Case @('test_panel_html_zero_config_and_auth_contract','test_rpc_register_and_reconfigure')`
  预期：既有用例因缺少新 UI 或版本/ABI 断言而出现 `[FAIL]`，汇总 exit 1；不是未知用例或编译错误。
- [ ] **Step 3：最小实现**
  在 `panel_html.hpp` 增加默认开关、替换表的增删改/恢复默认/保存交互；渲染用户提供的原句/替换句时用 DOM `textContent`/表单 value，不把用户文本拼进 HTML。失败时显示服务端错误并保留旧服务器状态，不能谎报保存成功。同步 `plugin_core.cpp` metadata、`build.ps1` 输出名、README 当前版本与功能简介至 `0.6.0`；只改当前文档，不改历史 Spec、registry 或其它版本记录。
- [ ] **Step 4：验证绿灯并做局部 tester 回归**
  tester 运行：`& "D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1" -OutputDir "C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-compat-task3-green" -Case @('test_panel_html_zero_config_and_auth_contract','test_rpc_register_and_reconfigure','test_dll_c_abi_end_to_end','test_gpt_compat_settings_persistence_and_failure','test_gpt_compat_request_response_rpc')`
  预期：新 DLL 编译成功，面板/版本/ABI/后端用例全通过并输出 `ALL TESTS PASSED.` / exit 0。此命令只证明 native 回归通过，不等于面板交互验收；实际 checkbox 与替换表操作按最终候选门禁中的浏览器步骤单独核验。

## 最终全库验证、候选部署、UI 验收与终审

- Task 3 局部 tester 绿灯后，主视口执行最终全库构建/测试：`& "D:\cliproxyapi\cpa-plugin-turn-fold\build.ps1" -OutputDir "C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-gpt-compat-final"`。预期完整 DLL/测试编译成功、`ALL TESTS PASSED.`、exit 0；否则修复后按所属 Task 重跑红绿和局部 tester，再重跑全库。该命令产出的 `C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-gpt-compat-final\xingchi-turn-fold-v0.6.0.dll` 是唯一最终部署候选。
- 全库 exit 0 后、任何线上写入前，执行并记录候选哈希：`Get-FileHash "C:\Users\Administrator\.claude\jobs\b6c83409\tmp\xingchi-gpt-compat-final\xingchi-turn-fold-v0.6.0.dll" -Algorithm SHA256 | Format-List Path, Hash`。不得再改源码/测试或重建候选；若候选文件变更，必须重新执行全库并重新取哈希。
- 随后重新核实 192 正在运行的插件文件身份、加载方式与状态文件路径，备份当前实际加载 DLL 和该插件状态文件用于只读核验/故障取证；**回滚不覆盖或还原整份预部署 state.json**。确认插件专属热替换按正常 lifecycle 重载且不会要求暂停全局流量或恢复旧 state；任一前提无法核实，**停在部署前并向用户请求新的维护决策**。只通过已核实的插件加载机制替换「破除百限」，不触碰 CPA 本体、配置写接口或其它服务；部署后核对运行实例对应路径/哈希与上述候选哈希完全一致。无法证明实际加载的是该哈希即只切回备份 DLL、保留当前 state.json，并停止。
- 候选加载后，以脱敏独立请求重做 Spec 第 10 项：确认真实 `response.intercept_stream_chunk`、`response.intercept_after` 均到达，且两者返回的 Body 均被宿主采用；分别验证 stream/non-stream 下游恢复 `ToolSearch`。不得输出请求体、凭据、管理口令或完整线上日志。
- **UI 交互验收不只看静态 HTML**：仓库现有自动测试是 `tests/test_main.cpp` 的 C++ harness；没有 `package.json`、Playwright/Puppeteer/jsdom 或 browser-test harness。不得为本工单引入新依赖。用该 C++ harness 验证真实管理 API、开关即时行为、失败保旧值及新 `PluginCore` 重启持久；另外在最终候选的真实嵌入面板中，用已有 CPA 管理页面和已登录浏览器做一次人工交互验收（不读取/复制/输出管理口令）。只临时改动 `gpt_client_compat` 与 `gpt_identity_replacements` 两个插件字段，先记录它们原值，完成后恢复并复读确认：①加载/重载页面时 checkbox 反映 state，schema 1/新状态默认开启时呈勾选，三条默认原句/替换句准确；②取消后保存，页面立即显示关闭，刷新仍关闭，再勾选保存并刷新仍开启；③编辑默认第一条 replacement 为 `__gpt_compat_ui_custom_probe__` 并保存/刷新，发送下一条合规的合成 Claude→星驰 gpt 请求后只检查脱敏上游 dump 的 system 文本含该 marker 且不含原句，证明自定义 replacement 在重开后的下一请求中实际生效（不得输出/保存完整请求或凭据）；随后新增唯一测试原句并保存、编辑 replacement 并保存、删除该行并保存、恢复默认并保存，每次刷新后页面和 GET state 中的表一致；④保存空表成功，空原句和重复原句均显示拒绝信息，刷新后最后一次成功保存的表仍在；⑤用两个同 revision 页面制造陈旧写入，第二页保存收到 409/错误提示，刷新后先前成功表仍有效；⑥最后恢复测试前的两个字段原值并刷新核对。Task 2 C++ 用例还须在同一状态路径启动新 `PluginCore` 并断言重启后值不变。
- 若真实 callback/UI 任一验收失败，或 UI 验收前无法证明能恢复两个测试字段原值，只按已核实插件专属 lifecycle 切回 DLL，**保留当前 state.json，不恢复任何整文件旧快照**，随后停止；schema 1 下新增兼容键对旧插件是 inert/unknown，旧 serializer 之后只可能去掉这两个新字段，既有 rules/records 等由原字段继续保留。若回滚现场出现 state 读写错误或无法证明该兼容性，不尝试覆盖文件，停止并向用户请求新的维护决策。线上 UI 验收只写上述两个新插件字段，不写 CPA 配置或其它服务状态。
- **最终代码闭环**：真实宿主最终验收通过后才把当前工单实际 diff 交 reviewer 全量代码终审。若 reviewer 要求任何源码/测试/构建变更，不能沿用旧绿灯/旧哈希：重做相关 Task 红绿与局部 tester、重跑全库、重建并核对新候选哈希，再按条件备份/部署并完整重验真实 192；否则只回退到已核实旧 DLL、保留当前 state.json 并停止。任何情况下都不恢复预部署整份状态快照；若无法证明只回退 DLL 可安全保留 rules/records/并发更新，则在部署前熔断并向用户请求维护决策。全票 PASS 且候选/线上事实仍与审查版本一致后，才本地提交仅本工单清单，不暂存 `docs/spec-boundary-system-messages.md` 或并行改动。

## 最终提交清单

- `src/gpt_compat.hpp`
- `src/gpt_compat.cpp`
- `src/provider_autodetect.hpp`
- `src/provider_autodetect.cpp`
- `src/state_store.hpp`
- `src/state_store.cpp`
- `src/plugin_core.hpp`
- `src/plugin_core.cpp`
- `src/management.cpp`
- `src/panel_html.hpp`
- `build.ps1`
- `README.md`
- `tests/test_main.cpp`
- `docs/superpowers/plans/2026-12-25-xingchi-gpt-compat.md`

不提交构建输出、Spec 或本计划以外文件。