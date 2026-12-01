# xingchi-turn-fold

CLIProxyAPI 插件：为发往 `api.xingchiapi.com`（可配置）的长对话自动折叠早期历史轮次，避免触发上游 100 轮上限 `400`。

## 特性

- **按选定凭据上游域名精确匹配**：通过 `host.auth.get_runtime` 读取选定凭据的 `base_url` 主机名（默认 `api.xingchiapi.com`），其他供应商请求逐字节原样放行。
- **三大入口协议支持**：同时支持 Claude Messages（`/v1/messages`）、OpenAI Chat Completions / 兼容接口（`/v1/chat/completions`）与 OpenAI Responses / Codex（`/v1/responses`）。
- **缓存友好步进折叠**：默认 `95` 轮触发、保留 `40` 轮（步长 `55`），`F = floor((N - 40) / 55) * 55`，两次折叠之间折叠段逐字节不变。
- **原文无损保真**：保留模型文字、工具名、工具入参、工具结果与非图片文档完整 JSON，丢弃思考块，仅图片替换为 `[图片已省略]`；异常结构自动原样放行并记录日志。

## 远程安装（CPA 插件商店）

在 CPA 管理面板插件商店中添加自定义源：

```text
https://raw.githubusercontent.com/970196899/cpa-plugin-turn-fold/main/registry.json
```

然后直接点击安装并启用即可。
