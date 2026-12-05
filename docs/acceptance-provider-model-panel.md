# 历史折叠面板验收记录

验收与代码终审：PASS；无 Critical / Important。用户已授权建立功能分支并本地提交。
分支：`feat/provider-model-panel`。
基线：`main@1d5e8b6cc01e1734fa3d1afc2b9a43d32c4bfc86`。
依据：`docs/spec-provider-model-panel.md`、`docs/plan.md`；纯插件方案 A。

## 最终验证

| 验证范围 | 结果 | 日志 |
| --- | --- | --- |
| C++17 DLL 构建及全部 69 个注册测试 | exit 0 | `fold-rollback-final-suite.log` |
| CPA 8.1.15 / 720de54a1 真实宿主 6 项检查 | exit 0 | `fold-rollback-real-host.log` |
| 迁移、模型范围、9 组完整链路及 21 次代理、受控重启 | exit 0 | `fold-rollback-final-e2e.log` |
| 原管理菜单进入及 17 项浏览器操作 | exit 0 | `fold-rollback-final-menu.log` |

证据根目录：`C:/Users/Administrator/.claude/jobs/b6c83409/tmp/`；该临时目录可能随作业清理。
真实宿主、代理、浏览器结果分别为 `fold-review-host-pzbkYI/result.json`、`fold-e2e-L4VksW/result.json`、`fold-browser-u9pnOK/result.json`。
完整审查包与差异为同目录 `fold-final-review.md`、`fold-final-review.diff`；执行及红绿账本为 `fold-execution-progress.md`。
本轮回归 `fold-review-rollback-red.log` 为 3 条运行断言失败，修复后 `fold-review-rollback-green.log` 指定 4 例全部通过。
真实换库失败验收确认：同 PID 回滚旧实例后管理 GET 恢复，运行匹配仍暂停；错实例锁与最终停机不被重配解除。

## 产物与复现

验收 DLL：证据根目录下 `fold-rollback-final-suite/xingchi-turn-fold-v0.2.3.dll`。
SHA-256：`13a4fdf60c68a814dd0104dcf32b772d59f244edf6bfed0d0f7efeb39784da64`。
在仓库根目录重新构建并全量测试：`powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build.ps1`。

## 保留边界

- 真实端到端覆盖 Codex / OpenAI Compatibility；其余家族为固定向量及源码核对，不外推为全家族真实流量。
- 精确交接时序通过注入 HTTP 的真实 core / client 有界测试验证；未直接采集相同 WinHTTP 时序。
- 页面 401 / 500 为 fetch 边界注入；未验证真实 OS 解锁失败或 192 生产环境。
- 方案 A 接受歧义透传及回调前短窗口；维护仍须先确认停用、必要时受控重启。
- 非阻断测试建议暂缓：追加启动前已停用、插件节点不变、仅改变文件观察结果，并以另一条启用规则验证透传的独立变体。现有盘面回滚用例同时受启动节点差异约束，不能单独隔离文件属性检查的覆盖。

本工单未改 `src/folder.cpp`；本工单验收进程已退出，必要证据保留。
结单范围仅为本地功能分支与提交；未授权推送、发布或部署。
