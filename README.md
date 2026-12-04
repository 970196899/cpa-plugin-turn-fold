# xingchi-turn-fold

CLIProxyAPI 插件：为发往 `api.xingchiapi.com`（可配置）的长对话自动折叠早期历史轮次，避免触发上游 100 轮上限 `400`。

## 特性

- **按选定凭据上游域名精确匹配**：通过 `host.auth.get_runtime` 读取选定凭据的 `base_url` 主机名（默认 `api.xingchiapi.com`），其他供应商请求逐字节原样放行。
- **三大入口协议支持**：同时支持 Claude Messages（`/v1/messages`）、OpenAI Chat Completions / 兼容接口（`/v1/chat/completions`）与 OpenAI Responses / Codex（`/v1/responses`）。
- **缓存友好步进折叠**：默认 `95` 轮触发、保留 `40` 轮（步长 `55`），`F = floor((N - 40) / 55) * 55`，两次折叠之间折叠段逐字节不变。
- **原文无损保真**：保留模型文字、工具名、工具入参、工具结果与非图片文档完整 JSON，丢弃思考块，仅图片替换为 `[图片已省略]`；异常结构自动原样放行并记录日志。

- **v0.2.3：系统提示兼容折叠边界。** Claude Messages 折叠时将早期和边界中的 `system` / `developer` 文本按原顺序保留；OpenAI Chat 与 Responses / Codex 将边界内提示原样保留在尾部。异常工具调用与非法消息仍原样放行。默认 `95 / 40` 不变；此更新不重置服务端会话。
- **v0.2.2：迟到的工具结果原位转为文本。** 仅转换引用已折叠调用的结果，正常配对结果保持原结构。折叠触发后，保留区结果的调用 ID 无效，或 Chat / Responses 结果缺少正文、正文不是字符串或数组时，插件原样放行请求。默认 `95 / 40` 不变；此更新不重置服务端会话。

## 远程安装（CPA 插件商店）

在 CPA 管理面板插件商店中添加自定义源：

```text
https://raw.githubusercontent.com/970196899/cpa-plugin-turn-fold/main/registry.json
```

然后直接点击安装并启用即可。
