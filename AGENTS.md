# 破除百限插件：会话观测边界

`src/session_observation.hpp`、`src/session_observation.cpp` 只在内存中维护最近有业务活动的 50 个会话的标识摘要和统计。管理查询不续期，插件重载或宿主重启后清空。观测数据不得写入状态文件、换库交接或日志。
