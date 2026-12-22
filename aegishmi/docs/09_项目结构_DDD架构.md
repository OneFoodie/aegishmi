# AegisHMI 项目结构文档（DDD 架构视角）

- 日期：2026-12-22
- 基线：当前工作区代码（`main` 分支 + 本地 IOCP/菜单调整）
- 目的：以 DDD（领域驱动设计）四层架构和限界上下文视角，说明 AegisHMI 现有目录、模块职责、依赖关系、核心领域模型及目标演进结构。

> 说明：当前工程是在既有分层结构上演进而来，`src/` 目录按技术类型组织（ui/service/infra/storage/...），尚未完全按 DDD 的“业务能力 + 四层”重构。本文先给出 **现有目录 → DDD 层/上下文** 的准确映射，再给出不破坏现有协议和测试的目标结构建议。

---

## 1. DDD 总体分层

DDD 推荐的核心分层与依赖方向：

```text
┌──────────────────────────────────────────────┐
│ 接口/表现层 Presentation                      │
│ UI 页面、ViewModel/Model、用户交互、DTO 展示    │
└───────────────────┬──────────────────────────┘
                    │ 调用应用服务/门面，不直接操作数据库和 socket
┌───────────────────▼──────────────────────────┐
│ 应用层 Application                            │
│ 用例编排、事务边界、端口调用、事件发布           │
│ 不包含 UI、不直接包含 SQL/网络协议细节           │
└───────────────────┬──────────────────────────┘
                    │ 使用领域模型和领域服务
┌───────────────────▼──────────────────────────┐
│ 领域层 Domain                                 │
│ 实体、值对象、聚合、领域服务、领域事件、仓储接口   │
│ 纯业务规则，尽量不依赖 QtWidgets/QSql/QTcpSocket │
└───────────────────▲──────────────────────────┘
                    │ 实现端口（依赖倒置）
┌───────────────────┴──────────────────────────┐
│ 基础设施层 Infrastructure                     │
│ IOCP/epoll、协议编解码、SQLite 仓储、MES、插件   │
└──────────────────────────────────────────────┘
```

关键规则：

1. **依赖倒置**：应用层/领域层定义端口（接口），基础设施层实现端口；组合根负责注入。
2. **领域层纯净**：领域对象不依赖界面、数据库驱动、具体 TCP/socket 实现。
3. **限界上下文隔离**：不同业务上下文通过应用服务或领域事件协作，避免共享可变业务对象。
4. **防腐层（ACL）**：外部协议（Modbus/OPC UA/SCPI/MQTT/EIP/SECS）、MES、插件通过适配器转换，不污染领域模型。

---

## 2. 现有工程目录总览

```text
aegishmi/
├─ src/
│  ├─ app/          # 程序入口、启动编排（组合根）
│  ├─ core/         # 配置模型、语言管理、环形缓冲、设备清单布局
│  ├─ control/      # 实时闭环运动控制（轨迹、PID、控制循环）
│  ├─ engine/       # v2 高频引擎
│  │  ├─ facade/    # EngineFacade 对外门面
│  │  ├─ core/      # 有界队列、链路运行状态、定时轮、命令应答中转
│  │  ├─ transport/ # IOCP 传输、分片引擎、连接调度
│  │  ├─ protocol/  # 协议处理器接口与各协议 handlers/
│  │  └─ telemetry/ # 遥测聚合、报警评估、快照 DTO
│  ├─ infra/        # 各协议客户端与传输适配（TCP/串口/SCPI/MQTT/EIP/SECS/OPC UA）
│  ├─ protocol/     # 协议帧/报文/CRC/编解码（帧、Modbus、MQTT、CIP、HSMS、SECS-II）
│  ├─ quality/      # SPC 统计过程控制计算（纯函数）
│  ├─ security/     # 登录鉴权、角色权限、审计
│  ├─ service/      # 应用与遗留服务
│  │  ├─ device/    # 设备清单、链路管理、legacy 采集与运行统计
│  │  ├─ alarm/     # 报警监控
│  │  ├─ mes/       # MES 上传、过站校验、BOM 校验
│  │  ├─ discovery/ # 设备发现
│  │  ├─ protocol/  # 协议驱动注册
│  │  └─ update/    # 版本更新检查
│  ├─ storage/      # SQLite 仓储、摘要异步写入、系统/测试数据持久化
│  ├─ test/         # 测试流程领域模型、流程加载/校验、TestEngine、测试设备端口
│  └─ ui/           # Qt Widgets 界面：主窗口、监控、报警、看板、历史、SPC 等
├─ simulator/       # 设备模拟器：FleetServer 分片、各协议 Mock Server
├─ tools/           # 压测/链路检查/OPC UA 探针等独立工具
├─ tests/           # 25 个 QtTest 测试目标
├─ scripts/         # 构建、启动演示、1000 台压测、安装部署脚本
├─ configs/         # station.json、devices、flows
├─ translations/    # 国际化翻译
├─ docs/            # 需求/概要/详细设计/测试/协议/本结构文档
├─ docker/          # 容器化构建环境
├─ third_party/     # open62541、libmodbus 等第三方依赖
└─ CMakeLists.txt   # 统一构建：aegis_core、aegis_hmi、aegis_sim、测试与工具
```

### 2.1 构建产物与模块边界

| CMake 目标 | 类型 | 说明 |
|---|---|---|
| `aegis_core` | 静态库 | 承载 src 下全部业务、引擎、协议、存储、UI 代码 |
| `aegis_hmi` | 可执行程序 | 工业上位机主程序，链接 `aegis_core` + Qt Widgets |
| `aegis_sim` | 可执行程序 | 设备模拟器，链接 `aegis_core` |
| `aegis_fleet_bench` / `aegis_bench` / `aegis_linkcheck` / `aegis_opcua_probe` | 可执行工具 | 压测、排查、协议探针 |
| `tst_*` | 测试目标 | 25 个单元/集成/UI 冒烟测试，通过 `ctest` 执行 |

当前 `aegis_core` 是一个“大静态库”，内部尚未按 DDD 拆成独立库；目标结构可逐步拆为 `aegis_domain`、`aegis_application`、`aegis_infrastructure`，或至少在命名空间/目录上强制边界。

---

## 3. 现有目录的 DDD 归类

### 3.1 接口/表现层（Presentation）

| 路径/模块 | 职责 | 当前问题/说明 |
|---|---|---|
| [src/app/main.cpp](../src/app/main.cpp) | 进程启动、日志、数据库、管理器、主窗口装配 | 组合根；理想情况下基础设施实现应在此注入 |
| [src/ui/main_window.cpp](../src/ui/main_window.cpp) | 主窗口、导航栏、页面装配、状态顶栏、页面切换 | 直接持有 `DeviceManager`、仓储、鉴权等服务；含部分编排逻辑 |
| [src/ui/device_list_model.cpp](../src/ui/device_list_model.cpp) | `QAbstractListModel` + `QListView` 虚拟设备列表 | 表现层模型；由引擎快照驱动，避免 1000 个 item widget |
| [src/ui/dashboard_page.cpp](../src/ui/dashboard_page.cpp) | 生产看板、工单、产量良率、MES 状态 | 直接调用仓储/服务刷新 |
| [src/ui/main_window.cpp](../src/ui/main_window.cpp) 中的监控页逻辑 | 连接控制、波形、日志、诊断 | 同时承担部分应用层编排，后续可抽 `MonitorViewModel` |
| [src/ui/alarm_page.cpp](../src/ui/alarm_page.cpp) | 报警列表、确认、搁置、定位设备 | 由报警应用服务/监测器驱动 |
| [src/ui/history_page.cpp](../src/ui/history_page.cpp)、[src/ui/trend_page.cpp](../src/ui/trend_page.cpp)、[src/ui/spc_page.cpp](../src/ui/spc_page.cpp) | 历史查询、趋势、SPC 展示 | 查询型页面，依赖仓储读模型 |
| [src/ui/test_page.cpp](../src/ui/test_page.cpp) | 自动测试执行、方案加载、单步调试 | 调用 `TestEngine` 与 `ITestDevice` 适配 |
| [src/ui/probe_page.cpp](../src/ui/probe_page.cpp) | 探针台/半导体检测页面（当前导航入口已隐藏） | 页面代码保留，后续可按需恢复 |
| [src/ui/pdf_report.cpp](../src/ui/pdf_report.cpp)、[src/ui/label_report.cpp](../src/ui/label_report.cpp) | 报告/标签导出 | 表现层输出适配，可视为基础设施导出适配器 |
| 其他 `*_dialog.*`、`theme.*`、`waveform_view.*`、`trend_view.*` | 对话框、主题、波形/趋势自绘控件 | 纯 UI 组件，不承载领域规则 |

### 3.2 应用层（Application）

| 路径/模块 | 职责 | DDD 说明 |
|---|---|---|
| [src/service/device/device_manager.cpp](../src/service/device/device_manager.cpp) | 加载设备清单、创建链路、连接/断开控制、v2 门面接入 | 设备接入用例编排；当前同时兼容 legacy/v2 |
| [src/service/device/device_service.cpp](../src/service/device/device_service.cpp) | 单设备/单链路连接、命令、采样、摘要、报警、转发 | 当前是 legacy 设备应用服务 + 协议适配混合体 |
| [src/service/discovery/discovery_service.cpp](../src/service/discovery/discovery_service.cpp) | 设备发现扫描 | 设备入网用例 |
| [src/service/alarm/alarm_monitor.cpp](../src/service/alarm/alarm_monitor.cpp) | 阈值报警判定、回差/搁置/20s 去重、报警记录 | 含领域规则，领域服务候选 |
| [src/service/device/ingest_worker.cpp](../src/service/device/ingest_worker.cpp) | 采样数据消费、秒级摘要统计 | 遥测应用服务；v2 对应 `TelemetryAggregator` |
| [src/service/device/io_thread_pool.cpp](../src/service/device/io_thread_pool.cpp) | legacy 通信线程池 | 基础设施调度；v2 由 `IoEngine/IoShard` 替代 |
| [src/service/mes/mes_uploader.cpp](../src/service/mes/mes_uploader.cpp)、[src/service/mes/mes_station_checker.cpp](../src/service/mes/mes_station_checker.cpp)、[src/service/mes/bom_verifier.cpp](../src/service/mes/bom_verifier.cpp) | MES 上传、工位校验、BOM/料号校验 | 应用服务 + 防腐层；对外接口在基础设施适配 |
| [src/service/update/update_checker.cpp](../src/service/update/update_checker.cpp) | 版本检查 | 平台运维用例 |
| [src/service/protocol/protocol_registry.cpp](../src/service/protocol/protocol_registry.cpp) | 协议驱动注册/发现 | 端口注册表；驱动实现是基础设施适配器 |
| [src/test/test_engine.cpp](../src/test/test_engine.cpp) | 测试流程执行、重试、条件、子流程、进度信号 | 测试执行应用服务；依赖 `ITestDevice` 端口 |
| [src/control/motion_controller.cpp](../src/control/motion_controller.cpp) | 实时运动控制门面、控制线程、轨迹/PID 执行 | 运动控制应用服务 + 基础设施控制循环 |
| [src/security/auth_service.cpp](../src/security/auth_service.cpp) | 登录、权限判定、双人复核、审计写入 | 身份与访问控制应用服务；仓储通过构造注入 |
| [src/engine/facade/engine_facade.cpp](../src/engine/facade/engine_facade.cpp) | v2 引擎统一对外门面：链路注册、连接、命令、采样、波形、快照 | 应用层入站端口/门面，屏蔽底层引擎细节 |
| [src/engine/telemetry/telemetry_aggregator.cpp](../src/engine/telemetry/telemetry_aggregator.cpp) | 批量消费采样、摘要、报警判定、快照发布 | 遥测应用服务 |
| [src/engine/transport/connection_scheduler.cpp](../src/engine/transport/connection_scheduler.cpp) | 批量并发连接、超时、重连退避 | 连接用例调度；可归应用服务/基础设施协调器 |
| [src/engine/telemetry/channel_alarm_evaluator.cpp](../src/engine/telemetry/channel_alarm_evaluator.cpp) | 通道报警状态机、deadband、去重 | 领域服务候选，建议下沉到 domain/alarm |

### 3.3 领域层与共享内核（Domain / Shared Kernel）

| 路径/模块 | 领域概念 | 说明 |
|---|---|---|
| [src/core/device_config.h](../src/core/device_config.h) / `.cpp` | 设备通道配置、采样率、报警阈值等值对象 | 建议归为 `domain/device` 的配置值对象 |
| [src/core/station_config.h](../src/core/station_config.h) / `.cpp` | 工位、线体、SN 规则、MES 配置 | 工位/配置上下文 |
| [src/core/fleet_layout.h](../src/core/fleet_layout.h) | 1000 台设备 fleet 布局规则 | 设备清单领域规则/共享约定 |
| [src/test/flow_types.h](../src/test/flow_types.h) | `TestFlow`、`TestStep`、`ExpectSpec`、`StepAction`、`Metric` | 测试流程领域模型，已有“领域模型”注释 |
| [src/test/flow_validator.cpp](../src/test/flow_validator.cpp) | 流程合法性校验 | 领域服务/校验器 |
| [src/test/test_result.h](../src/test/test_result.h) | `StepResult`、`RunResult`、判定结果 | 测试执行结果值对象 |
| [src/test/device_command.h](../src/test/device_command.h) | 设备命令模型 | 测试与设备上下文的共享语言 |
| [src/test/test_device.h](../src/test/test_device.h) | `ITestDevice`、`ITestClock`、`MotionSpec`、`MotionOutcome` | 领域端口定义（依赖倒置的关键） |
| [src/control/motion_types.h](../src/control/motion_types.h)、`pid.h`、`trajectory.*` | 运动请求、轨迹、PID 参数与算法 | 运动控制领域模型/领域服务 |
| [src/quality/spc.cpp](../src/quality/spc.cpp) / `.h` | SPC、Cp/Cpk、I-MR 控制图、判异规则 | 纯函数领域服务，当前已较纯净 |
| [src/security/auth_service.h](../src/security/auth_service.h) 中的 `Role`、`Permission`、`UserInfo` | 角色/权限/用户值对象 | 建议从应用服务文件中拆出领域模型 |
| [src/protocol/*](../src/protocol/) | CRC、帧编解码、Modbus/MQTT/CIP/HSMS/SECS-II 报文模型 | 跨上下文共享的协议共享内核；也可视为技术基础设施的领域语言 |
| [src/core/chunk_ring_buffer.h](../src/core/chunk_ring_buffer.h)、[src/core/spsc_ring_buffer.h](../src/core/spsc_ring_buffer.h) | 环形缓冲、SPSC 队列 | 并发基础设施/共享内核，非业务实体 |
| [src/engine/telemetry/telemetry_snapshot.h](../src/engine/telemetry/telemetry_snapshot.h) | UI 快照 DTO | 读模型/DTO，由聚合器生成、UI 消费 |

> 说明：`protocol/` 中的报文结构是协议领域概念，但编解码实现属于技术细节；在目标结构中建议保留纯报文/契约类型（如 `probe_contract.h`、`frame.h`）在共享内核，把具体编解码和 socket 传输放到基础设施层。

### 3.4 基础设施层（Infrastructure）

| 路径/模块 | 职责 | 适配的外部系统 |
|---|---|---|
| [src/infra/tcp_transport.cpp](../src/infra/tcp_transport.cpp)、`scpi_transport.cpp`、`serial_transport.cpp` | TCP/串口/SCPI 传输 | 操作系统网络/串口 |
| `modbus_tcp_client.*`、`modbus_rtu_client.*` | Modbus 主站客户端 | libmodbus / Modbus 设备 |
| `opcua_client.*` | OPC UA 客户端 | open62541 / OPC UA 服务器 |
| `scpi_client.*` | SCPI 仪器控制 | SCPI 仪器 |
| `mqtt_client.*`、`eip_client.*`、`secs_client.*` | MQTT、EtherNet/IP、SECS/GEM 客户端 | 对应协议设备 |
| [src/engine/transport/iocp_transport.cpp](../src/engine/transport/iocp_transport.cpp) | Windows 原生 IOCP 传输（`ConnectEx`/`WSARecv`/`WSASend`/`CancelIoEx`） | Windows Winsock |
| [src/engine/transport/io_shard.cpp](../src/engine/transport/io_shard.cpp)、[src/engine/transport/io_engine.cpp](../src/engine/transport/io_engine.cpp) | IOCP 分片线程、链路状态机、收发缓冲、定时 tick | 高频网络 I/O |
| [src/engine/protocol/protocol_handler.cpp](../src/engine/protocol/protocol_handler.cpp) 及协议处理器 | 流式协议状态机（Custom/Modbus TCP/SCPI/MQTT/EIP） | 协议适配；不依赖 QTcpSocket |
| [src/storage/test_repository.cpp](../src/storage/test_repository.cpp) | 测试结果、历史、摘要、查询 | SQLite |
| [src/storage/system_repository.cpp](../src/storage/system_repository.cpp) | 用户、报警、审计、系统配置持久化 | SQLite |
| [src/storage/summary_writer.cpp](../src/storage/summary_writer.cpp) | 摘要异步批量写库 | SQLite 写线程 |
| [src/test/plugin_runner.cpp](../src/test/plugin_runner.cpp)、[src/test/flow_loader.cpp](../src/test/flow_loader.cpp) / `flow_writer.cpp` | 外部插件进程调用、测试流程 JSON 文件读写 | 文件系统/外部进程 |
| [src/control/motion_controller.cpp](../src/control/motion_controller.cpp) 内部控制循环 | 1ms 控制拍、socket 通知、闭环输出 | 运动控制设备 |
| [src/ui/pdf_report.cpp](../src/ui/pdf_report.cpp)、[src/ui/label_report.cpp](../src/ui/label_report.cpp) | PDF/标签导出 | 文件系统/打印模板 |
| [simulator/](../simulator/) | 设备模拟器与各协议 Mock Server | 外部被接入对象的仿真环境 |

### 3.5 支撑项目（非 HMI 核心域）

| 路径 | 说明 |
|---|---|
| [simulator/fleet_server.cpp](../simulator/fleet_server.cpp) | 1000 台 Fleet 模拟器，多分片监听、10Hz 发送、协议兼容 |
| [simulator/servers/](../simulator/servers/) | Modbus/OPC UA/SCPI/MQTT/EIP/SECS 等模拟服务 |
| [tools/fleet_bench.cpp](../tools/fleet_bench.cpp) | 1000 台连接/吞吐/CPU/内存压测工具 |
| [tools/linkcheck.cpp](../tools/linkcheck.cpp)、[tools/bench.cpp](../tools/bench.cpp)、[tools/opcua_probe.cpp](../tools/opcua_probe.cpp) | 链路检查与协议压测工具 |
| [tests/](../tests/) | 25 个 QtTest 测试目标，覆盖领域/引擎/协议/UI 冒烟 |
| [scripts/](../scripts/) | 构建、演示、压测、部署脚本与安装包配置 |
| [configs/](../configs/) | `station.json`、设备清单 `devices/`、测试流程 `flows/` |
| [translations/](../translations/) | 国际化翻译文件 |
| [third_party/](../third_party/) | open62541、libmodbus 等第三方源码/库 |
| [docker/](../docker/) | 容器化构建环境 |

---

## 4. 限界上下文划分

按业务能力可将系统划分为 8 个限界上下文：

| 限界上下文 | 核心职责 | 主要现有模块 | 对外关系 |
|---|---|---|---|
| **设备接入与遥测（Device Acquisition）** | 设备清单、链路、协议连接、采样、摘要、波形订阅 | `core/device_config`、`service/device/device_manager`、`service/device/device_service`、`engine/*`、`infra/*`、`protocol/*` | 向测试、报警、UI 提供设备状态和遥测数据 |
| **测试流程执行（Test Execution）** | 测试方案加载/校验、步骤执行、重试、子流程、脚本/插件步骤、结果汇总 | `test/flow_*`、`test/test_engine`、`test/test_result`、`ui/test_page` | 通过 `ITestDevice` 端口调用设备上下文；产出测试结果给历史/质量上下文 |
| **运动控制（Motion Control）** | 轨迹规划、PID 闭环、1ms 控制拍、到位/超时/看门狗 | `control/*`、`test` 中的 motion 步骤 | 被测试执行上下文通过 `ITestDevice`/运动步骤调用 |
| **报警管理（Alarm Management）** | 阈值判定、回差/搁置、20s 去重、报警记录、确认/恢复 | `service/alarm/alarm_monitor`、`engine/telemetry/channel_alarm_evaluator`、`storage/system_repository`、`ui/alarm_page` | 消费遥测；向 UI/审计/日志发布报警事件 |
| **生产与 MES 集成（Production & Integration）** | 工单、产量/良率、SN/料号/BOM 校验、MES 上传 | `ui/dashboard_page`、`service/mes/mes_*`、`service/mes/bom_verifier`、`storage/test_repository` | 通过 ACL 调用外部 MES；读取测试结果 |
| **质量分析（Quality / SPC）** | Cp/Cpk、I-MR 控制图、判异规则 | `quality/spc.*`、`ui/spc_page`、`ui/trend_page` | 消费历史测试结果，纯计算 |
| **安全与审计（Identity & Audit）** | 登录、角色权限、双人复核、操作审计 | `security/auth_service`、`storage/system_repository`、`ui/login_dialog`、`ui/user_page`、`ui/audit_page` | 为所有上下文提供权限点和审计端口 |
| **平台运维（Platform / Operations）** | 设备发现、插件管理、版本更新、配置、语言 | `service/discovery/discovery_service`、`service/update/update_checker`、`service/protocol/protocol_registry`、`test/plugin_runner`、`core/station_config`、`core/language_manager` | 横向支撑，不直接承载产线业务规则 |

### 4.1 上下文映射关系

```text
Test Execution ──(ITestDevice 端口)──► Device Acquisition ◄──(协议适配器)── Modbus/OPC UA/SCPI/MQTT/EIP/SECS
      │                                      │
      │ 测试结果                              │ 遥测样本/摘要
      ▼                                      ▼
Quality / SPC ◄── 历史结果 ── Reporting/Alarm ──► Presentation(UI)
      ▲
Production & MES ──(ACL)──► 外部 MES 系统
Identity & Audit ◄── 所有上下文的权限校验/审计调用
```

- **共享内核（Shared Kernel）**：`core/device_config`、`protocol` 契约类型、`test/device_command.h`、`test/test_device.h` 中的纯数据结构。
- **防腐层（ACL）**：
  - `infra/*` 协议客户端：把各协议原始字节转换为领域事件/采样值；
  - `service/mes/mes_uploader`、`service/mes/mes_station_checker`：隔离外部 MES HTTP/JSON 协议；
  - `test/plugin_runner`：隔离外部插件进程协议。
- **发布语言**：`DeviceSpec`/`LinkSpec`/`Summary`/`TestResult`/`AlarmRecord` 等结构是上下文之间的数据契约，应保持向后兼容。

---

## 5. 核心领域模型建议

### 5.1 设备与遥测上下文

| DDD 元素 | 候选对象 | 现有对应 |
|---|---|---|
| 聚合根 | `Device` | 设备信息 + 多条 `Link` + 通道配置（`DeviceSpec`、`DeviceConfig`） |
| 实体 | `Link` / `LinkConnection` | `LinkSpec`、`LinkRuntime`、`DeviceService` 中的链路状态 |
| 值对象 | `DeviceId`、`LinkId`、`ProtocolType`、`SamplingRate`、`ChannelConfig`、`AlarmThreshold` | `core/device_config.h`、`fleet_layout.h` |
| 领域服务 | `ChannelAlarmEvaluator`（回差、搁置、去重） | [channel_alarm_evaluator.h](../src/engine/telemetry/channel_alarm_evaluator.h)、[alarm_monitor.cpp](../src/service/alarm/alarm_monitor.cpp) |
| 领域服务 | `SummaryCalculator`（秒级 min/max/avg） | `IngestWorker` / `TelemetryAggregator` 内计算逻辑 |
| 领域事件 | `DeviceConnected` / `DeviceDisconnected` / `SummaryReady` / `AlarmRaised` / `AlarmCleared` | `DeviceManager`/`EngineFacade` 信号，未来可改为事件总线/领域事件 |
| 仓储接口 | `DeviceRepository`、`SummaryRepository` | 目前由 `DeviceManager` 文件加载 + `SummaryWriter`/`TestRepository` 承担 |
| 端口 | `DeviceConnectionPort`、`TelemetrySinkPort` | `EngineFacade`、`DeviceService` 方法 |

### 5.2 测试执行上下文

| DDD 元素 | 候选对象 | 现有对应 |
|---|---|---|
| 聚合根 | `TestFlow` | [flow_types.h](../src/test/flow_types.h) 的 `TestFlow` |
| 实体 | `TestStep` | 同上 |
| 值对象 | `ExpectSpec`、`Metric`、`StepAction`、`RunContext`、`RunMeta` | `flow_types.h`、`storage/test_repository.h` |
| 聚合/结果 | `TestRun` / `RunResult` | [test_result.h](../src/test/test_result.h) + `TestRepository` 保存的运行记录 |
| 领域服务 | `FlowValidator`、`TestEngine`（或应用服务）、`ConditionEvaluator` | `flow_validator.*`、`test_engine.*` |
| 端口 | `ITestDevice`、`ITestClock`、`FlowRepository` | [test_device.h](../src/test/test_device.h)；流程文件通过 `FlowLoader` 读写 |
| 领域事件 | `TestRunStarted`、`StepFinished`、`TestRunFinished`、`TestRunFailed` | `TestEngine` 的 Qt 信号，后续可包装为领域事件 |

### 5.3 其他上下文

| 上下文 | 聚合/实体/值对象 | 领域服务 | 现有落点 |
|---|---|---|---|
| 运动控制 | `MotionRequest`、`MotionSnapshot`、`Trajectory`、`PidConfig` | `TrajectoryPlanner`、`PidController`、`MotionController` | `control/*` |
| 报警管理 | `AlarmRecord`、`AlarmState`、`AlarmDedupKey` | `AlarmEvaluator`、`AlarmBatchProcessor` | `service/alarm/alarm_monitor.*`、`storage/system_repository.*` |
| 质量分析 | `SpcSample`、`ControlChart`、`SpcResult` | `SpcCalculator` | `quality/spc.*` |
| 安全审计 | `User`、`Role`、`Permission`、`AuditEntry` | `AuthService`、`PermissionPolicy` | `security/auth_service.*`、`storage/system_repository.*` |
| 生产/MES | `WorkOrder`、`RunMeta`、`MesUploadTask` | `MesUploader`、`BomVerifier`、`StationChecker` | `service/mes/mes_*`、`service/mes/bom_verifier.*` |
| 平台运维 | `StationConfig`、`PluginManifest`、`UpdateInfo` | `DiscoveryService`、`PluginRunner`、`UpdateChecker` | `core/station_config.*`、`service/discovery/discovery_service.*`、`service/update/update_checker.*`、`test/plugin_runner.*` |

---

## 6. 端口与适配器（Hexagonal / Ports & Adapters）映射

| 端口/用例接口 | 当前实现 | 目标适配器/说明 |
|---|---|---|
| `ITestDevice`（测试执行 → 设备） | `service::DeviceService` 实现并通过 `DeviceManager` 适配；`EngineFacade` 提供 v2 底层 | 由应用层提供 `DeviceTestAdapter`，屏蔽 legacy/v2 差异 |
| `IProtocolDriver` / `ProtocolRegistry` | `service/protocol/protocol_registry.*`、`service/protocol/protocol_driver.h`、`infra/*_client.*` | 协议驱动作为基础设施适配器；领域层只依赖协议结果 DTO |
| 网络传输端口 | `infra/tcp_transport.*`、`scpi_transport.*`、`serial_transport.*`；v2 `engine/transport/iocp_transport.*` | 封装为 `ITransport`（IOCP/epoll/serial），协议处理器不感知底层 socket |
| 遥测输入端口 | `engine/core/sample_queue.*`、`engine/telemetry/telemetry_aggregator.*` | 分片生产者 → 聚合器消费者；有界队列背压 |
| 持久化仓储 | `storage/test_repository.*`、`system_repository.*`、`summary_writer.*` | 通过接口 `TestResultRepository` / `AlarmRepository` / `SummaryRepository` 注入应用层 |
| MES 集成端口 | `service/mes/mes_uploader.*`、`service/mes/mes_station_checker.*` | HTTP/JSON ACL，失败重试、状态机 |
| 插件执行端口 | `test/plugin_runner.*` | 独立进程 + JSON stdio 适配器 |
| 设备发现端口 | `service/discovery/discovery_service.*` | 扫描网络/串口并转换为 `DiscoveryResult` |
| 报告导出端口 | `ui/pdf_report.*`、`label_report.*` | 可下沉到 infrastructure/report，UI 只调用导出用例 |

---

## 7. 当前依赖现状与治理规则

### 7.1 现状中需要关注的点

1. **UI 直接依赖具体服务/仓储**：`MainWindow` 直接访问 `DeviceManager`、`TestRepository`、`SystemRepository`、`AuthService` 等；表现层承担了部分应用层编排。
2. **`service/` 同时包含应用服务和遗留基础设施**：`DeviceService` 同时处理连接、协议轮询、统计、报警、信号转发，职责偏重。
3. **`engine/` 跨层**：`EngineFacade`/`TelemetryAggregator` 属应用层，`IocpTransport`/`IoShard`/`ProtocolHandler` 属基础设施，`ChannelAlarmEvaluator` 含领域规则；目前已按 `facade/core/transport/protocol/telemetry` 功能拆分子目录，但同一子目录内仍可能混合不同 DDD 层。
4. **Qt 类型渗透领域**：领域结构普遍直接使用 `QString`/`QJsonObject`/`QObject`；在工具型工程中可接受，但需保证领域层不依赖 `QtWidgets`/`QtSql`/`QTcpSocket`。
5. **`aegis_core` 单库**：编译期无法自动阻止跨层依赖，需要靠目录规范、代码评审和后续模块拆分约束。

### 7.2 建议的依赖规则（可在 review / CI 中检查）

```text
允许：
  ui        → application (facade/service), domain DTO
  application → domain, ports (抽象接口)
  infrastructure → domain, application ports
  app       → 所有层（组合根装配）

禁止：
  domain        → ui / infra / storage / QtWidgets / QtSql / QTcpSocket
  application   → ui / QWidget / 具体 SQL / 具体网络协议客户端
  infrastructure → ui（基础设施不反向依赖界面）
  任意层        → 直接跨线程操作 UI 对象（必须通过 Signal/Slot 或快照模型）
```

> 当前 `aegis_core` 内已有 `EngineFacade` 与 `DeviceManager` 的兼容层；迁移期间允许 `legacy` 路径存在，但新功能应优先从应用端口进入，避免继续扩大 `DeviceService` 的职责。

---

## 8. 目标 DDD 目录结构建议

以下为**目标结构建议**，不代表当前已全部存在；迁移时优先按模块逐步搬迁，不改变协议、配置 schema 和对外行为。

```text
src/
├─ app/
│  └─ main.cpp                       # 组合根：读取配置、构建仓储/引擎/服务、注入 UI
├─ presentation/
│  └─ ui/
│     ├─ main_window.*               # 主窗口壳与导航
│     ├─ monitor/                    # 监控页、设备列表 Model
│     ├─ test/                       # 测试页、流程编辑器
│     ├─ alarm/                      # 报警页
│     ├─ production/                 # 看板、工单
│     ├─ quality/                    # SPC、趋势
│     ├─ reports/                    # 历史、PDF/标签导出入口
│     └─ shell/                      # 通用控件、主题、对话框
├─ application/
│  ├─ device/
│  │  ├─ DeviceApplicationService.*  # 连接/断开/查询/采样用例
│  │  ├─ TelemetryQueryService.*     # 波形、摘要查询
│  │  └─ DeviceSnapshotAssembler.*   # 快照 DTO 生成
│  ├─ test/
│  │  └─ TestExecutionService.*      # TestEngine 应用编排
│  ├─ alarm/
│  │  └─ AlarmApplicationService.*   # 确认/搁置/批量写库协调
│  ├─ production/
│  │  └─ WorkOrderService.* / MesUploadService.*
│  ├─ quality/
│  │  └─ SpcQueryService.*
│  ├─ identity/
│  │  └─ AuthApplicationService.*
│  └─ port/                          # 应用层出站端口（Repository/Clock/Notifier 等）
├─ domain/
│  ├─ device/
│  │  ├─ Device.* / Link.* / LinkSpec.*
│  │  ├─ ChannelConfig.* / AlarmThreshold.*
│  │  └─ DeviceRepository.h          # 领域仓储接口
│  ├─ telemetry/
│  │  ├─ Summary.* / SampleWindow.*
│  │  └─ TelemetrySink.h
│  ├─ alarm/
│  │  ├─ Alarm.* / AlarmRecord.*
│  │  └─ ChannelAlarmEvaluator.*     # 领域服务
│  ├─ testing/
│  │  ├─ TestFlow.* / TestStep.* / ExpectSpec.*
│  │  ├─ RunResult.* / StepResult.*
│  │  ├─ FlowValidator.*
│  │  └─ ITestDevice.h / ITestClock.h # 领域端口
│  ├─ motion/
│  │  ├─ MotionRequest.* / MotionSnapshot.*
│  │  └─ Trajectory.* / PidController.*
│  ├─ production/
│  │  ├─ WorkOrder.* / RunMeta.* / Shift.*
│  ├─ quality/
│  │  └─ Spc.*
│  ├─ identity/
│  │  └─ User.* / Role.* / Permission.* / AuditEntry.*
│  └─ shared/
│     ├─ Result.h / DomainEvent.h / Clock.h / Ids.h
├─ infrastructure/
│  ├─ io/
│  │  ├─ iocp/                       # Windows IOCP 传输
│  │  ├─ epoll/                      # Linux epoll/io_uring 传输（后续）
│  │  └─ protocol/                   # 流式协议处理器（Custom/Modbus/SCPI/MQTT/EIP）
│  ├─ protocol/
│  │  ├─ codecs/                     # 帧、CRC、Modbus、MQTT、CIP、HSMS、SECS-II
│  │  └─ clients/                    # OPC UA/Modbus RTU/SCPI 等客户端适配
│  ├─ persistence/
│  │  ├─ sqlite/TestRepository.*
│  │  ├─ sqlite/SystemRepository.*
│  │  └─ SummaryWriter.*
│  ├─ integration/
│  │  ├─ mes/                        # MES 上传与工位校验
│  │  ├─ plugin/                     # 插件进程适配
│  │  └─ update/                     # 版本检查
│  ├─ config/                        # JSON 配置、fleet 清单加载
│  └─ discovery/                     # 网络/串口发现
├─ legacy/                           # 逐步淘汰的兼容实现（AEGIS_ENGINE=legacy 等）
└─ shared/                           # 环形缓冲、通用工具（或独立 base 库）
```

目标命名空间建议与目录一致，例如：

```cpp
namespace aegis::domain::device;
namespace aegis::domain::testing;
namespace aegis::application::device;
namespace aegis::infrastructure::io::iocp;
namespace aegis::presentation::ui;
```

---

## 9. 线程模型与 DDD 层对应

| 线程 | 归属层 | 主要职责 | 禁止事项 |
|---|---|---|---|
| UI 主线程 | Presentation | Qt 事件循环、界面渲染、快照应用 | 不直接做网络 I/O、SQLite 写入、长时间阻塞 |
| IOCP 分片线程（`IoShard`） | Infrastructure | socket 建连/收发、协议解析、超时/重连 tick | 不直接更新 QWidget、不直接写 SQLite |
| `TelemetryAggregator` 线程 | Application | 批量消费采样、摘要/报警判定、快照合并 | 不直接操作 UI 对象 |
| `SummaryWriter` 写线程 | Infrastructure | 摘要批量事务写库 | 不阻塞采集路径 |
| 运动控制 `MotionLoop` 线程 | Application/Infrastructure | 1ms 控制拍、轨迹/PID、看门狗 | 不执行 UI 更新/持久化 |
| 测试执行线程（后续/工作线程） | Application | 执行 `TestEngine` 流程、步骤重试 | 不跨线程直接操作设备 socket |
| MES 上传线程 | Infrastructure | HTTP 请求、重试、状态更新 | 不阻塞 UI 主线程 |

数据流对应的 DDD 协作：

```text
协议设备
  → Infrastructure: IoShard/IOCP 收包 + ProtocolHandler 解码
  → Application: SampleQueue 批量入队 → TelemetryAggregator 统计/摘要/报警
  → Domain: ChannelAlarmEvaluator 判定报警
  → Infrastructure: SummaryWriter / SystemRepository 批量落库
  → Presentation: 200ms TelemetrySnapshot → DeviceListModel / 状态条 / 报警页
```

---

## 10. 测试与分层对应

| 测试目标 | 覆盖层次 | 对应模块/领域 |
|---|---|---|
| `tst_core`、`tst_i18n` | 领域/共享内核 | `core/*`、语言管理 |
| `tst_flow`、`tst_engine`、`tst_motion` | 领域/应用 | 测试流程、TestEngine、运动控制 |
| `tst_device_model`、`tst_telemetry_aggregator`、`tst_connection_scheduler`、`tst_engine_handlers` | 应用/基础设施 | 设备列表模型、遥测聚合、连接调度、协议处理器 |
| `tst_deviceservice`、`tst_discovery`、`tst_mes`、`tst_plugin`、`tst_update` | 应用/集成 | 设备服务、发现、MES、插件、更新 |
| `tst_modbus`、`tst_modbus_driver`、`tst_opcua`、`tst_scpi`、`tst_mqtt`、`tst_eip`、`tst_protocol_registry` | 基础设施/协议适配 | 各协议客户端与注册表 |
| `tst_repository`、`tst_flow`、`tst_report`、`tst_spc` | 持久化/领域计算/输出 | SQLite 仓储、SPC、报告 |
| `tst_ui_smoke` | 表现层冒烟 | 主窗口、导航、隐藏页签、页面交互 |

建议新增测试时遵循：

- 领域规则（报警回差/去重、SPC、流程校验）优先写纯单元测试，不依赖数据库/网络；
- 应用用例通过 mock/fake 端口（如 `ITestDevice`、内存仓储）测试；
- 基础设施协议适配用现有模拟服务器和 `tests/tst_*` 对照；
- 性能/1000 台场景继续使用 `aegis_fleet_bench` 和 `scripts/bench_fleet.ps1`。

---

## 11. 渐进式演进路线

### 阶段 A：边界显式化（低成本）

1. 在 `CMakeLists.txt` 或文档中固定目录与命名空间约定；
2. 给 `domain` 相关头文件加约束：禁止包含 `ui/`、`storage/`、`infra/`、`QtWidgets`、`QtSql`、`QTcpSocket`；
3. 将 `engine/telemetry/telemetry_snapshot.h`、`test/flow_types.h`、`quality/spc.h` 等纯模型作为共享内核的边界样例。

### 阶段 B：提取应用门面与端口

1. 为 UI 提供 `DeviceApplicationService`/`TestApplicationService` 等门面，减少 `MainWindow` 直接依赖 `DeviceManager`/仓储；
2. 把 `ITestDevice` 适配收敛为唯一测试设备端口，兼容 legacy/v2（`DeviceManager::isV2()` 与 `EngineFacade` 已在做类似适配）；
3. 定义仓储接口（`ITestRepository`、`ISystemRepository`、`ISummaryRepository`），SQLite 实现放 `infrastructure/persistence`。

### 阶段 C：引擎按层拆分

1. 将 `engine/transport/iocp_transport.*`、`engine/transport/io_shard.*`、`engine/transport/io_engine.*`、`engine/protocol/protocol_handler.*` 归入基础设施 I/O 子包；
2. 将 `engine/telemetry/telemetry_aggregator.*`、`engine/facade/engine_facade.*` 留在应用层；
3. 将 `engine/telemetry/channel_alarm_evaluator.*` 下沉到领域报警上下文，`AlarmMonitor` 复用同一状态机；
4. 保持 `EngineFacade` 对外接口与 `AEGIS_ENGINE=legacy|v2` 回退不变。

### 阶段 D：按限界上下文拆分

1. 先拆测试执行、报警、质量、身份审计等相对独立上下文；
2. 生产/MES 通过 ACL 适配器隔离外部协议；
3. 设备接入与遥测作为核心域，保留高性能 I/O 基础设施独立演进（后续可扩展 Linux epoll/io_uring 后端）。

---

## 12. 附：核心文件速查

| 关注点 | 首选文件 |
|---|---|
| 程序启动/组合根 | [src/app/main.cpp](../src/app/main.cpp) |
| 主窗口/导航/页面装配 | [src/ui/main_window.cpp](../src/ui/main_window.cpp) |
| 设备清单/多链路定义 | [src/service/device/device_manager.h](../src/service/device/device_manager.h) |
| 设备配置/通道模型 | [src/core/device_config.h](../src/core/device_config.h) |
| v2 引擎门面 | [src/engine/facade/engine_facade.h](../src/engine/facade/engine_facade.h) |
| IOCP 传输 | [src/engine/transport/iocp_transport.cpp](../src/engine/transport/iocp_transport.cpp) |
| I/O 分片与协议处理 | [src/engine/transport/io_shard.cpp](../src/engine/transport/io_shard.cpp)、[src/engine/protocol/protocol_handler.cpp](../src/engine/protocol/protocol_handler.cpp) |
| 遥测聚合与快照 | [src/engine/telemetry/telemetry_aggregator.cpp](../src/engine/telemetry/telemetry_aggregator.cpp)、[src/engine/telemetry/telemetry_snapshot.h](../src/engine/telemetry/telemetry_snapshot.h) |
| 报警评估/去重 | [src/engine/telemetry/channel_alarm_evaluator.h](../src/engine/telemetry/channel_alarm_evaluator.h)、[src/service/alarm/alarm_monitor.cpp](../src/service/alarm/alarm_monitor.cpp) |
| 测试流程模型与执行 | [src/test/flow_types.h](../src/test/flow_types.h)、[src/test/test_engine.cpp](../src/test/test_engine.cpp) |
| 运动控制 | [src/control/motion_controller.h](../src/control/motion_controller.h) |
| SPC 计算 | [src/quality/spc.cpp](../src/quality/spc.cpp) |
| 鉴权与审计 | [src/security/auth_service.h](../src/security/auth_service.h) |
| SQLite 仓储 | [src/storage/test_repository.h](../src/storage/test_repository.h)、[src/storage/system_repository.h](../src/storage/system_repository.h) |
| 1000 台模拟器 | [simulator/fleet_server.cpp](../simulator/fleet_server.cpp) |
| 压测工具 | [tools/fleet_bench.cpp](../tools/fleet_bench.cpp) |
