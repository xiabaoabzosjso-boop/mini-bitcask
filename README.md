# Mini-Bitcask

基于 C++17 标准库实现的轻量级持久化键值存储引擎（零第三方依赖），参照 Bitcask 日志追加式存储模型设计，支持数据完整性校验、崩溃尾部截断恢复、多文件切分、安全 Compaction 以及 Hint 索引加速启动。

## 核心特性

- **零第三方依赖**：纯 C++17 标准库实现，提供 `bitcask_core` 静态库与 `bitcask_cli` 命令行工具，配套 Python 3 标准库测试与基准脚本。
- **显式小端序与 CRC32 校验**：所有定长整数采用逐字节小端序编解码（禁止结构体直接内存强转），每条日志与 Hint 记录均附带 IEEE 802.3 CRC32（`0xEDB88320`）校验和。
- **崩溃恢复**：启动按 `file_id` 升序扫描日志文件，自动清理残留临时文件（`*.data.tmp`、`*.hint.tmp`），仅截断最新活跃文件末尾残缺或校验失败的尾部，对只读历史文件损坏严格报错。
- **多文件切分与安全 Compaction**：活跃文件达到 `Options::max_file_size`（默认 4 MiB）自动轮转；压缩流程严格遵循“写临时文件 -> 刷盘关闭 -> 原子重命名上线 -> 切换内存索引与句柄 -> 按 `file_id` 升序删除旧文件”。
- **Hint 索引加速启动与自动回退**：Compaction 同步生成 `<file_id>.hint` 索引文件；重启优先完整解析并校验对应 `.hint` 跳过大 Value 扫描，若 `.hint` 缺失、空截断、CRC 错误或偏移越界，自动回退扫描对应 `.data` 文件重建索引。

## 存储架构与二进制格式

### 磁盘与内存模型

- **内存索引**：`std::unordered_map<std::string, IndexEntry>` 记录每个存活键所在的 `file_id`、记录偏移 `offset` 与总字节长度 `size`。
- **写入/删除路径**：`Put` 与 `Del`（写入 Tombstone 墓碑）直接顺序追加到当前活跃 `.data` 文件并立即 `flush()`，随后更新内存索引。
- **读取路径**：`Get` 根据内存索引精确定位单次磁盘偏移并读取整条记录，重新校验 CRC32、记录类型与键名一致后返回 Value。
- **Compaction 与 Hint**：仅保留全部存活键的最新值写入新 `.data` 文件，并配套生成 `.hint` 文件记录键位置；随后删除旧 `.data`/`.hint` 并创建新的空活跃文件。

### 二进制记录布局

1. **数据记录（`<file_id>.data`，13B 固定头 + 变长载荷）**

   ```text
   +-----------+-----------+-------------+---------------+---------+-----------+
   | CRC32(4B) | Flags(1B) | KeySize(4B) | ValueSize(4B) | Key     | Value     |
   +-----------+-----------+-------------+---------------+---------+-----------+
   |<------------------------ CRC32 校验范围 --------------------------------->|
   ```

   - `Flags`：`0x00` 表示正常写入记录（`Normal`），`0x01` 表示删除墓碑（`Tombstone`）。

2. **Hint 索引记录（`<file_id>.hint`，20B 固定头 + 变长键）**

   ```text
   +-----------+-------------+------------------+----------------+---------+
   | CRC32(4B) | KeySize(4B) | RecordOffset(8B) | RecordSize(4B) | Key     |
   +-----------+-------------+------------------+----------------+---------+
   |<------------------------ CRC32 校验范围 ----------------------------->|
   ```

## 目录结构

```text
.
├── CMakeLists.txt
├── include/bitcask/
│   ├── crc32.hpp         # IEEE 802.3 CRC32 接口
│   ├── record.hpp        # Data 与 Hint 记录小端序编解码接口
│   └── db.hpp            # DB 存储引擎公开 API
├── src/
│   ├── crc32.cpp
│   ├── record.cpp
│   ├── db.cpp
│   └── main.cpp          # CLI 与 batch 交互模式入口
├── tests/
│   ├── test_record.cpp   # 编解码、CRC32 与边界防护单测
│   ├── test_db.cpp       # CRUD、持久化、尾部截断与防篡改单测
│   ├── test_compaction.cpp # 多文件轮转、压缩回收与损坏边界单测
│   └── test_hint.cpp     # Hint 编解码、加速恢复与损坏/缺失回退单测
└── scripts/
    ├── test_recovery.py      # CLI 跨进程持久化与崩溃尾部截断黑盒测试
    ├── bench_and_compact.py  # 读写吞吐压测与 Compaction 空间回收验证
    └── bench_recovery.py     # 有/无 Hint 冷启动恢复耗时对比脚本
```

## 构建、测试与 CLI 用法

### Windows 构建与 C++ 单元测试

**MSVC（多配置生成器）：**

```powershell
cmake -S . -B build
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```

**MinGW-w64（单配置生成器）：**

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
ctest --test-dir build --output-on-failure
```

### Python 集成测试与基准脚本

（以下示例以 MSVC Debug 输出路径 `build/Debug/bitcask_cli.exe` 为例；MinGW 构建请使用 `build/bitcask_cli.exe`。）

```powershell
python scripts/test_recovery.py --cli build/Debug/bitcask_cli.exe
python scripts/bench_and_compact.py --cli build/Debug/bitcask_cli.exe
python scripts/bench_recovery.py --cli build/Debug/bitcask_cli.exe
```

### CLI 用法示例

```powershell
# 写入、读取、删除与压缩
.\build\Debug\bitcask_cli.exe .\mydb put user:1 alice
.\build\Debug\bitcask_cli.exe .\mydb get user:1
.\build\Debug\bitcask_cli.exe .\mydb del user:1
.\build\Debug\bitcask_cli.exe .\mydb compact

# 可选指定文件切分阈值（字节），或进入 stdin/stdout 批处理模式
.\build\Debug\bitcask_cli.exe .\mydb batch --max-file-size 4096
# batch 模式支持行命令：put <key> <value> / get <key> / del <key> / compact / quit
```

## 实测基准数据

测试环境：Windows，MSVC Release 构建（`build/Release/bitcask_cli.exe`）。

### 1. 批处理吞吐与 Compaction 空间回收（`scripts/bench_and_compact.py`）

| 指标项 | 实测结果 |
| :--- | :--- |
| 文件切分阈值（`--max-file-size`） | `4,096 bytes` |
| 写入负载 | `1,000 puts + 2,000 overwrites + 300 dels = 3,300 ops` |
| 写入耗时 / 吞吐 | `0.1051 s` / `31,389.5 ops/sec` |
| 压缩前文件数与总大小 | `59 files` / `237,300 bytes` |
| Compaction 耗时 | `0.0284 s` |
| 压缩后文件数与总大小 | `15 files` / `53,900 bytes` |
| 空间回收量与回收率 | `183,400 bytes`（`77.29%`） |
| 重启读取校验负载 | `700 live + 300 deleted = 1,000 ops` |
| 读取耗时 / 吞吐 | `0.0220 s` / `45,528.4 ops/sec` |

### 2. 有/无 Hint 冷启动耗时对比（`scripts/bench_recovery.py`）

数据集：`1,000` 条记录，每条 Value `4,096` 字节（压缩后 `.data` 共 `2` 个文件 `4,117,000 bytes`，配套 `.hint` 共 `1` 个文件 `28,000 bytes`）；测量方式为连续 `5` 次独立冷启动执行 `bitcask_cli <dir> get <key>`（Release 构建，包含 Windows 子进程拉起与运行时开销）。

| 启动模式 | 5 次实测耗时（ms） | 平均冷启动耗时 | 加速比 |
| :--- | :--- | :--- | :--- |
| **有 `.hint`（优先索引恢复）** | `10.01, 10.42, 10.30, 10.11, 9.99` | **`10.17 ms`** | **`1.62x`** |
| **无 `.hint`（回退全量扫描 `.data`）** | `16.88, 16.05, 16.30, 17.22, 15.94` | **`16.48 ms`** | `1.00x` |
