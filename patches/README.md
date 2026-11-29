# managed_components 本地补丁

`managed_components/` 由组件管理器管理（gitignore，重新获取会覆盖），
所有对它的修改都在这里留存，重新拉取组件后按此恢复。

## esp-ml307: TCP connect 超时补丁

**问题**:EspTcp::Connect 使用阻塞 connect(),服务器不可达(如设备在外时
连内网 192.168.0.9)会卡在 lwip SYN 重试约 60 秒,HTTP 层 SetTimeout 只
作用于读写阶段,无法让多服务器 OTA 快速切换到下一节点。

**修复**(4 个文件,见 esp-ml307-patch/):
- `include/tcp.h`: Tcp 接口新增 `virtual void SetTimeout(int)` 默认空实现
  (ml307 蜂窝平台不受影响)
- `src/esp/esp_tcp.h/.cc`: EspTcp 实现 SetTimeout(connect_timeout_ms_,
  默认 10s);Connect 改非阻塞 connect + select 等待,超时快速失败
- `src/http_client.cc`: Open() 创建连接后调用 tcp_->SetTimeout(timeout_ms_)

**恢复方式**:把 esp-ml307-patch/ 下文件复制回
`managed_components/78__esp-ml307/` 对应路径。

## esp-ml307: HttpClient 析构竞态补丁（Interrupt WDT 重启）

**问题**:`HttpClient` 中 `tcp_` 声明在 `mutex_`/`cv_` 之前，C++ 按声明逆序
析构，导致 `mutex_`/`cv_` 先销毁、`tcp_` 最后销毁。`EspTcp::ReceiveTask`
在检测到对端断开时会调用 `DoDisconnect(false)`，它先把 `connected_` 置
false 再触发 `disconnect_callback_`；此时外层 `Disconnect()` 会因
`connected_ == false` 提前返回，不等待接收任务。若 `HttpClient` 恰好在此
窗口内析构，迟到的回调会对**已销毁的 `mutex_`** 加锁 → `pthread_mutex_lock`
在 CPU1 自旋 → `Interrupt wdt timeout on CPU1` → 10 秒后重启（OTA 自愈任务
每次检查后稳定复现，形成重启循环）。

**修复**(2 个文件,见 esp-ml307-patch/):
- `src/http_client.cc`: `~HttpClient()` 在销毁 `event_group_handle_` 前显式
  `tcp_.reset()`，让断开回调在 `mutex_`/`cv_` 仍有效时执行
- `src/esp/esp_tcp.cc`: `~EspTcp()` 无论 `connected_` 状态如何，都等待
  接收任务退出（最多 2s），随后清空 `disconnect_callback_`/`stream_callback_`

**恢复方式**:同上一节，把 esp-ml307-patch/ 下文件复制回
`managed_components/78__esp-ml307/` 对应路径。

## 本地组件覆盖（2026-11-29 起）

已打补丁的 `78__esp-ml307` 同时以本地组件形式放在
`components/78__esp-ml307/` 并纳入版本控制。ESP-IDF 会优先使用本地组件，
组件管理器不会再回源覆盖它（已验证：删除 `managed_components/78__esp-ml307`
后构建仍成功且不会重新下载）。

`esp-ml307-patch/` 保留为与上游的差异记录；上游升级时按此对照更新本地组件。
注意：`dependencies.lock` 会把该依赖记录为本地绝对路径，换机器后首次构建会自动刷新。
