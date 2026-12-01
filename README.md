# Mini-Bitcask

基于 C++17 标准库实现的轻量级持久化键值存储引擎（零第三方依赖），参照 Bitcask 日志追加式存储模型设计，支持线程安全的并发读写控制、OS 级持久性落盘、数据完整性校验、崩溃尾部截断恢复、多文件切分、安全 Compaction 以及 Hint 索引加速启动。

## 核心特性

- **零第三方依赖**：纯 C++17 标准库实现，提供 `bitcask_core` 静态库与 `bitcask_cli` 命令行工具，配套 Python 3 标准库测试与基准脚本。
- **多线程并发安全（v2.0）**：基于 C++17 `std::shared_mutex` 实现多读单写并发控制；`Get` 持有共享锁（`std::shared_lock`）并使用栈上局部只读文件句柄定位读取（并发读互不阻塞且无共享流位置竞争），`Put`/`Del`/`Compact`/`Sync`/`Close` 持有独占锁（`std::unique_lock`）串行执行并确保 `Compact` 无法在并发读期间删除旧文件。
- **OS 级持久性落盘（v2.0）**：活跃日志文件采用 RAII 封装的二进制 `FILE*` 句柄（Windows 使用 `_wfsopen(..., _SH_DENYNO)` 放开共享读），支持 `Options::sync_on_write` 与显式 `DB::Sync()`（Windows 调用 `_commit(_fileno(fp))`，POSIX 调用 `fsync(fileno(fp))`）。
- **显式小端序与 CRC32 校验**：所有定长整数采用逐字节小端序编解码（禁止结构体直接内存强转），每条日志与 Hint 记录均附带 IEEE 802.3 CRC32（`0xEDB88320`）校验和。
- **崩溃恢复**：启动按 `file_id` 升序扫描日志文件，自动清理残留临时文件（`*.data.tmp`、`*.hint.tmp`），仅截断最新活跃文件末尾残缺或校验失败的尾部，对只读历史文件损坏严格报错。
- **多文件切分与安全 Compaction**：活跃文件达到 `Options::max_file_size`（默认 4 MiB）自动轮转；压缩流程严格遵循“写临时文件 -> 刷盘关闭 -> 原子重命名上线 -> 切换内存索引与句柄 -> 按 `file_id` 升序删除旧文件”。
- **Hint 索引加速启动与自动回退**：Compaction 同步生成 `<file_id>.hint` 索引文件；重启优先完整解析并校验对应 `.hint` 跳过大 Value 扫描，若 `.hint` 缺失、空截断、CRC 错误或偏移越界，自动回退扫描对应 `.data` 文件重建索引。

## 存储架构与二进制格式

### 磁盘与内存模型

- **内存索引与并发模型**：`std::unordered_map<std::string, IndexEntry>` 记录每个存活键所在的 `file_id`、记录偏移 `offset` 与总字节长度 `size`；由 `mutable std::shared_mutex` 保护多读单写语义。
- **写入/删除路径**：`Put` 与 `Del`（写入 Tombstone 墓碑）在独占锁下顺序追加到当前活跃 `.data` 文件并立即 `fflush`；若 `Options::sync_on_write == true` 或显式调用 `DB::Sync()`，则进一步调用 `_commit`/`fsync` 落盘。
- **读取路径**：`Get` 在共享锁下检索内存索引并校验偏移边界，随后打开局部只读文件句柄完成定位读取与 CRC32 校验（支持多读并发与关闭安全防护）。
- **Compaction 与 Hint**：在独占锁下将全部存活键最新值写入新 `.data` 文件，并配套生成 `.hint` 文件记录键位置；随后删除旧 `.data`/`.hint` 并创建新的空活跃文件。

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
│   ├── test_record.cpp      # 编解码、CRC32 与边界防护单测
│   ├── test_db.cpp          # CRUD、持久化、尾部截断与防篡改单测
│   ├── test_compaction.cpp  # 多文件轮转、压缩回收与损坏边界单测
│   ├── test_hint.cpp        # Hint 编解码、加速恢复与损坏/缺失回退单测
│   └── test_concurrency.cpp # 多读多写混合压测、OS 级落盘与 Close 防护单测
└── scripts/
    ├── test_recovery.py      # CLI 跨进程持久化与崩溃尾部截断黑盒测试
    ├── bench_and_compact.py  # 读写吞吐、Compaction 回收与 --sync 开关对比压测
    └── bench_recovery.py     # 有/无 Hint 冷启动恢复耗时对比脚本
```

## 构建、测试与 CLI 用法

### Windows 构建与 C++ 单元测试

**MSVC（多配置生成器，推荐 Release 进行基准测试）：**

```powershell
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

**MinGW-w64（单配置生成器）：**

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
ctest --test-dir build --output-on-failure
```

### Python 集成测试与基准脚本

（以下示例以 MSVC Release 输出路径 `build/Release/bitcask_cli.exe` 为例；MinGW 构建请使用 `build/bitcask_cli.exe`。）

```powershell
python scripts/test_recovery.py --cli build/Release/bitcask_cli.exe
python scripts/bench_and_compact.py --cli build/Release/bitcask_cli.exe
python scripts/bench_recovery.py --cli build/Release/bitcask_cli.exe
```

### CLI 用法示例

```powershell
# 写入、读取、删除与压缩（put / del / batch 支持 --sync 开启 OS 级落盘）
.\build\Release\bitcask_cli.exe .\mydb put user:1 alice --sync
.\build\Release\bitcask_cli.exe .\mydb get user:1
.\build\Release\bitcask_cli.exe .\mydb del user:1 --sync
.\build\Release\bitcask_cli.exe .\mydb compact

# 可选指定文件切分阈值（字节）与 --sync，进入 stdin/stdout 批处理模式
.\build\Release\bitcask_cli.exe .\mydb batch --max-file-size 4096 --sync
# batch 模式支持行命令：put <key> <value> / get <key> / del <key> / compact / quit
```

## 实测基准数据

测试环境：Windows，MSVC Release 构建（`build/Release/bitcask_cli.exe`）。

### 1. 批处理吞吐与 Compaction 空间回收（`scripts/bench_and_compact.py`）

| 指标项 | 实测结果 |
| :--- | :--- |
| 文件切分阈值（`--max-file-size`） | `4,096 bytes` |
| 写入负载 | `1,000 puts + 2,000 overwrites + 300 dels = 3,300 ops` |
| 写入耗时 / 吞吐（`--sync` 关闭） | `0.0958 s` / `34,443.7 ops/sec` |
| 压缩前文件数与总大小 | `59 files` / `237,300 bytes` |
| Compaction 耗时 | `0.0279 s` |
| 压缩后文件数与总大小 | `15 files` / `53,900 bytes` |
| 空间回收量与回收率 | `183,400 bytes`（`77.29%`） |
| 重启读取校验负载 | `700 live + 300 deleted = 1,000 ops` |
| 读取耗时 / 吞吐 | `0.0778 s` / `12,852.8 ops/sec` |

### 2. `--sync` 开关写入吞吐对比（200 次 `put`，`scripts/bench_and_compact.py`）

| 写入模式 | 耗时（200 puts） | 吞吐 | 单次平均延迟 | 相对开销 |
| :--- | :--- | :--- | :--- | :--- |
| **`--sync OFF`（仅用户态 `fflush`）** | `0.0114 s` | **`17,573.6 ops/sec`** | `0.057 ms/op` | `1.00x` |
| **`--sync ON`（OS 级 `_commit`/`fsync`）** | `0.0649 s` | **`3,083.3 ops/sec`** | `0.324 ms/op` | `5.70x slower` |

### 3. 有/无 Hint 冷启动耗时对比（`scripts/bench_recovery.py`）

数据集：`1,000` 条记录，每条 Value `4,096` 字节（压缩后 `.data` 共 `2` 个文件 `4,117,000 bytes`，配套 `.hint` 共 `1` 个文件 `28,000 bytes`）；测量方式为连续 `5` 次独立冷启动执行 `bitcask_cli <dir> get <key>`（Release 构建，包含 Windows 子进程拉起与运行时开销）。

| 启动模式 | 5 次实测耗时（ms） | 平均冷启动耗时 | 加速比 |
| :--- | :--- | :--- | :--- |
| **有 `.hint`（优先索引恢复）** | `9.57, 10.11, 9.49, 9.88, 9.53` | **`9.72 ms`** | **`1.61x`** |
| **无 `.hint`（回退全量扫描 `.data`）** | `15.70, 15.45, 15.87, 15.41, 15.59` | **`15.60 ms`** | `1.00x` |
