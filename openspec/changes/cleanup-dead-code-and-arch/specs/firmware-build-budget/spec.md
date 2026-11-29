# Spec Delta

## Purpose

约束 StackChan 固件的构建产物与构建范围：镜像必须适配 OTA 分区并保留可升级余量，构建只纳入当前板卡实际使用的源码，避免上游多板遗留物继续侵占构建时间与维护面。

## ADDED Requirements

### Requirement: 固件镜像适配 OTA 分区并保留余量
构建产出的应用镜像 SHALL 小于 `ota_0` 分区大小，并至少保留 48 KiB 可用余量，以保证后续缺陷修复与 OTA 升级仍可发布。

#### Scenario: 默认配置构建
- **WHEN** 使用 `sdkconfig.defaults` 与 `sdkconfig.defaults.esp32s3` 执行 `idf.py build`
- **THEN** 构建成功
- **AND** `xiaozhi.bin` 小于 4,194,304 字节
- **AND** `xiaozhi.bin` 与分区上限之间剩余不少于 49,152 字节

### Requirement: 构建只纳入当前板卡使用的源码
构建系统 SHALL NOT 编译当前配置板卡无法实例化的源文件。板型选择必须保持可被 `scripts/release.py` 解析。

#### Scenario: 单板构建
- **WHEN** `CONFIG_BOARD_TYPE_M5STACK_CORE_S3=y`
- **THEN** `main` 组件的目标文件集合中不包含其他板卡的板级实现
- **AND** 不包含本板未使用的音频编解码器与显示驱动

#### Scenario: 发布脚本解析板型
- **WHEN** 执行 `python scripts/release.py m5stack-core-s3`
- **THEN** 脚本能从 `main/CMakeLists.txt` 解析出对应的板型配置符号
- **AND** 不因板型分支收敛而报错

### Requirement: 最终镜像不得包含不可达模块的符号
最终镜像 SHALL NOT 包含本板无法实例化的类、函数或类型信息符号。该要求以 ELF 符号表为验证依据。

#### Scenario: 符号表检查
- **WHEN** 对 `build/xiaozhi.elf` 执行 `nm --defined-only`
- **THEN** 已删除模块的类型信息与方法符号均不出现
- **AND** 仍被使用的模块符号保持不变
