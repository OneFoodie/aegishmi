# 1000 台设备高频场景全链路引擎实现计划

- 计划日期：2026-12-18
- 对应设计：[2026-12-18-high-frequency-engine-design.md](../specs/2026-12-18-high-frequency-engine-design.md)
- 目标：1000 台设备 `connectAll` ≤5s 全部在线；连接后 60s 内 HMI 主 GUI 线程 CPU <5% 单核；摘要/报警批延迟 ≤500ms；UI 快照 ≤200ms；协议、端口、配置文件与现有功能兼容。
- 落地策略：新引擎 `src/engine/` 与旧 `DeviceManager/DeviceService` 并行，`AEGIS_ENGINE=legacy|v2` 切换，M5 验收后切默认 `v2`。

## 0. 约束与约定

- C++17 / Qt 6.8+ / MinGW 或 MSVC，沿用现有 `scripts/build.bat`、`ctest` 工作流。
- 共享 `src/protocol/` 编解码代码，不改变任何协议帧格式、端口分配与配置 schema。
- 新代码遵循现有中文注释风格；单文件职责单一，避免把引擎逻辑堆进 `main_window.cpp`。
- 每个阶段结束必须：`scripts/build.bat Release` 通过、`ctest` 全绿、脚本演示（`sim10_connect_test`）可用；不自动 commit，按用户指示提交。
- 性能测量口径统一使用 `aegis_fleet_bench`（无界面连接/吞吐）、HMI 进程主线程 CPU 采样脚本、以及现有 UI 冒烟测试。

## 1. M0 基线与压测工具

### 1.1 新增 `aegis_fleet_bench`

- 文件：
  - `tools/fleet_bench.cpp`
  - `scripts/bench_fleet.ps1`（可复现实验脚本，启动模拟器、运行 bench、采样 HMI 主线程 CPU）
- 功能：
  - 生成/读取 1000 台设备清单（默认 `127.0.0.1:10000-10999`，协议按 `fleet_layout.h` 分配，`autoConnect=true`）。
  - 支持 `--fleet <path>`、`--connect-timeout <ms>`、`--run-seconds <n>`、`--json-out <path>`。
  - 输出：连接完成耗时、在线链路数、总帧/字节速率、失败链路列表、进程 CPU/内存、每链路最小/最大/平均帧率。
  - 兼容 `DeviceManager`（legacy）与 `EngineFacade`（v2），通过 `AEGIS_ENGINE` 或 `--engine legacy|v2` 选择。
- CMake：在 `CMakeLists.txt` 增加 `aegis_fleet_bench` 可执行目标，链接 `aegis_core`。
- 校验：
  - `scripts\build.bat Release` 产出 `build-mingw\bin\aegis_fleet_bench.exe`。
  - 对现有 10 台配置运行可输出吞吐数据，基线存档待后续对比。

### 1.2 HMI 主线程 CPU/延迟采样脚本

- `scripts/bench_fleet.ps1`：
  - 启动 10/1000 台模拟器与 HMI（可选 `-SkipHmi`）。
  - 通过 `GetWindowThreadProcessId` 识别主 GUI 线程，采样 60s 内主线程 CPU 占比；同时采样进程总 CPU、内存与 UI 响应（发送 UIA 查询或定时器延迟由 bench 报告）。
  - 输出文本 + JSON 报告到 `docs/` 之外的临时目录，供阶段对比。
- 退出标准：脚本能无人值守跑完并输出上述指标。

## 2. M1 新 I/O 引擎与连接调度

### 2.1 引擎基础设施

- 新增文件：
  - `src/engine/core/time_wheel.h/.cpp`：分片内定时器轮（毫秒级 tick，支持一次性/周期任务、取消）。
  - `src/engine/core/link_runtime.h`：轻量链路运行状态（状态/统计/最近入站时间/重连次数），不包含 QObject 信号槽树。
  - `src/engine/transport/io_shard.h/.cpp`：I/O 分片线程，持有事件循环与若干链路对象，管理异步读写、解码缓冲与定时任务。**实现取舍**：每个活动链路保留异步句柄，但不再创建 8 种协议客户端 QObject 与多套 QTimer。
  - `src/engine/transport/io_engine.h/.cpp`：按 `N = clamp(CPU 核数/4, 2, 8)` 创建分片，按当前连接数最少分配链路；提供 `submitConnect(link)`、`closeLink`、`shutdown`。
  - `src/engine/protocol/protocol_handler.h`：协议处理器接口（连接建立、字节流解析、定时回调、构建心跳/命令/写操作、错误回调）。
  - `src/engine/protocol/handlers/`：`custom_handler`、`modbus_tcp_handler`、`scpi_handler`、`mqtt_handler`、`eip_handler`、`secs_handler`。
    - 复用 `src/protocol/*` 编解码与现有 `src/infra/*client.cpp` 状态机逻辑。
    - OPC UA / Modbus RTU 通过 `DedicatedExecutor` 适配现有 `OpcUaClient`/`ModbusRtuClient`，不进入普通分片。
- CMake：加入 `aegis_core` 源文件清单；保持旧代码可编译。

### 2.2 协议处理器迁移

- 按协议拆分任务，每个协议完成“连接→解码→数据块入队→命令/心跳→断开”闭环：
  1. Custom：帧解析、CRC、DATA 解码、Ping 心跳（5s）、ReadVersion/SetVout/流式控制与反馈兼容。
  2. Modbus TCP / RTU：轮询周期（20ms/50ms）、FC03/04/06、异常码与连续失败断开语义与旧实现一致。
  3. SCPI：单请求在途队列、轮询命令、`queryText`、超时语义。
  4. MQTT：MQTT 3.1.1 报文、订阅/发布/QoS1/PUBACK、keepalive、版本主题。
  5. EtherNet/IP：注册会话、Read Tag 周期、Write Tag、字符串读取。
  6. SECS/GEM：Select、S1F13、S1F3、S6F11/S5F1、S2F41、S7F3/S7F5、S10F3、linktest。
- 校验：每种协议用现有 Mock/Fake server 编解码对照测试（新增 `tests/tst_engine_handlers.cpp`），旧 `tst_custom/modbus/scpi/mqtt/eip/secs` 保持通过。

### 2.3 ConnectionScheduler

- 文件：`src/engine/transport/connection_scheduler.h/.cpp`
- 行为：
  - 每分片默认并发上限 64（`N × 64` 全局上限，可配置）；批量填满槽位，0~1ms 抖动，替代 `DeviceManager` 的 50~80ms 单条补位。
  - 2s 连接超时交给分片时间轮；成功/失败立即释放槽位。
  - 失败重连退避 1s→2s→4s，手动断开不重连；错误映射为 `LinkError` 文本。
- 校验：
  - 新增 `tests/tst_connection_scheduler.cpp`：1000 个本地监听端口并发连接全部成功且总耗时 <5s；超时/重连/取消用例。
  - `aegis_fleet_bench --engine v2 --fleet <1000配置>`：全部在线 ≤5s（无 UI 路径）。

### 2.4 EngineFacade 骨架

- 文件：`src/engine/facade/engine_facade.h/.cpp`
- 提供与上层兼容的最小接口：
  - 设备/链路加载与连接控制（`loadFleet`、`connectAll`、`disconnectDevice`、`ids`、`linkIds`、查询 `DeviceSpec/LinkSpec`）。
  - 命令/查询接口：`sendCommand`、`queryText`、`sampleWindow`、`runMotion`/`abortMotion`（后续完整接入）。
  - 信号：`deviceConnectionChanged`、`deviceLog`、`deviceSummaryReady`、`alarmRaised/alarmCleared`（先内部聚合后发）。
- 实现 `ITestDevice` 兼容适配，允许 `TestEngine` 后续无感切换。
- 校验：`aegis_fleet_bench` 可通过 `EngineFacade` 完成 1000 台连接与收发数据。

## 3. M2 TelemetryAggregator 与批量数据链路

### 3.1 聚合器

- 新增文件：
  - `src/engine/core/sample_queue.h`（有界 SPSC/MPSC 批量队列，溢出丢弃最旧并计数）
  - `src/engine/telemetry/telemetry_snapshot.h`（不可变 UI 快照结构：聚合计数、变化设备列表、增量报警、批量日志、统计）
  - `src/engine/telemetry/telemetry_aggregator.h/.cpp`
- 职责：
  - 20ms 批量消费各分片 SampleChunk：更新每链路 frames/bytes/stat、累加秒级摘要。
  - 每 200ms 发布一次 UI 快照；UI 邮箱只保留最新一份，合并中间快照。
  - 报警判定：抽出可复用的 `ChannelAlarmEvaluator`（状态机 + deadband + 20s 去重，按设备/通道/级别为键），Aggregator 使用缓存配置数组，旧 `AlarmMonitor` 可改为调用同一核心状态机保持行为一致。
  - 摘要/报警写库：通过 SummaryWriter 批量入队；报警按 200ms 批量 SQLite 事务写入（新增 `SystemRepository::saveAlarmsBatch` / `clearAlarmsBatch` 或复用事务接口）。
  - 波形订阅：`subscribeWaveform(deviceId)` / `unsubscribeWaveform`，仅订阅设备分配环形缓冲并交付 `ChunkView`；其他设备只算摘要。

### 3.2 与旧实现对照测试

- 新增 `tests/tst_telemetry_aggregator.cpp`：
  - 摘要 min/max/avg 与旧 `IngestWorker` 一致；
  - 报警回差、搁置、20s 去重、设备隔离与旧 `AlarmMonitor` 用例一致；
  - 队列溢出计数、快照合并（UI 未消费时只保留最新）、波形订阅只针对指定设备。
- 更新旧测试确保报警去重/清理用例继续通过。

## 4. M3 UI 数据层迁移与模式切换

### 4.1 设备列表模型化

- 新增 `src/ui/device_list_model.h/.cpp`（`QAbstractListModel`，按 deviceId 维护索引与显示角色：名称/在线/报警/提示）。
- `MainWindow` 监控页设备列表从 `QListWidget` 改为 `QListView + DeviceListModel`：
  - `refreshDeviceList` 一次设置模型数据，不创建 1000 个 item widget。
  - `updateDeviceItem` 改为 O(1) 索引查找并只发 `dataChanged(row)`；连接/报警批量更新合并到快照周期。
  - `onDeviceSelected` / 定位设备按模型行号选中。
- 校验：UI 冒烟更新为识别 `QListView`；1000 台模型初始化/更新性能测试。

### 4.2 快照驱动界面

- `MainWindow` 新增 `applyEngineSnapshot(const TelemetrySnapshot&)`：
  - 顶部状态条（在线/有数据/报警/工单/用户）只在数值变化时更新；
  - 设备列表只更新变化行；
  - 报警计数/报警页按 200ms 合并刷新，仅报警页可见时刷新表格；
  - 日志批量追加（沿用 120ms 合并）。
- 监控页：
  - `uiTimer_` 仅在监控页可见且存在订阅设备时拉取波形；隐藏页面停止 `ring()->consume` 与 `waveform_->update()`；
  - 切换设备调用引擎 `subscribeWaveform/unsubscribeWaveform`。
- 页面刷新：保留现有按页签切换刷新逻辑；移除 `onTick` 中全量 `refreshHeader` 对全部链路的每秒遍历，改用快照聚合值。

### 4.3 EngineFacade 接管与开关

- `AEGIS_ENGINE=legacy|v2`（可配合 CMake 宏默认 `legacy`）：
  - `MainWindow`/`DeviceManager` 使用统一门面接口；`v2` 时由 `EngineFacade` 驱动所有设备操作与快照。
  - `TestPage`、`Approve/Fai`、报警页、波形捕获/回调通过门面兼容接口工作。
  - 旧 `DeviceManager/DeviceService/IngestWorker` 路径保留，供 `legacy` 回退与对照测试。
- 校验：
  - `tst_ui_smoke`、现有协议测试、功能回归全绿；
  - `bench_fleet.ps1` 切 `v2` 跑 1000 台 + HMI：主线程 CPU <5%、连接耗时 ≤5s、UI 可操作。

## 5. M4 FleetServer 分片与模拟器优化

- 修改：
  - `simulator/fleet_server.h/.cpp`：按端口段/序号将设备分配到 `M = clamp(核数/4,2,4)` 个分片（每分片独立事件循环线程/监听组/10Hz 发送）；分片数通过 `--fleet-shards` 配置，默认可由 CPU 核数推导。
  - 发送缓冲预分配复用，避免每帧临时 vector/QByteArray 反复分配；保持身份串、端口、协议、流式控制与故障注入行为。
  - `simulator/main.cpp`：接受 `--fleet-shards`。
- 校验：
  - 现有 `tst_*`、`sim10_connect_test.ps1`、`start_demo10.ps1` 通过；
  - `start_fleet1000.ps1` + 1000 台 bench：连接 ≤5s、7000 帧/s 稳定、回环 CRC 错误/异常丢块 0；
  - 模拟器进程 CPU/内存满足目标。

## 6. M5 默认切换与验收清理

- 将 `AEGIS_ENGINE` 默认值切换为 `v2`；保留 `legacy` 回退一个发布周期。
- 完整验收流程：
  1. `scripts\build.bat Release` 通过。
  2. `ctest` 全部通过（21 个现有目标 + 新增引擎测试）。
  3. `scripts\bench_fleet.ps1 -Engine v2 -Devices 1000 -RunSeconds 60`：
     - connectAll ≤5.0s；
     - HMI 主 GUI 线程 CPU <5% 单核；
     - 摘要/报警延迟 ≤500ms、UI 快照 ≤200ms；
     - HMI 进程 ≤300MB、FleetServer ≤500MB；
     - 7000 帧/s 稳定，无异常丢块/CRC 错误。
  4. `scripts\sim10_connect_test.ps1`、`aegis_linkcheck.exe` 10 台 PASS；10 台 10kHz 波形回归不劣于当前基线。
  5. 更新相关文档与脚本说明；确认稳定后另行安排删除旧 `DeviceService/DeviceManager` 路径。

## 7. 风险检查点与回退

- 每个阶段结束记录基线与压测结果；若 M1/M2 出现兼容性偏差，先修复再进入下一阶段。
- 若 Qt 分片事件循环 CPU 超目标：优先调整分片数与每分片并发；仍超则把 `IoShard` 传输层替换为 IOCP，保持 `ProtocolHandler` 接口不变。
- 任何阶段发现问题可切 `AEGIS_ENGINE=legacy` 回退，不影响现有功能。
- 数据库批量写入若出现 WAL 压力：调整 Aggregator 写库周期/批次大小并复测。
