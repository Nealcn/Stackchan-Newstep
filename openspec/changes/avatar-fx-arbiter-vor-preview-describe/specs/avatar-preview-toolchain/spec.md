# Spec Delta

## Purpose

让预览与真机运行同一份固件渲染源码：host 直接编译固件的渲染代码出图，消除"改真机参数预制预览不跟"的双端漂移，并作为视觉改动的验收工具。

## ADDED Requirements

### Requirement: host 直接编译固件同一份源码
预览工具 SHALL 在 host 上直接编译固件同一份渲染源码，SHALL NOT 复制或改写其渲染逻辑；固件渲染源码 SHALL 不为预览而修改。

#### Scenario: 不改固件源码即可编译预览
- **WHEN** 在 `tools/avatar-preview/` 下执行 `make`
- **THEN** 编译预览成功，且固件渲染源码无任何改动

#### Scenario: 固件参数改动同步到预览
- **WHEN** 修改固件中的某个渲染参数后重新 `make`
- **THEN** 预览输出的帧随之变化，证明编译的是同一份源码

### Requirement: 预览参数与输出
预览工具 SHALL 支持指定表情、叠加、视线、说话状态、是否 HUD 模式、帧数、帧间隔与输出目录；输出 SHALL 包含 PNG 与 320×240 RGB565（小端、行优先）raw 文件，供逐像素对比。

#### Scenario: 输出单帧
- **WHEN** 以 `--expr neutral --frames 1 --out out/` 运行
- **THEN** 输出目录中出现该帧的 PNG 与 320×240 RGB565 raw 文件

#### Scenario: 输出多帧序列
- **WHEN** 以 `--frames 40 --tick-ms 50 --out seq/` 运行
- **THEN** 输出 40 帧序列文件

### Requirement: 最小 LVGL 兼容层
预览 SHALL 只提供固件渲染代码实际引用的 LVGL 符号的 host 实现，SHALL NOT 引入 LVGL 本体依赖。

#### Scenario: 符号覆盖完整
- **WHEN** 编译并链接预览
- **THEN** 固件渲染代码引用的全部 LVGL 符号由兼容层提供，链接通过

### Requirement: 与真机转储可对比
预览输出 SHALL 能导出与真机经 `CONFIG_STACKCHAN_DEBUG_FRAME_DUMP` 转储相同规格的帧（4×4 平均降采样、80×60、RGB565 小端、行优先），供直接逐像素比较。

#### Scenario: 真机帧与预览帧对比
- **WHEN** 用预览工具生成同参数（表情/视线/HUD）的帧，与真机转储的 80×60 帧比较
- **THEN** 两者可按像素或分区计算差异
