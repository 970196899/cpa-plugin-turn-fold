# 破除百限 (`xingchi-turn-fold` v0.10.0)

CLIProxyAPI 8.1.15 的零配置对话历史折叠插件（保留原插件 ID `xingchi-turn-fold` 与商店源以支持平滑升级）。长对话达到触发轮数时，将早期历史按原有算法折叠为文本，保留尾部消息、系统提示和工具结果，并在未配置站点触发轮数限制 `400` 时自动收录并开启折叠。

## 零配置即用

不再需要填写 `management_server_id`、`management_url` 或 `management_key`，启用插件即可使用：

```yaml
plugins:
  enabled: true
  configs:
    xingchi-turn-fold:
      enabled: true
      # data-dir: "" # 可选，留空默认存放在 CPA 配置目录下的 xingchi-turn-fold-data/state.json
      trigger_turns: 95
      keep_turns: 40
      refresh_interval_seconds: 60
```

- **文件模式定位**：有 `-config`/`--config` 仅读该路径（兼容相对/绝对），否则仅读工作目录 `config.yaml`，不跨目录猜测；检测到 Home/Postgres/对象存储/Git 等非文件模式时自动暂停并提示不支持。
- **独立持久化**：规则、参数、gpt 客户端兼容开关/身份句替换表/手动站点名单与最近 `50` 条触发记录保存至 `xingchi-turn-fold-data/state.json`（不回写 `config.yaml`，绝不写入 `.shadow` 或系统临时缓存）。首次从 `v0.2.x` 或 `v0.3.0` 升级时自动导入并落盘。
- **星驰 gpt 兼容改写**：开启后，仅对匹配站点且解析后模型为 `gpt-*` 的 Claude Messages 请求替换系统身份句并临时改名。工具描述和参数定义不变，流式与非流式响应按本次请求的别名还原。
  - **内置站点**：`api-keys.codex` 中名称以「星驰API」开头的供应商。为请求中声明的所有非空工具名加前导 `_`（如 `ToolSearch` → `_ToolSearch`），同步更新工具选择和历史调用。延迟搜索结果中的结构化引用、系统动态完整声明及引用共用本次请求映射；未知引用不猜测绑定，普通正文与手动站点规则不变。重名时继续前置 `_`，重复声明复用同一别名。请求途中重配时，只有宿主回传的执行请求匹配才还原。
  - **手动追加的非内置站点**：仍只改名 `ToolSearch`，首选 `tool_search`，已占用时改用 `cpa_tool_search`。内置站点即使手动追加也按内置规则处理。
- **兼容设置**：面板可即时开关、编辑替换表和增删手动站点，保存后下次请求生效、重启保留。手动项只绑定类型/名称/地址/前缀的完整身份；改名、删除或歧义时保留原快照并显示失效，不按名称或地址重绑，原身份恢复后重新生效。保存失败保留旧名单，磁盘版本冲突沿原恢复流程处理。兼容名单不代表开启折叠；关闭兼容或移除名单不影响既有折叠规则。
- **口令记忆与停发**：打开 CPA 菜单「破除百限」，首次手填当前站点管理口令验证通过后，持久化保存在本插件同源隔离存储（IndexedDB `xctf-auth-db`），刷新/重开免重输；不读取也不登出主面板。同源多标签页支持原子撤销与「清除口令」，存储不可用时自动退回本页内存手填。

## 触发自动收录与维护流程

- **正向自动收录范围**：仅对普通 `POST` 非 WebSocket 对话生成入口（`/v1/messages`、`/v1/chat/completions`、`/v1/responses`、`/backend-api/codex/responses`）且命中封闭静态无刷新凭据家族（`gemini`、`interactions`、`claude`、`codex`、`xai`、`openai-compatibility`、`vertex`），在非取消失败 `400`、未出流分块、单次可见选路且错误文本命中轮数限制特征时自动收录并启用（不改用户阈值；人工停用恒优先）。计数/压缩/WebSocket/已出流/OAuth/多凭据重试一律只记不收；达阈值通用 `400` 记「疑似轮数限制，未自动开启」。
- **错误分类**：上游明确禁止历史回退、滑窗或改写时，优先提示「禁止历史改写，仅记录」。只有共用错误码、没有明确轮数耗尽提示时，显示「错误码含义不明，仅记录」。这两类都不会启用、停用或修改规则。触发记录只展示固定分类文案，不再保存上游错误原文；升级前已写入的旧详情在加载时转换，在下次保存时替换。
- **免重启热更新**：供应商、凭据、模型和别名可直接修改。后台核对后一次性切换目录；已删除的凭据停止折叠，尚未加载的新增凭据先每 `2` 秒核对一次，共 `5` 次，之后回到常规周期，不影响其他凭据。也可点击「刷新供应商」立即核对。
- **模型匹配与编辑**：按 CPA 选路并展开别名后的执行模型名匹配，不包括执行器后置覆盖（例如 `payload.override` 改名）。自动收录优先保留配置原名；没有对应原名时，收录去除思考后缀后的执行模型名，仍可在「修改模型」中保留或移除。

## 查询近期会话

用 CPA 管理口令访问 `GET /v0/management/plugins/xingchi-turn-fold/state`，查看 `session_observation`。该字段缺失或 `available` 为 `false` 表示观测不可用。已有管理页面不增加操作入口。

- `sessions` 按会话摘要列出观察起点、最近活动时间、请求结果、最近消息与工具数量、折叠情况和最近错误类别。`groups` 按站点、凭据摘要及选路后的执行模型细分。缺少可靠身份的请求记入 `unattributed`；路由不明或发生跨组重选时，终态计入该会话的 `route_unattributed`，不能把每次选路都当作一次请求。
- 成功、失败和取消以宿主上报的终态为准。`in_flight` 表示仍在等终态；上下文被回收时，未确认的结果记为 `terminal_unknown`。请求次数、模型消息数和工具调用数均不等于上游计费或限制所用的轮数。只能确认可见的重选，不能据此推断客户端重发或压缩。
- 汇总只保留在内存中，不保存原始会话标识、聊天正文、工具参数、工具结果或密钥。最多保留 50 个会话，按业务活动淘汰，查询不续期。插件重载、重配或 CPA 重启后清空，淘汰后重入重新统计。数据仅覆盖实际观察到的时段，与磁盘上的 50 条触发记录相互独立。

## 折叠算法（保持不变）

支持 Claude Messages、OpenAI Chat Completions 和 OpenAI Responses／Codex 三大协议。默认触发 `95`、保留 `40`，步长 `55`，折叠轮数为 `F = floor((N - 40) / 55) * 55`（约束：`trigger_turns >= 2`、`keep_turns >= 1`、`keep_turns < trigger_turns`）。

## 构建与测试

Windows C++17／MSVC，默认工具链入口 `C:\BuildTools\VC\Auxiliary\Build\vcvars64.bat`。

```powershell
# 构建 DLL（xingchi-turn-fold-v0.10.0.dll）并运行全部单元测试
.\build.ps1
# 隔离输出并只跑指定用例
.\build.ps1 -OutputDir "C:\临时目录\turn-fold" -Case @('test_panel_html_zero_config_and_auth_contract')
```

## 插件商店源

```text
https://raw.githubusercontent.com/970196899/cpa-plugin-turn-fold/main/registry.json
```
