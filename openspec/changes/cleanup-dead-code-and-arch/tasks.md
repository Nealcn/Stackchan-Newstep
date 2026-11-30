# Tasks

## 1. 基线核验与已落地改动确认

- [x] 1.1 确认已删除的 49 个文件没有任何残留引用：执行 `grep -rn "no_audio_codec\|box_audio_codec\|es8311_audio_codec\|es8374_audio_codec\|es8388_audio_codec\|es8389_audio_codec\|dummy_audio_codec\|single_led\|circular_strip\|gpio_led\|oled_display\|ml307_board\|nt26_board\|dual_network_board\|rndis_board\|esp32_camera\|adc_battery_monitor\|afsk_demod\|button\|knob\|sy6970\|system_reset\|sleep_timer\|press_to_talk_mcp_tool\|lamp_controller" main/ --include="*.cc" --include="*.h" --include="*.cpp"` 无输出，且 `idf.py build` 通过
- [x] 1.2 确认 `.gitignore` 与依赖锁变更正确：`git status --short` 显示 `dependencies.lock` 为新增、`.memory/` 下文件为删除索引；`git check-ignore -v dependencies.lock` 无输出（即不再被忽略）
- [x] 1.3 记录基线证据：保存 `idf.py build` 输出的 `xiaozhi.bin` 尺寸，并执行 `nm --defined-only build/xiaozhi.elf > baseline-symbols.txt` 保存符号快照，供第 7 组对比

## 2. 剩余不可达模块清理

- [x] 2.1 删除 `main/display/emote_display.{h,cc}`，并移除 `main/assets.cc` 中四处 `dynamic_cast<emote::EmoteDisplay*>` 恒空分支；验证 `grep -rn "EmoteDisplay\|emote_display" main/` 无残留、`idf.py build` 通过
- [x] 2.2 删除 `main/display/lvgl_display/emoji_collection.{h,cc}` 中的 `Twemoji32` 与 `Twemoji64` 类；验证 `nm --defined-only build/xiaozhi.elf | grep -c Twemoji` 为 0，且构建通过
- [x] 2.3 删除 `main/display/lcd_display.{h,cc}` 中的 `RgbLcdDisplay` 与 `MipiLcdDisplay` 类（仅保留 `SpiLcdDisplay`）；验证构建通过、`nm` 中 `RgbLcdDisplay`/`MipiLcdDisplay` 符号为 0
- [x] 2.4 用 `CONFIG_USE_AUDIO_DEBUGGER` 包裹 `main/audio/audio_service.cc` 中 `AudioDebugger` 的创建与 `Feed()` 调用；验证关闭该选项时反汇编或源码检查确认热路径不再分配/调用，开启时仍可编译
- [x] 2.5 完成本组后执行全量构建，记录新的 `xiaozhi.bin` 尺寸。实测 0x3f0890（较上一构建 +576 B，系移除 5 个组件依赖后链接布局变化），`ota_0` 余量 63,344 B，仍满足不小于 48 KiB 的要求

## 3. 仓库卫生

- [x] 3.1 删除 `README_zh.md`、`README_ja.md`、`docs/v1/`、`docs/mcp-based-graph.jpg`；验证 `grep -rn "docs/v1\|mcp-based-graph\|README_zh\|README_ja" --include="*.md" .` 在仓库根与 `docs/` 内无有效引用
- [x] 3.2 删除 `partitions/v2/`；验证 `grep -rn "partitions/v2" sdkconfig sdkconfig.defaults main/ scripts/` 无输出，且 `idf.py build` 分区表仍为 `partitions/v1/16m_stackchan.csv`
- [x] 3.3 为过期规划文档（`docs/验证机编译验证说明.md`、`docs/开发计划.md`、`docs/开发需求文档.md`、`docs/功能描述与使用手册.md`）在文首加 `> 历史文档` 横幅并注明红外功能已移除；验证每份文档首屏可见横幅，且 `README.md` 中的文档索引与实际文件一致
- [x] 3.4 删除随声波配网废弃的脚本（`scripts/acoustic_check/`、`scripts/sonic_wifi_config.html`）；`scripts/audio_debug_server.py` 保留（AudioDebugger 调试选项仍受支持）。验证 `scripts/release.py`、`scripts/build_default_assets.py`、`scripts/gen_lang.py` 未受影响且构建通过
- [x] 3.5 更新 `README.md` 中过期的功能清单、脚本说明与文档链接；验证文中给出的命令与路径在清理后的仓库中真实存在

## 4. 运行时缺陷修复

- [x] 4.1 修复 `~LcdDisplay` 重复释放：确认 `LcdDisplay` 与 `LvglDisplay` 析构中对同一批显示对象的释放路径，改为单一所有者释放；验证代码审查无二次 `lv_obj_del`/`free`，且构建通过
- [x] 4.2 修复 `LcdDisplay::subtitle_timer_` 生命周期：在析构前停止并删除定时器；验证所有创建路径都有对应销毁，构建通过
- [x] 4.3 修复 `protocol_` 跨任务访问：为 `CanEnterSleepMode()` 等定时器任务路径提供互斥保护或在主任务缓存结果；验证重置与查询不会并发访问同一 `unique_ptr`，构建通过
- [x] 4.4 修复 `BehaviorCfg` 数据竞争：对 `self.behavior.set` 的写入与动作/触摸/定时器任务的读取加锁或改用原子快照；验证所有读写点均经过同一同步入口，构建通过
- [x] 4.5 修复 `McpServer::tools_` 并发：确保工具注册只发生在初始化阶段，或对注册表加锁；验证运行期无并发写，构建通过
- [x] 4.6 将跨任务共享的 `volatile` 标志（`anim_running_`、`paused_`、`scan_running_`、`led_manual_` 等）改为 `std::atomic` 或纳入互斥保护；验证无 `volatile` 共享状态残留，构建通过
- [x] 4.7 为 `Camera` 基类增加虚析构，并确保 `EspVideo` 实例在板级析构时被释放；验证无新增泄漏告警，构建通过
- [ ] 4.8 （待真机验证）完成本组后执行全量构建并在真机冒烟：开机、配网、唤醒、一轮对话、触摸互动、舵机动作、拍照；验证无崩溃、无看门狗复位

## 5. 构建配置收敛

- [x] 5.1 将 `main/CMakeLists.txt` 中 146 个 `elseif(CONFIG_BOARD_TYPE_*)` 分支收敛为仅保留 `CONFIG_BOARD_TYPE_M5STACK_CORE_S3` 分支，并保留原有 `set(BOARD_TYPE "m5stack-core-s3")` 结构；验证 `python scripts/release.py m5stack-core-s3` 仍能解析板型且不报错
- [x] 5.2 缩减 `main/Kconfig.projbuild` 的板型选项至实际支持的板型，删除仅被其他板型引用的子菜单；验证 `idf.py reconfigure` 后 `CONFIG_BOARD_TYPE_M5STACK_CORE_S3=y` 仍生效
- [x] 5.3 删除仅服务于已删模块或已废弃功能的配置项（包括已确认不再需要的 `CONFIG_USE_WECHAT_MESSAGE_STYLE` 分支对应选项）；验证 `sdkconfig` 中不再出现悬空符号，构建通过
- [x] 5.4 完成本组后执行全量构建，验证镜像尺寸不增加，并记录配置项数量的下降

## 6. 架构拆分（行为不变）

- [x] 6.1 将 `m5stack_core_s3.cc` 中的 `shizhou_avatar` 渲染器整体迁出为独立源文件（纯移动，不改逻辑）；验证拆分前后 `nm` 中 `shizhou_avatar::` 符号集合一致，构建通过
- [ ] 6.2 （延后）需先为 `M5StackCoreS3Board` 建立声明头文件才能移出成员函数，属结构性重构，留待后续变更 将板级 MCP 工具注册（行为、动作、LED、拍照存卡等）迁出为独立文件；验证注册的工具名称集合不变，构建通过
- [x] 6.3 将外设驱动（SI12T、FT6336、PY32、BMI270）按职责拆分为独立文件；验证初始化顺序不变、构建通过
- [x] 6.4 删除 `lcd_display.cc` 中未启用的 `CONFIG_USE_WECHAT_MESSAGE_STYLE` 分支（约 450 行）；验证默认消息样式界面与拆分前一致，构建通过
- [ ] 6.5 （待真机验证）构建已通过；真机行为比对待验证 完成本组后执行全量构建与真机冒烟，验证镜像尺寸变化可解释（仅因删除死分支而下降），行为与第 4 组冒烟结果一致

## 7. 集成验证

- [x] 7.1 执行干净构建（`idf.py fullclean && idf.py build`），验证 `xiaozhi.bin` 小于 4,194,304 字节且余量不少于 49,152 字节
- [x] 7.2 对比 1.3 的 `baseline-symbols.txt` 与当前 `nm --defined-only` 输出，验证所有已删模块符号为 0、保留模块的核心符号未减少
- [ ] 7.3 （待真机验证）执行完整真机冒烟：开机、热点配网、唤醒词「土豆土豆」、一问一答、语音打断、触摸/摸头/摇晃、舵机扫视、拍照存卡、OTA 版本检查；验证全部通过且无异常复位
- [x] 7.4 更新 `README.md` 与 `CLAUDE.md` 记录本次清理的范围、镜像尺寸变化与验证结论，验证文档中引用的命令与文件均可对应

## 8. 触摸与唤醒词误触修复

- [x] 8.1 FT6336 长按摸头改用相对按下点的净位移（原逐帧累加，20ms 轮询下 1px 抖动 1.5s 可累加到 75px，越过 3px 阈值）；验证静止手指不再触发
- [x] 8.2 `I2cDevice::ReadRegs` 改为返回 bool，读取失败时跳过该帧判定，不再沿用部分写入的残留坐标；验证 `Ft6336::UpdateTouchPoint` 返回失败
- [x] 8.3 区分「舵机动作结束时刻」与「电容基线稳定时刻」，新增 `last_settle_ms_` 与 `kServoBaselineSettleMs(800ms)`，SI12T 守卫改用基线稳定时刻
- [x] 8.4 SI12T 与 FT6336 两条路径均增加「播报期间不判定摸头」，切断自问自答循环
- [x] 8.5 `IsTracking()` 改读 FaceTracker 内部真实跟随标志 `tracking_`（原为 `!IsPaused()`，静止时会把守卫降到短窗），`tracking_` 改为 `std::atomic<bool>`
- [x] 8.6 `CustomWakeWord::Stop()` 调用 `multinet_->clean()` 清理模型内部滑动窗口状态（根因：普通语音被续接成唤醒词命中）
- [x] 8.7 结果遍历循环条件去掉 `running_`，命中后仅跳过触发、不跳过其余结果的日志记录
- [x] 8.8 唤醒词阈值 0.20 → 0.30（实测真实喊话 prob 仅 0.386~0.402，原阈值余量不足一倍）
- [x] 8.9 `Protocol::IsTimeout()` 去掉日志副作用（纯查询函数被高频轮询，导致每秒刷一条 ERROR）
- [x] 8.10 WebSocket 增加 `OnPong` 回调，用 pong 刷新存活时间（常在线空闲时服务端不发消息，120s 后必然误判超时）
- [x] 8.11 同步更新 `docs/功能描述与使用手册.md`（删除已移除的红外章节、重编号、更新阈值与防误触发说明）、`docs/开发需求文档.md`（阈值 30%）、`BUGFIX.md`（新增 Bug #7/#8/#9）
- [x] 8.12 连带修复被假超时掩盖的休眠判据（`b8ea8e2`）：`CanEnterSleepMode()` 去掉 `IsAudioChannelOpened()` 判据，改用 `tts_start_pending_`；tts start 分支补 `SetPowerSaveLevel(PERFORMANCE)` 使推送唤醒能恢复背光与待机扫视

## Workflow follow-up

- Archive the change after the project's review requirements are satisfied.
- Verify the archived result and confirm the two capability specs are written into `openspec/specs/`.
