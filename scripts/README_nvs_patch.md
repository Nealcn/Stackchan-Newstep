# NVS 分区修改工具

`nvs_patch.py` 用于**原地修改设备上已持久化的配置**，而不必擦除整个
NVS 分区（擦除会丢失 WiFi 凭据、服务器地址、舵机零点等）。

## 背景

本机板型的交互灵敏度等参数存在 NVS 的 `behav` 命名空间里，运行时由
`M5StackCoreS3Board::LoadBehaviorCfg()` 读取。这些值一旦被 MCP
`self.behavior.set` 写入就会持久化，**修改代码里的默认值对已配网设备无效**。

## 用法

```bash
# 1. 读出 NVS 分区（偏移/大小取自 partitions/v1/16m_stackchan.csv）
esptool.py --chip esp32s3 -p COM4 read_flash 0x9000 0x4000 nvs.bin

# 2. 查看现有键值（只列键名/类型/数值，字符串与二进制只显示长度）
python scripts/nvs_patch.py nvs.bin --list
python scripts/nvs_patch.py nvs.bin --list --ns behav

# 3. 修改单个整数键（原地打补丁，其余字节保持不变）
python scripts/nvs_patch.py nvs.bin --set 4 --key touch_frames --ns behav

# 4. 写回设备
esptool.py --chip esp32s3 -p COM4 write_flash 0x9000 nvs.bin
```

## 实现要点

- NVS 条目固定 32 字节：`[0]=namespace_id` `[1]=type` `[2:4]=span`
  `[4:8]=CRC32` `[8:24]=key` `[24:32]=value`
- 改值后重算该条目 CRC32（覆盖 `raw[0:4] + raw[8:32]`），页头 CRC 不受影响
- 命名空间以独立定义条目存在：`raw[0]=0, type=0x01, raw[8:24]=名称, raw[24]=id`
- 只支持定长整数类型（u8/i8/u16/i16/u32/i32/u64/i64）；
  字符串与二进制需用 `nvs_partition_gen.py` 整分区重建

## 安全提示

- 工具不会打印字符串与二进制内容，避免把 WiFi 密码等凭据写进日志
- NVS 分区含设备凭据，**不要提交到版本库**（已由 `.gitignore` 覆盖）
- 操作前建议先备份分区二进制
