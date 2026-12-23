# Spec Delta

## Purpose

定义眼睛与头颈的协同视觉行为（眼先头后）、眨眼的半闭过渡与随机扫视的平滑过渡，让头部转动与表情变化看起来连贯自然。

## ADDED Requirements

### Requirement: 眼先头后（look lead）
头部需要转往目标方向时，眼睛 SHALL 先向该方向偏移；头部到位后约 300 毫秒内眼睛 SHALL 回到普通视线。该偏移 SHALL 叠加在基础视线之上，且总偏移 SHALL 不超过眼半径的 40%（约 3 像素）。固定视线表情 SHALL 优先于该偏移。

#### Scenario: 追踪时眼先动
- **WHEN** 人脸追踪请求头部转向某方向
- **THEN** 眼睛偏移朝该方向，且总偏移不超过眼半径的 40%

#### Scenario: 头到位后回中
- **WHEN** 头部到位后 300 毫秒内没有新的转向请求
- **THEN** 眼睛偏移回到普通视线

#### Scenario: 固定视线表情优先
- **WHEN** 当前表情为 Thinking、Embarrassed 或 Glance
- **THEN** 眼睛维持该表情的固定视线语义，不受 look lead 影响

### Requirement: 眨眼有半闭过渡
眨眼 SHALL 为连续过渡（约 150 毫秒闭合、再睁开），期间存在半闭帧；不允许眨眼的表情 SHALL 保持眼睛全开。

#### Scenario: 眨眼过程出现半闭
- **WHEN** 到达眨眼时刻
- **THEN** 眼睛开合度平滑减小到闭合再恢复，期间出现 0 与 1 之间的半闭帧

#### Scenario: 禁止眨眼的表情
- **WHEN** 当前表情为 Cool、Confident、Shocked、Winking、Kissy 或 Glance
- **THEN** 眼睛保持全开

### Requirement: 扫视平滑过渡
随机视线扫视 SHALL 平滑趋近新目标，不再瞬跳。

#### Scenario: 扫视切换
- **WHEN** 扫视计时到达并生成新的随机视线目标
- **THEN** 视线逐步趋近新目标，而非立即跳到新位置

### Requirement: 追踪稳定性
连续追踪 40 秒时，头部目标角度 SHALL NOT 出现 ±1 度的持续振荡。

#### Scenario: 连续追踪不振荡
- **WHEN** 摄像头前目标持续移动并被追踪 40 秒
- **THEN** 头部目标角度稳定跟随，无 ±1 度持续振荡
