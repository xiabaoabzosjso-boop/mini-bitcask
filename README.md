# Mini-Bitcask

[![CI](https://github.com/xiabaoabzosjso-boop/mini-bitcask/actions/workflows/ci.yml/badge.svg)](https://github.com/xiabaoabzosjso-boop/mini-bitcask/actions/workflows/ci.yml)

基于 C++17 标准库实现的轻量级持久化键值存储引擎（零第三方依赖），参照 Bitcask 日志追加式存储模型设计，支持跨平台 TCP / RESP2 网络服务端（`bitcask_server`）、原子批量写入（`WriteBatch`）与崩溃自动回滚、线程安全的并发读写控制、OS 级持久性落盘、数据完整性校验、崩溃尾部截断恢复、多文件切分、安全 Compaction 以及 Hint 索引加速启动。

## 核心特性

- **零第三方依赖**：纯 C++17 标准库与系统 Socket API 实现，提供 `bitcask_core` 静态库、`bitcask_cli` 命令行工具与 `bitcask_server` 网络服务端，配套 Python 3 标准库测试与基准脚本。
- **跨平台 TCP / RESP2 网络服务端（v3.0）**：基于原生 Winsock2（Windows）与 POSIX Socket（Linux）构建多线程并发服务端，支持多客户端并发连接、流式 RESP2 协议解析（二进制安全处理 `\0`/`\r\n`、TCP 半包拼接与粘包流水线切分、防超大长度恶意分配）、`--port 0` 动态端口分配以及 `SHUTDOWN` 优雅停机；兼容 `PING` / `SET` / `GET` / `DEL` / `MSET`（复用 `WriteBatch` 原子提交）/ `COMPACT` / `QUIT` / `SHUTDOWN`。
- **原子批量写入与组提交（v2.1）**：提供 `WriteBatch`（`Put`/`Del`/`Clear`/`Size`/`Empty`）与 `DB::Write(batch)`；整批不跨文件切分，以 `BatchPut`（`0x02`）/ `BatchDel`（`0x03`）连续拼接并在末尾附加 `BatchCommit`（`0x04`，4B 小端序操作总数）一次性写入刷盘；若 `--sync` 开启则整批仅执行一次 `_commit`/`fsync` 组提交（Group Commit）；重启未见到合法 `BatchCommit` 时自动整批丢弃并截断活跃文件回批次起点。
- **多线程并发安全（v2.0）**：基于 C++17 `std::shared_mutex` 实现多读单写并发控制；`Get` 持有共享锁（`std::shared_lock`）并使用栈上局部只读文件句柄定位读取（并发读互不阻塞且无共享流位置竞争），`Put`/`Del`/`Write`/`Compact`/`Sync`/`Close` 持有独占锁（`std::unique_lock`）串行执行并确保 `Compact` 无法在并发读期间删除旧文件。
- **OS 级持久性落盘（v2.0）**：活跃日志文件采用 RAII 封装的二进制 `FILE*` 句柄（Windows 使用 `_wfsopen(..., _SH_DENYNO)` 放开共享读），支持 `Options::sync_on_write` 与显式 `DB::Sync()`（Windows 调用 `_commit(_fileno(fp))`，POSIX 调用 `fsync(fileno(fp))`）。
- **显式小端序与 CRC32 校验**：所有定长整数采用逐字节小端序编解码（禁止结构体直接内存强转），每条日志与 Hint 记录均附带 IEEE 802.3 CRC32（`0xEDB88320`）校验和。
- **崩溃恢复**：启动按 `file_id` 升序扫描日志文件，自动清理残留临时文件（`*.data.tmp`、`*.hint.tmp`），仅截断最新活跃文件末尾残缺或校验失败的尾部，对只读历史文件损坏严格报错。
- **多文件切分与安全 Compaction**：活跃文件达到 `Options::max_file_size`（默认 4 MiB）自动轮转；压缩流程严格遵循“写临时文件 -> 刷盘关闭 -> 原子重命名上线 -> 切换内存索引与句柄 -> 按 `file_id` 升序删除旧文件”。
- **Hint 索引加速启动与自动回退**：Compaction 同步生成 `<file_id>.hint` 索引文件；重启优先完整解析并校验对应 `.hint` 跳过大 Value 扫描，若 `.hint` 缺失、空截断、CRC 错误或偏移越界，自动回退扫描对应 `.data` 文件重建索引。

## 存储架构与二进制格式

### 磁盘与内存模型

- **内存索引与并发模型**：`std::unordered_map<std::string, IndexEntry>` 记录每个存活键所在的 `file_id`、记录偏移 `offset` 与总字节长度 `size`；由 `mutable std::shared_mutex` 保护多读单写语义。
- **写入/删除路径**：`Put`、`Del`（写入 Tombstone 墓碑）与 `Write(batch)` 在独占锁下顺序追加到当前活跃 `.data` 文件并立即 `fflush`；若 `Options::sync_on_write == true` 或显式调用 `DB::Sync()`，则进一步调用 `_commit`/`fsync` 落盘。`Write(batch)` 在写入前先校验参数合法性与文件剩余空间（必要时先轮转），再整批一次落盘并一次性更新 `index_`。
- **读取路径**：`Get` 在共享锁下检索内存索引并校验偏移边界，随后打开局部只读文件句柄完成定位读取与 CRC32 校验（支持 `Normal` 与 `BatchPut` 记录）。
- **Compaction 与 Hint**：在独占锁下将全部存活键最新值以干净的 `RecordFlags::Normal` 格式写入新 `.data` 文件（剥离历史 `BatchPut`/`BatchCommit` 标记），并配套生成 `.hint` 文件记录键位置；随后删除旧 `.data`/`.hint` 并创建新的空活跃文件。

### 二进制记录布局

1. **数据记录（`<file_id>.data`，13B 固定头 + 变长载荷）**

   ```text
   +-----------+-----------+-------------+---------------+---------+-----------+
   | CRC32(4B) | Flags(1B) | KeySize(4B) | ValueSize(4B) | Key     | Value     |
   +-----------+-----------+-------------+---------------+---------+-----------+
   |<------------------------ CRC32 校验范围 --------------------------------->|
   ```

   - `Flags`：`0x00` 表示正常写入记录（`Normal`），`0x01` 表示删除墓碑（`Tombstone`），`0x02` 表示批内写入（`BatchPut`），`0x03` 表示批内删除（`BatchDel`），`0x04` 表示批次提交标记（`BatchCommit`，`key` 为空，`value` 为 4B 小端序 `uint32_t` 记录本批操作条数）。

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
│   ├── db.hpp            # DB 存储引擎公开 API
│   ├── resp.hpp          # RESP2 协议流式解析与编码接口
│   └── server.hpp        # 跨平台 TCP / RESP2 服务端接口
├── src/
│   ├── crc32.cpp
│   ├── record.cpp
│   ├── db.cpp
│   ├── resp.cpp          # RESP2 协议编解码实现
│   ├── server.cpp        # 跨平台 Socket 与多线程命令调度实现
│   ├── server_main.cpp   # bitcask_server 服务端入口
│   └── main.cpp          # CLI 与 batch 交互模式入口
├── tests/
│   ├── test_record.cpp      # 编解码、CRC32 与边界防护单测
│   ├── test_db.cpp          # CRUD、持久化、尾部截断与防篡改单测
│   ├── test_compaction.cpp  # 多文件轮转、压缩回收与损坏边界单测
│   ├── test_hint.cpp        # Hint 编解码、加速恢复与损坏/缺失回退单测
│   ├── test_concurrency.cpp # 多读多写混合压测、OS 级落盘与 Close 防护单测
│   ├── test_batch.cpp       # WriteBatch 原子提交、参数拒绝、崩溃回滚与压缩单测
│   └── test_resp.cpp        # RESP2 二进制安全、半包、粘包与边界防护单测
└── scripts/
    ├── test_recovery.py      # CLI 跨进程持久化与崩溃尾部截断黑盒测试
    ├── test_server.py        # TCP / RESP2 服务端半包粘包、并发与重启持久化测试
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
python scripts/test_server.py --server build/Release/bitcask_server.exe
python scripts/bench_and_compact.py --cli build/Release/bitcask_cli.exe
python scripts/bench_recovery.py --cli build/Release/bitcask_cli.exe
```

### 服务端用法与 RESP2 命令（v3.0）

```powershell
# 启动网络服务端（默认监听 127.0.0.1:6379，支持 --port 0 动态分配空闲端口）
.\build\Release\bitcask_server.exe .\mydb --host 127.0.0.1 --port 6379 --max-file-size 4194304 --sync
# 监听就绪后会在 stdout 立即输出并刷新：LISTENING 127.0.0.1:<actual_port>
```

| 命令（大小写不敏感） | 说明 | 返回值 |
| :--- | :--- | :--- |
| `PING [msg]` | 连通性检测 | 无参 `+PONG\r\n`，有参 Bulk String `<msg>` |
| `SET <key> <value>` | 写入/覆盖键值（支持二进制值） | `+OK\r\n`（空键返回 `-ERR ...`） |
| `GET <key>` | 查询键值 | 命中返回 Bulk String，未命中返回 `$-1\r\n` |
| `DEL <key>` | 删除键 | 成功 `:1\r\n`，不存在 `:0\r\n` |
| `MSET <k1> <v1> [<k2> <v2> ...]` | 复用 `WriteBatch` 原子批量写入 | `+OK\r\n`（参数非法返回 `-ERR ...`） |
| `COMPACT` | 触发全量日志压缩与 Hint 生成 | `+OK\r\n` |
| `QUIT` | 关闭当前客户端连接 | `+OK\r\n` 后断开 |
| `SHUTDOWN` | 停止接收新连接、等待工作线程退出并安全关闭 DB | `+OK\r\n` 后进程以退出码 `0` 退出 |

### CLI 用法示例

```powershell
# 写入、读取、删除与压缩（put / del / batch 支持 --sync 开启 OS 级落盘）
.\build\Release\bitcask_cli.exe .\mydb put user:1 alice --sync
.\build\Release\bitcask_cli.exe .\mydb get user:1
.\build\Release\bitcask_cli.exe .\mydb del user:1 --sync
.\build\Release\bitcask_cli.exe .\mydb compact

# 可选指定文件切分阈值（字节）与 --sync，进入 stdin/stdout 批处理模式
.\build\Release\bitcask_cli.exe .\mydb batch --max-file-size 4096 --sync
# batch 模式支持行命令：put <key> <value> / get <key> / del <key> / begin / commit / compact / quit
```

## 实测基准数据

测试环境：Windows，MSVC Release 构建（`build/Release/bitcask_cli.exe`）。

### 1. 批处理吞吐与 Compaction 空间回收（`scripts/bench_and_compact.py`）

| 指标项 | 实测结果 |
| :--- | :--- |
| 文件切分阈值（`--max-file-size`） | `4,096 bytes` |
| 写入负载 | `1,000 puts + 2,000 overwrites + 300 dels = 3,300 ops` |
| 写入耗时 / 吞吐（`--sync` 关闭） | `0.1314 s` / `25,119.6 ops/sec` |
| 压缩前文件数与总大小 | `59 files` / `237,300 bytes` |
| Compaction 耗时 | `0.0306 s` |
| 压缩后文件数与总大小 | `15 files` / `53,900 bytes` |
| 空间回收量与回收率 | `183,400 bytes`（`77.29%`） |
| 重启读取校验负载 | `700 live + 300 deleted = 1,000 ops` |
| 读取耗时 / 吞吐 | `0.0814 s` / `12,290.0 ops/sec` |

### 2. `--sync` 开关与组提交（Group Commit）吞吐对比（200 次 `put`，`scripts/bench_and_compact.py`）

| 写入模式 | 耗时（200 puts） | 吞吐 | 单次平均延迟 | 相对对比 |
| :--- | :--- | :--- | :--- | :--- |
| **`--sync OFF`（仅用户态 `fflush`）** | `0.0116 s` | **`17,267.0 ops/sec`** | `0.058 ms/op` | 基准（非 OS 同步） |
| **`--sync ON`（逐条 `put`，200 次 `_commit`）** | `0.0735 s` | **`2,720.6 ops/sec`** | `0.368 ms/op` | 较 `--sync OFF` 慢 `6.35x` |
| **`--sync ON`（组提交 `x20`，10 次 `begin...commit`）** | `0.0144 s` | **`13,877.1 ops/sec`** | `0.072 ms/op` | 较逐条 `--sync ON` 快 **`5.10x`** |

### 3. 有/无 Hint 冷启动耗时对比（`scripts/bench_recovery.py`）

数据集：`1,000` 条记录，每条 Value `4,096` 字节（压缩后 `.data` 共 `2` 个文件 `4,117,000 bytes`，配套 `.hint` 共 `1` 个文件 `28,000 bytes`）；测量方式为连续 `5` 次独立冷启动执行 `bitcask_cli <dir> get <key>`（Release 构建，包含 Windows 子进程拉起与运行时开销）。

| 启动模式 | 5 次实测耗时（ms） | 平均冷启动耗时 | 加速比 |
| :--- | :--- | :--- | :--- |
| **有 `.hint`（优先索引恢复）** | `11.12, 10.49, 9.95, 10.47, 10.84` | **`10.57 ms`** | **`1.59x`** |
| **无 `.hint`（回退全量扫描 `.data`）** | `17.08, 17.01, 17.14, 16.39, 16.34` | **`16.79 ms`** | `1.00x` |
