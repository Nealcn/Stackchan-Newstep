#!/usr/bin/env python3
"""原地修改 NVS 分区中的单个键值。

用于修改设备上已持久化的配置（如 behav 命名空间的触摸灵敏度），
而不必擦除整个 NVS 分区（那会丢失 WiFi 凭据、服务器地址等）。

用法:
    # 1. 读出 NVS 分区（偏移/大小取自分区表）
    esptool.py --chip esp32s3 -p COM4 read_flash 0x9000 0x4000 nvs.bin

    # 2. 查看现有键值（只列出键名与类型，不打印凭据内容）
    python scripts/nvs_patch.py nvs.bin --list

    # 3. 修改单个键（原地打补丁，其余字节保持不变）
    python scripts/nvs_patch.py nvs.bin --set touch_frames=4 --ns behav

    # 4. 写回设备
    esptool.py --chip esp32s3 -p COM4 write_flash 0x9000 nvs.bin

原理:
    NVS 条目固定 32 字节: [0]=namespace_id [1]=type [2:4]=span
    [4:8]=CRC32 [8:24]=key [24:32]=value。改值后需重算该条目的
    CRC32（覆盖 raw[0:4] + raw[8:32]），页头 CRC 不受影响。
"""
import argparse
import sys
from zlib import crc32

PAGE_SIZE = 4096
ENTRY_SIZE = 32
HEADER_SIZE = 32

# NVS 条目类型 -> (每字节位数, 是否为变长类型)
ITEM_TYPES = {
    0x01: ('u8', 1), 0x11: ('i8', 1),
    0x02: ('u16', 2), 0x12: ('i16', 2),
    0x04: ('u32', 4), 0x14: ('i32', 4),
    0x08: ('u64', 8), 0x18: ('i64', 8),
    0x21: ('string', None), 0x41: ('blob', None),
    0x42: ('blob_data', None), 0x48: ('blob_index', None),
}


def iter_entries(data):
    """遍历分区中所有条目，产出 (page_index, entry_offset, entry_bytes)。"""
    for page_idx in range(len(data) // PAGE_SIZE):
        base = page_idx * PAGE_SIZE
        off = HEADER_SIZE
        while off + ENTRY_SIZE <= PAGE_SIZE:
            raw = data[base + off: base + off + ENTRY_SIZE]
            if raw[0] == 0xFF and raw[1] == 0xFF:
                off += ENTRY_SIZE
                continue
            yield page_idx, off, raw
            off += ENTRY_SIZE


def decode_key(raw):
    """从条目中解析键名与命名空间 id。"""
    key = bytes(raw[8:24]).rstrip(b'\x00')
    try:
        return raw[0], key.decode('ascii')
    except UnicodeDecodeError:
        return raw[0], None


def decode_value(raw):
    """解码条目值。字符串/二进制只返回长度，不返回内容（避免泄露凭据）。"""
    etype = raw[1]
    if etype not in ITEM_TYPES:
        return None, None
    name, width = ITEM_TYPES[etype]
    data = raw[24:32]
    if width is None:
        size = int.from_bytes(data[:2], 'little')
        return name, f'<{size} bytes>'
    signed = bool(etype & 0xF0)
    return name, int.from_bytes(data[:width], 'little', signed=signed)


def find_namespace_id(data, namespace):
    """找出命名空间对应的 id。

    命名空间在 NVS 中以一条独立的"定义条目"存在:
    raw[0]=0, type=0x01(u8), raw[8:24]=命名空间名, raw[24]=命名空间 id。
    """
    want = namespace.encode('ascii')
    for _, _, raw in iter_entries(data):
        if raw[0] == 0x00 and raw[1] == 0x01:
            if bytes(raw[8:24]).rstrip(b'\x00') == want:
                return raw[24]
    return None


def cmd_list(data, args):
    """列出条目。只打印键名、类型与数值；字符串/二进制只显示长度。"""
    ns_id = args.ns_id
    if args.ns:
        resolved = find_namespace_id(data, args.ns)
        if resolved is None:
            raise SystemExit(f"namespace '{args.ns}' not found")
        ns_id = resolved

    shown = 0
    for _, _, raw in iter_entries(data):
        # 跳过命名空间定义条目
        if raw[0] == 0x00 and raw[1] == 0x01:
            continue
        entry_ns, key = decode_key(raw)
        if key is None:
            continue
        if ns_id is not None and entry_ns != ns_id:
            continue
        tname, value = decode_value(raw)
        if tname is None:
            continue
        print(f"ns={entry_ns:3d} key={key:<24} type={tname:<10} value={value}")
        shown += 1
    print(f"-- {shown} entries")


def cmd_set(data, args):
    """原地修改单个键的值并重算条目 CRC。"""
    ns_id = args.ns_id
    if args.ns:
        resolved = find_namespace_id(data, args.ns)
        if resolved is None:
            raise SystemExit(f"namespace '{args.ns}' not found")
        ns_id = resolved

    key_bytes = args.key.encode('ascii')
    if len(key_bytes) > 16:
        raise SystemExit("key too long (max 16 bytes)")

    for page_idx, off, raw in iter_entries(data):
        entry_ns, entry_key = decode_key(raw)
        if entry_ns != ns_id or entry_key != args.key:
            continue
        etype = raw[1]
        if etype not in ITEM_TYPES:
            raise SystemExit(f"unsupported type 0x{etype:02x}")
        name, width = ITEM_TYPES[etype]
        if width is None:
            raise SystemExit(f"type {name} not supported for --set; "
                             "edit by hand or use a CSV rewrite")

        signed = bool(etype & 0xF0)
        old = int.from_bytes(raw[24:24 + width], 'little', signed=signed)
        if old == args.value:
            print(f"ns={ns_id} key={args.key} already {args.value}, no change")
            return
        if not (-(1 << (width * 8 - 1)) <= args.value < (1 << (width * 8))):
            raise SystemExit(f"value out of range for {name}")

        e = bytearray(raw)
        e[24:24 + width] = args.value.to_bytes(width, 'little', signed=signed)
        crc = crc32(bytes(e[0:4]) + bytes(e[8:32]), 0xFFFFFFFF)
        e[4:8] = crc.to_bytes(4, 'little')

        base = page_idx * PAGE_SIZE
        data[base + off: base + off + ENTRY_SIZE] = e
        print(f"patched page {page_idx} entry@{off}: "
              f"ns={ns_id} {args.key} {old} -> {args.value} (crc=0x{crc:08x})")
        return

    raise SystemExit(f"key '{args.key}' (ns={ns_id}) not found")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("binary", help="NVS 分区二进制文件")
    parser.add_argument("--list", action="store_true", help="列出条目")
    parser.add_argument("--set", metavar="KEY=VALUE", help="设置整数值键")
    parser.add_argument("--key", help="要修改的键名（与 --set 配合）")
    parser.add_argument("--ns", help="命名空间名，如 behav")
    parser.add_argument("--ns-id", type=int, help="命名空间 id（数字，直接指定）")
    args = parser.parse_args()

    data = bytearray(open(args.binary, 'rb').read())
    if len(data) % PAGE_SIZE:
        raise SystemExit(f"file size {len(data)} is not a multiple of {PAGE_SIZE}")

    if args.set:
        if not args.key:
            raise SystemExit("--set requires --key")
        if '=' in args.set:
            k, v = args.set.split('=', 1)
            args.key = k
            args.value = int(v)
        else:
            args.value = int(args.set)
        cmd_set(data, args)
        open(args.binary, 'wb').write(data)
        print("written")
    else:
        cmd_list(data, args)


if __name__ == '__main__':
    main()
