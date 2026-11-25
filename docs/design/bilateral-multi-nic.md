# R-AID 双端对称多卡抽象与带外控制面架构设计

> **状态**：已实现并通过 M1–M3、RDMA/TCP、Micro、HERD、Motor 全量双机硬件实测（`include/raid/core/`、`source/raid/core/`）  
> **目标**：从第一性原理重新设计 R-AID 的多网卡抽象、带外建链与双端故障接管体系，实现**两端对称自动切卡**、**全双工双向通信**、**零 `rdma_cm` 纯 Verbs 带外建链**、**用户可插拔 Rail/选路策略**，以及**多卡 RDMA 与用户态虚拟绑定 TCP (`TcpBond`) 的统一容错**。

---

## 1. 设计目标与非目标

### 1.1 核心目标

1. **双端接管与对称切卡（Bilateral Auto-Failover）**
   - 节点间通信不存在“只有客户端能切卡、服务端被动挨打”的不对称角色。
   - **任一侧网卡或链路故障时，另一侧必须能够主动感知，并立刻将出向流量重路由到对端健康的新目标网卡，而不是继续向旧目标发包并苦等硬件重试超时。**
2. **全双工双向通信（Full-Duplex Peer-to-Peer）**
   - 任意两个节点之间的逻辑连接天然支持双向单边 RMA（Read / Write / CAS / FAA）与双向故障恢复，同时向下兼容单向 Client-Server 场景。
3. **彻底移除 `rdma_cm`，采用纯 Verbs + TCP 权威带外控制面**
   - 所有 RDMA 资源初始化、QP 状态机转换（`RESET → INIT → RTR → RTS`）、多卡拓扑发现、内存区 `rkey` 同步与故障通告全部经由 TCP 带外控制面完成。
   - 消除 `rdma_resolve_addr` / `rdma_resolve_route` 阻塞及 CM `private_data` 字节限制，将备路径 RC 重建耗时从毫秒/秒级压缩至亚毫秒级。
4. **二维正交路径与用户可插拔选路（2D Path & Pluggable RoutingPolicy）**
   - 将本端源网卡与对端目标网卡彻底解耦为二维路径 `Path(local_nic, remote_nic)`，支持同 Rail、跨 Rail、非对称网卡数与多卡负载均衡。
   - Rail 隔离规则与选路优先级完全交由用户提供的 `RoutingPolicy` 决定。
5. **TCP 虚拟 Bonding（`TcpBond`）与多卡 RDMA 分治**
   - TCP 控制面与数据兜底面统一抽象为单一逻辑连接 `TcpBond`：在拥有 OS `bond0` 的集群里退化为单 IP 连接；在实验网口共跑 TCP+RDMA（如双口 ConnectX-5）的集群里，于用户态维护每卡独立 subflow，避免内核 `bond0` 触发硬件 RoCE LAG 吞噬多卡 RDMA 能力。
6. **核心纯标准 Verbs 两层模型 + 可选大规模 DCQP 桥接插件（方案 B）**
   - 核心路径仅依赖标准 `libibverbs`（无厂商锁定），采用**多卡纯 Verbs RC（支持批量带外重建）↔ `TcpBond`** 极简两层模型：在中小规模 QP 场景下，单次 TCP RTT 批量重建 RC 仅需亚毫秒~数毫秒，直接恢复满速 RC，彻底省去中间降速层与厂商扩展复杂性。
   - 仅在 `mlx5dv` 可用且单卡受影响队列数超过阈值（如 `affected_queues > 32`，遭遇 RNIC 固件 QP 创建风暴）时，才由可选的 `DcBridgePlugin` 进行 \(O(1)\) 瞬时桥接，后台异步批量重建 RC。
7. **端到端恰好一次语义（Exactly-Once）与防迟到包隔离（Bilateral Fencing）**
   - 无论发生跨卡 RC 直接重建、可选 DCQP 瞬时桥接，还是全 RDMA → TCP 降级与回切，均通过双向对称 Completion Log 与双端 QP Fencing 保证零丢失、零重复提交、零旧包覆盖。

### 1.2 非目标

- 不依赖内核原生 `bonding` 驱动实现 RDMA 多卡聚合（物理上 RDMA 不支持跨卡通用 bonding，且同卡 RoCE LAG 会破坏独立多 Rail 控制）。
- 不将任何数据面或带外控制面流量路由到集群管理网卡（如 `enp1s0f0` / `128.110.x.x`）。
- 不在当前版本引入分布式共识集群（如 etcd/ZooKeeper）；节点间点对点控制面足以自治完成故障感知与切换。

---

## 2. 总体分层架构

```text
+------------------------------------------------------------------------------+
|                         上层应用 / 统一 SDK 接口层                              |
|    raid::Node   raid::Channel (同步/异步 RMA)   raid::RoutingPolicy           |
+------------------------------------------------------------------------------+
                                       │
+------------------------------------------------------------------------------+
|                      核心双端多卡运行时 (R-AID Core)                           |
|                                                                              |
|  +---------------------------+     +--------------------------------------+  |
|  |  本地资源管理              |     |  对端会话管理 (Per-Peer)               |  |
|  |  - LocalNicPool (L_0..M-1)|     |  - PeerSession                       |  |
|  |  - LocalMemTable (MRs)    |     |    * RemoteNicTable (R_0..N-1)       |  |
|  |  - NicMonitor (Async/Port)|     |    * RemoteMemTable (rkey[0..N-1])   |  |
|  +---------------------------+     |    * 2D PathHealthMatrix[i][j]       |  |
|                                    |    * [可选插件] DcBridge AH[i][j]    |  |
|  +---------------------------+     +--------------------------------------+  |
|  |  双向逻辑队列 LogicalQueue |                                               |
|  |  - active_path (i, j)     | <======> RoutingPolicy (准入 / 择优 / 回切)    |
|  |  - path_epoch + Quiesce   |                                               |
|  |  - Full-Duplex RC QP      |     +--------------------------------------+  |
|  |  - Outbound InflightRing  |     |  权威带外控制面 + L2 兜底              |  |
|  |  - Inbound CompletionLog  |     |  - TcpBond (单 IP / 用户态多卡热备)    |  |
|  +---------------------------+     |  - ControlMux (HELLO/NIC_EVENT/      |  |
|                                    |        QP_BATCH_OPEN/QP_FENCE/MR)    |  |
+------------------------------------+--------------------------------------+--+
                                       │
+------------------------------------------------------------------------------+
|                   底层传输原语 (Zero rdma_cm / 纯标准 Verbs 优先)              |
|    libibverbs (全双工 RC QP)   |   POSIX TCP   |  [可选] mlx5dv (DCQP 插件)   |
+------------------------------------------------------------------------------+
```

### 四条核心系统不变量（Invariants）

1. **源/目标网卡正交不变量**：任何一次 RDMA 投递的本地密钥只取决于 `path.local_nic`，远端密钥与寻址只取决于 `path.remote_nic`，二者绝不共享同一下标假设。
2. **故障归因隔离不变量**：对端网卡故障或单链路故障绝不污染本端健康网卡状态；本端仅依据本地硬件事件标记本地 NIC 状态，依据对端推告或单路径探测标记远端 NIC / 路径状态。
3. **单调纪元不变量（Monotonic Epoch）**：每张网卡拥有单调递增的 `nic_epoch`，每条逻辑队列的每次路径切换拥有单调递增的 `path_epoch`；任何乱序到达的旧纪元控制消息或建链请求均被直接拒绝。
4. **先围栏后重路由不变量（Fence-Before-Replay）**：在旧路径上的 RC QP 未完成双端 `IBV_QPS_ERR` 围栏（或已确认对端物理断链）之前，禁止向新路径重放非幂等写/原子操作，以根除旧路径迟到包覆盖新数据的风险。

---

## 3. 核心抽象与数据模型

### 3.1 基础标识符

```cpp
using NodeId  = uint32_t;   // 集群内全局唯一的节点 ID（亦作双端竞争的 tie-breaker）
using NicId   = uint16_t;   // 节点内本地网卡逻辑编号 [0, M)
using RailId  = uint16_t;   // 拓扑 Rail 编号（可由配置显式指定，默认等于 NicId）
using QueueId = uint64_t;   // 节点对之间全局唯一的双向逻辑队列 ID
using RegId   = uint32_t;   // 注册内存区逻辑 ID

struct PathId {
    int16_t local_nic  = -1;
    int16_t remote_nic = -1;

    bool valid() const { return local_nic >= 0 && remote_nic >= 0; }
    bool operator==(const PathId& o) const {
        return local_nic == o.local_nic && remote_nic == o.remote_nic;
    }
};
```

### 3.2 本地网卡池（`LocalNic` & `LocalNicPool`）

摒弃 `rdma_get_devices()`，直接使用 `ibv_get_device_list()` + `ibv_open_device()` 管理本地所有 RDMA 设备：

```cpp
enum class NicState : uint8_t {
    kUp       = 0,  // 物理端口 ACTIVE 且 RoCEv2 GID 有效
    kDegraded = 1,  // 软故障（高 RTT / 持续丢包）
    kDown     = 2,  // 物理端口 DOWN、GID 失效或设备致命错误
};

struct NicDesc {
    NicId    nic_id;
    RailId   rail_id;
    uint8_t  port_num = 1;
    uint8_t  gid_index = 0;
    uint8_t  gid[16];
    uint16_t lid = 0;
    uint8_t  mtu = 0;           // ibv_mtu
    uint32_t dct_num = 0;       // [可选插件] 启用 DcBridgePlugin 时填充，否则为 0
    std::string eth_name;       // 如 "ens1f0"
    std::string ip;             // 如 "10.10.1.1"
    uint16_t ctrl_port = 0;     // 该卡对应的 TCP 控制端口
    NicState state = NicState::kUp;
    uint64_t epoch = 1;         // 每次 DOWN/UP/GID 变更单调递增
};

struct LocalNic {
    NicDesc desc;
    ibv_context* ctx = nullptr;
    ibv_pd*      pd  = nullptr;

    // [可选插件] 仅当启用 DcBridgePlugin 且硬件支持 mlx5dv 时创建
    std::unique_ptr<DcNicExtension> dc_ext;

    // 所有暴露给本节点的内存区均在每张 LocalNic 的 PD 上注册
    // LocalMemHandle[region_id].lkeys[nic_id] / rkeys[nic_id]
};
```

**内存注册隐藏**：
- 用户调用 `Node::RegisterMemory(ptr, size)` 时，`LocalNicPool` 在所有本地 `pd[0..M-1]` 上分别 `ibv_reg_mr`，返回一个逻辑 `MemRegion{region_id, addr, size}`。
- 内部保存 `LocalMrRecord{addr, size, mrs[0..M-1], lkeys[0..M-1], rkeys[0..M-1]}`，并通过控制面 `MR_SYNC` 推送给所有已连接 `PeerSession`。

### 3.3 对端会话（`PeerSession`）

任意两节点 `(A, B)` 之间，无论建立多少条逻辑队列，共享唯一一个 `PeerSession`：

```cpp
struct PeerSession {
    NodeId peer_node_id;

    // 1. 对端所有网卡的最新权威视图（按 (peer_node_id, nic_id, epoch) 幂等更新）
    std::vector<NicDesc> remote_nics;

    // 2. 对端已暴露内存区的 rkey 表：region_id -> {base_addr, size, rkeys[0..N-1]}
    std::unordered_map<RegId, RemoteMrRecord> remote_mrs;

    // 3. 二维路径健康状态与探测句柄：path_health[local_i][remote_j]
    //    每个允许的 (i, j) 拥有独立的 PathHealthMonitor（Closed / Cooldown / Probing），
    //    节点对之间按需建立 1 条极轻量的 Probe RC QP 用于路径探测（不依赖 DCQP）。
    std::vector<std::vector<PathHealthMonitor>> path_health;
    std::vector<std::vector<ibv_qp*>>           probe_qps;

    // 4. [可选插件] 仅当启用 DcBridgePlugin 时为允许路径预建二维 AH 矩阵
    std::unique_ptr<DcPeerExtension> dc_peer_ext;

    // 5. 节点间唯一逻辑控制面（用户态 TcpBond）
    std::unique_ptr<TcpBond> ctrl_bond;

    // 6. 该对端下挂载的所有双向逻辑队列：queue_id -> LogicalQueue*
    std::unordered_map<QueueId, LogicalQueue*> queues;
};
```

### 3.4 双向逻辑队列（`LogicalQueue`）

`LogicalQueue` 是数据面核心执行单元，两端地位完全对等：

```cpp
enum class TransportTier : uint8_t {
    kNone   = 0,
    kRdmaRc = 1,   // 默认主层：多卡双向全双工 RC QP（纯标准 Verbs）
    kRdmaDc = 2,   // 可选大规模插件层：仅当受影响 QP 数超过阈值时瞬时桥接
    kTcp    = 3,   // 兜底层：全 RDMA 不可用时的 TcpBond RMA
};

// 热路径只读快照（采用原子指针/版本号实现无锁读取）
struct ActiveRouteSnapshot {
    uint64_t      path_epoch = 0;
    TransportTier tier       = TransportTier::kNone;
    PathId        path;           // (local_nic, remote_nic)
    ibv_qp*       rc_qp      = nullptr;
    ibv_cq*       rc_scq     = nullptr;
    DcRouteHandle* dc_handle = nullptr;  // 仅当 tier == kRdmaDc 时非空
};

struct LogicalQueue {
    QueueId      queue_id;
    PeerSession* peer;

    // 热路径路由快照 + 切换期 Quiesce Barrier
    std::atomic<ActiveRouteSnapshot*> active_route;
    QuiesceGate quiesce_gate;

    // ---- 出向状态（Outbound：本端作为 Initiator）----
    InflightRing outbound_ring;       // 记录在途 WR、payload 快照、14-bit timestamp
    uint64_t     remote_log_addr = 0; // 对端为本 queue_id 分配的 inbound_log 地址
    std::vector<uint32_t> remote_log_rkeys; // 对应对端每张卡的 rkey[0..N-1]

    // ---- 入向状态（Inbound：本端作为 Responder）----
    // 为对端写入本节点的请求保存完成日志，在所有本地 PD 上注册，
    // 确保对端无论切到哪张本地卡或降级到 TCP 都能读到同一份日志！
    CompletionLogBuffer* inbound_log;
    LocalMrRecord        inbound_log_mr;    // rkeys[0..M-1]
};
```

**热路径 Key 翻译规则**（O(1) 数组索引，无哈希表开销）：
```cpp
uint32_t lkey = local_mr->lkeys[route->path.local_nic];
uint32_t rkey = remote_mr->rkeys[route->path.remote_nic];
```

---

## 4. 用户可插拔选路与 Rail 策略（`RoutingPolicy`）

网卡拓扑约束（是否允许跨 Rail）、路径优先级以及故障恢复后的回切行为全部解耦为可插拔策略对象：

```cpp
enum class RebalanceMode : uint8_t {
    // 默认：粘性模式。仅当当前处于降级态（TCP、DCQP 或跨 Rail 临时路径）时，
    // 才在更优路径恢复健康并通过探针后自动回切；若已在健康同 Rail RC 上满速运行，则保持不动。
    kSticky = 0,

    // 积极模式：只要出现优先级更高或负载均衡收益显著的健康路径，即经 Quiesce Barrier 主动回切。
    kPreemptive = 1,
};

struct PathCandidate {
    PathId    path;
    RailId    local_rail;
    RailId    remote_rail;
    NicState  local_state;
    NicState  remote_state;
    PathState health_state;   // kHealthy / kCooldown / kProbing
    uint64_t  rtt_us;
    uint32_t  active_queues;  // 当前承载在该路径上的队列数
};

struct RoutingPolicy {
    RebalanceMode rebalance_mode = RebalanceMode::kSticky;

    // 1) 拓扑准入谓词：静态/策略决定 (local_nic -> remote_nic) 是否物理/策略可达。
    //    PeerSession 仅对 allow_path == true 的二元组建立 AH 与探测状态。
    std::function<bool(const NicDesc& local, const NicDesc& remote)> allow_path;

    // 2) 路径择优函数：给定全部准入候选，返回最佳 PathId；
    //    若无健康 RDMA 路径则返回 {-1, -1}，触发降级到 Tier 2 (TcpBond)。
    std::function<PathId(const std::vector<PathCandidate>& candidates,
                         PathId current,
                         uint64_t flow_key)> select_path;

    // 3) 可选：在路径恢复健康时判定是否应当触发回切/重平衡。
    std::function<bool(const PathCandidate& current_cand,
                       const PathCandidate& best_cand,
                       TransportTier current_tier)> should_rebalance;
};
```

### 内置三套标准策略

| 策略名 | `allow_path` 规则 | 择优规则 (`select_path`) | 典型适用场景 |
| :--- | :--- | :--- | :--- |
| **`StrictRailPolicy`** | `local.rail_id == remote.rail_id` | 在所有健康同 Rail 路径中优先保持当前（否则选负载最低/编号最小） | Rail-Optimized 生产交换机架构（跨 Rail 物理不通或跨 Spine 跳数高） |
| **`PreferSameRailPolicy`**（默认） | 全矩阵允许 (`true`) | 1. 健康同 Rail 优先；<br>2. 无同 Rail 时选健康跨 Rail（优先保留本端健康卡不换，只换对端目标卡） | 同子网互通集群（如 CloudLab 10.10.1.0/24）；可抗“本端卡 1 坏 + 对端卡 0 坏”的交叉双故障 |
| **`HashSpreadPolicy`** | 可组合同 Rail 或全矩阵 | 按 `hash(flow_key)` 将多条队列均匀散列到所有健康路径；单卡故障时仅将受影响队列重映射到剩余健康路径 | 多卡带宽聚合（大吞吐 KV 传输、集合通信） |

**默认 Sticky 回切逻辑**（当 `rebalance_mode == kSticky`）：
- 当前为 `kTcp` 且存在健康 RDMA 路径 → **回切**；
- 当前为 `kRdmaDc` 且目标路径 RC 已就绪 → **回切**；
- 当前为跨 Rail 路径（`local_rail != remote_rail`）且存在健康同 Rail 路径 → **回切**；
- 当前已在健康同 Rail `kRdmaRc` 上运行（例如已切至 `(L1, R1)` 满速运行），即使 `(L0, R0)` 恢复 → **保持粘性不切**，避免无谓的 Quiesce 抖动。

---

## 5. 权威带外控制面与用户态 `TcpBond`

### 5.1 为什么用 `TcpBond` 替代内核 `bond0`？

在生产网络中，如果存在独立的 `bond0` 前端单 IP 网络，TCP 天然就是单 IP 冗余的；但在 RDMA 与 TCP 共享同一张双口网卡（例如 Mellanox ConnectX-5 双口 `ens1f0/mlx5_2` 与 `ens1f1/mlx5_3`）的部署中，若配置 Linux 内核 `bond0`：
1. `mlx5_ib` 驱动会自动启用硬件 RoCE LAG，把两张独立 HCA 合并为单一 `mlx5_bond_0`，导致用户态失去独立多卡/多 Rail 控制能力；
2. 子网口丧失独立 IPv4 地址，导致每卡独立的 IPv4-mapped RoCEv2 GID 不可用；
3. 内核 `bond0` 依赖 MII/LACP/ARP 探测，切换收敛慢且依赖交换机配置与 `root` 权限。

因此，R-AID 在用户态提供统一的 **`TcpBond`** 抽象，向上暴露**单一逻辑连接语义**，向下自动适配两种物理形态：

| 部署形态 | 用户配置 | `TcpBond` 内部行为 |
| :--- | :--- | :--- |
| **单 IP / 内核 `bond0` 模式** | `ctrl_endpoints = [{"10.20.0.10", 19800}]` | 自动退化为单条 TCP 连接，零额外开销；多卡 RDMA 独立跑选路 |
| **多卡共口用户态虚拟 Bonding 模式** | 只需给对端任意一个 **Seed IP**（如 `10.10.1.3:19800`） | 1. 通过 Seed IP 建立首条 subflow 并交换 `HELLO`，自动发现对端所有网卡 IP；<br>2. 后台为每张本地卡建立独立 TCP subflow（如 `10.10.1.1↔10.10.1.3`、`10.10.1.2↔10.10.1.4`）；<br>3. 每条 subflow 通过 `SO_BINDTODEVICE(eth_name)` + `bind(local_ip)`（或策略路由）**物理钉死在对应网卡**，防止同 `/24` 子网下 Linux 路由塌缩到同一网口 |

### 5.2 `TcpBond` 传输语义

- **消息级帧封装与有序去重**：每条发出的控制消息带有会话内单调递增 `msg_seq`；接收端按 `msg_seq` 去重，确保即使在多条 subflow 并发发送时也最多交付一次。
- **关键事件多路并发广播（Critical Fast-Broadcast）**：`NIC_EVENT`、`QP_FENCE` 等不足 128 字节的极小控制事件，在**所有处于存活状态的 subflow 上同时发出**，取最快到达的一路生效，彻底消除“主 subflow 刚断但 TCP 尚未感知导致通告卡死”的问题。
- **普通控制请求与 L2 TCP RMA 数据兜底**：采用 **Active-Standby** 选择延迟最低的健康 subflow；若当前 subflow 发生 `EPIPE`/`ECONNRESET`/超时，立刻在用户态无缝切至已预热的备用 subflow，零握手延迟。
- **管理网口硬隔离**：`TcpBond` 仅允许绑定与连接配置白名单内的实验数据网口，严禁使用 `0.0.0.0` 通配绑定或落入管理网段（`128.110.x.x`）。

### 5.3 控制面协议规范（Zero `rdma_cm`）

固定 32 字节帧头 + 变长载荷，采用小端序（或显式网络字节序序列化）：

```cpp
constexpr uint32_t kCtrlMagic = 0x52414944u; // "RAID"

enum class CtrlOpcode : uint16_t {
    // 控制面原语 (0x0001 - 0x00FF)
    kHello          = 0x0001,  // 节点握手：交换 node_id、全量 NicDesc[]、全量 LocalMR[]
    kHelloAck       = 0x0002,
    kHeartbeat      = 0x0003,  // 轻量保活与 subflow RTT 测量
    kNicEvent       = 0x0010,  // 网卡状态变更推告 (DOWN / UP / GID_CHANGE)
    kNicEventAck    = 0x0011,
    kQpOpenReq      = 0x0020,  // 纯 Verbs 全双工 RC QP 建链请求（支持单条或批量列表）
    kQpOpenResp     = 0x0021,  // 返回对端 QPN/PSN/MTU 与对端 inbound_log 元数据
    kQpReadyAck     = 0x0022,  // 确认两端均已进入 RTS，允许切入数据流量
    kQpFence        = 0x0023,  // 强制对端将旧 (queue_id, old_epoch) 的 RC QP 置 IBV_QPS_ERR
    kQpFenceAck     = 0x0024,  // 围栏完成确认（硬件已停止接收旧 QP 包）
    kMrSync         = 0x0030,  // 动态注册/注销 MR 同步 (addr, size, rkeys[])

    // L2 数据兜底原语 (0x0100 - 0x01FF，复用 TcpBond)
    kTcpRmaRead     = 0x0101,
    kTcpRmaWrite    = 0x0102,
    kTcpRmaCas      = 0x0103,
    kTcpRmaFaa      = 0x0104,
    kTcpRmaReadLog  = 0x0105,  // 跨传输读取对端 LogicalQueue::inbound_log
    kTcpRmaResp     = 0x0180,
};

struct CtrlHeader {
    uint32_t magic;
    uint16_t opcode;
    uint16_t flags;         // bit0: kFlagBroadcast
    uint32_t payload_len;
    uint32_t src_node_id;
    uint64_t msg_seq;       // 发送端单调序号（多路去重）
    uint64_t corr_id;       // 请求-响应关联 ID
};
```

#### 纯 Verbs 全双工 RC QP 批量带外建链流程（替代 `rdma_cm`）

1. **批量合并与防双端竞争规则**：
   - `kQpOpenReq / kQpOpenResp` 原生携带 `entries[]` 变长数组：当某张网卡故障同时影响 \(K\) 条队列时，将这 \(K\) 条队列打包在**同一次请求**中交换 QPN，整体只消耗 **1 个 TCP RTT**。
   - 约定 **`NodeId` 较小的一方作为 Initiator**（若较大一方先感知故障，可立即发送 `kNicEvent` / `kQpFence` 并在需要时由 `path_epoch` + `min(NodeId)` 裁决避免双端重复建链）。
2. **Step 1（Initiator）**：
   - 为每条受影响队列本地调用 `ibv_create_qp(pd[local_nic], IBV_QPT_RC)` 并置为 `IBV_QPS_INIT`，在 RQ 预投 `IMM_RECV_DEPTH` 个 Recv WR（用于接收对端 `WRITE_WITH_IMM`）；
   - 批量发送 `kQpOpenReq{entries[{queue_id, path_epoch, src_nic, dst_nic, src_nic_epoch, dst_nic_epoch, qpn, psn, mtu, gid, lid, inbound_log_addr, inbound_log_rkeys[]}]}`。
3. **Step 2（Responder）**：
   - 校验目标 `dst_nic` 当前状态与 `dst_nic_epoch`：若本地 `dst_nic` 刚刚故障，立即回 `ERR_NIC_DOWN` 并附带最新 `NicDesc`，避免无谓建链；
   - 否则批量创建本地 RC QP，执行 `INIT → RTR → RTS`（**双端均进入 `RTS` 支持全双工**），预投 `IMM_RECV_DEPTH` 个 Recv WR；
   - 回送 `kQpOpenResp{entries[{status=OK, qpn, psn, negotiated_mtu, inbound_log_addr, inbound_log_rkeys[]}]}`。
4. **Step 3（Initiator）**：
   - 收到 `kQpOpenResp` 后，本地 QP 执行 `RTR → RTS`，发送 `kQpReadyAck`；
   - 两端在各自 `LogicalQueue` 上通过 Quiesce Barrier 将活动路径原子切换至新 RC QP。

整个过程对单条队列仅需 **~0.35–0.70 ms**（1 次 TCP RTT + 3 次 Verbs ioctl），完全不依赖内核 RDMA CM、ARP 解析或路由缓存，且切完即回到**满速 RC**，无需中间降速阶段。

---

## 6. 双端故障感知、围栏与自动切卡协议

### 6.1 本地网卡监控器（`NicMonitor`）

每个节点运行一个事件驱动的 `NicMonitor` 线程（零忙等 CPU 开销）：
- 将所有本地网卡的 `ctx->async_fd`（设为 `O_NONBLOCK`）以及 Linux Netlink `NETLINK_ROUTE` (`RTMGRP_LINK`) fd 统一纳入 `epoll`；
- 辅以低频保底巡检（如每 200 ms 校验 GID 表变更，捕获纯用户态 RoCEv2 GID 摘除等不触发物理端口中断的故障）。

**当检测到本地网卡 `X` 发生 `IBV_EVENT_PORT_ERR` / `IBV_EVENT_DEVICE_FATAL` / `GID 失效` 时**：
1. 原子更新 `LocalNic[X].state = kDown`，`LocalNic[X].epoch++`；
2. **本地即时围栏**：遍历所有 `active_path.local_nic == X` 的 `LogicalQueue`，立即将绑定在 `X` 上的 RC QP 调用 `ibv_modify_qp(IBV_QPS_ERR)`：
   - **入向效果**：硬件立刻拒绝接收任何可能迟到 `X` 的旧包；
   - **出向效果**：本地卡在 `X` 上的在途 WR 立刻返回 `IBV_WC_WR_FLUSH_ERR`，毫秒级进入本地恢复，不再死等 1.56 s 超时；
3. **向全部已连 Peer 广播通告**：通过每个 `PeerSession::ctrl_bond` 向所有存活 TCP subflow 并发广播：
   ```text
   kNicEvent {
       node_id    = self_node_id,
       nic_id     = X,
       new_state  = kDown,
       nic_epoch  = LocalNic[X].epoch,
       alive_mask = current_alive_local_nic_bitmap
   }
   ```
4. **本地出向切换**：所有受影响 `LogicalQueue` 调用 `RoutingPolicy::select_path()` 选出新的健康路径 `(X_new, R_y)`：
   - **默认路径（直建 RC）**：通过 `kQpOpenReq` 批量带外重建新 RC QP（~0.4–1 ms），直接恢复满速 RC；
   - **大规模插件路径（可选 `DcBridgePlugin`）**：当本次受影响队列数 `affected_queues > dc_bridge_qp_threshold` 且硬件支持 `mlx5dv` 时，先由预建 DCQP `AH[X_new][R_y]` 瞬时顶上，后台再分批建新 RC QP。

### 6.2 对端主动感知与目标切换（Fast Path：亚毫秒级）

以 **节点 B 的 `B0` 断链、节点 A 正在向 `(A0 → B0)` 高速发包** 为例，默认纯 Verbs 两层模式下的端到端时序如下：

```text
节点 A (发送方/对等方)                           节点 B (故障侧)
   │  ======== 稳态双向 RC: (A0 <-> B0) ========    │
   │                                                X  t=0: B0 物理断链 / GID 失效
   │                                                ├─ [NicMonitor] 捕获 PORT_ERR
   │                                                ├─ B0.state = DOWN, B0.epoch++
   │                                                ├─ 本地 RC QP 置 IBV_QPS_ERR (入向围栏)
   │   <── kNicEvent(B, nic=0, DOWN, epoch) ─────── ├─ 经存活 subflow (B1->A1) 广播通告
   │        (经 TcpBond 约 50~150 µs 到达)           └─ 准备接受新目标路径建链
   ├─ [ControlMux] 仅将 Peer(B).remote[0] 置 DOWN
   │   (绝不毒化 A 自己健康的 A0!)
   ├─ 扫描所有 active_path.remote_nic == 0 的队列:
   │   1. 主动将旧 RC QP 置 IBV_QPS_ERR
   │      (在途 WR 瞬间 flush，省去 1.56 s 超时!)
   │   2. 调 RoutingPolicy::select_path():
   │      - PreferSameRail -> 选 (A0, B1) [仅换目标卡]
   │      - StrictRail     -> 选 (A1, B1) [双端换 Rail]
   │   3. [默认] 发起批量 kQpOpenReq 直建新全双工 RC QP
   │      ([可选插件] 若受影响队列数 > 阈值，则先用 DCQP 顶上)
   │   ─── kQpOpenReq(queues[], epoch+1, A_new, B1) >│  t≈0.2ms: 纯 Verbs 批量建链
   │   <── kQpOpenResp(qpns[], psns[], log_rkeys) ───┤  (INIT -> RTR -> RTS)
   │   ─── kQpReadyAck ────────────────────────────> │
   ├─ [t≈0.5~0.8ms] 切入新 RC QP:                    ├─ 切入新 RC QP
   │   4. 经新 RC 读 B 的 inbound_log (rkey[B1])
   │      完成 Pre/Post-Failure 精准恢复
   │   5. 直接恢复满速双向 RC 投递 (无中段降速!)
   │  ======== 稳态双向 RC: (A_new <-> B1) ======    │
```

### 6.3 静默故障与丢包黑洞兜底（Slow Path：精准故障归因）

如果双端物理网卡端口均为 `ACTIVE`，但中间交换机端口挂死、PFC 死锁或控制面通告丢失，数据面会收到 `IBV_WC_RETRY_EXC_ERR`、`IBV_WC_RNR_RETRY_EXC_ERR` 或软超时。此时执行**精准故障归因状态机**：

1. **先查本端**：查询 `LocalNic[i]` 物理端口与 GID 状态。若本端 `i` 确实故障，转入 6.1 节本地故障广播流程。
2. **本端健康 → 局部化降级**：**绝不把 `LocalNic[i]` 置为全局 `DOWN`**，仅将当前二维路径的 `PeerSession::path_health[i][j]` 触发 `TripImmediately()`（进入 `Cooldown` 指数退避）。
3. **显式双端围栏（防止假死路径迟到包）**：
   - 将本地旧 RC QP 置 `IBV_QPS_ERR`；
   - 向对端发送 `kQpFence(queue_id, old_path_epoch)` 并等待 `kQpFenceAck`（1 个 TCP RTT ~50 µs；若对端已宣告对应网卡 `DOWN` 或已提前回复，无需阻塞等待）；
   - **安全证明**：一旦收到 `kQpFenceAck`，对端旧 RC QP 在硬件上已处于 `IBV_QPS_ERR`，网络中任何残留的旧 RC 数据包抵达对端网卡后都会被 RNIC 直接静默丢弃，绝不可能在重放之后覆盖新数据。
4. **选路降级阶梯**：调用 `RoutingPolicy::select_path()` 依次尝试：
   - 其他健康同 Rail 路径 → 健康跨 Rail 路径（若策略允许）→ 若全部 RDMA 路径均不可用，则自动降级至 **Tier 2 (`TcpBond` RMA)**。

### 6.4 双端并发交叉故障处理

假设节点 A 的 `A1` 与节点 B 的 `B0` 在同一毫秒内同时故障：
- 两端分别广播 `kNicEvent(A, 1, DOWN)` 与 `kNicEvent(B, 0, DOWN)`；
- 各自合并本地与对端最新网卡状态后，全局唯一存活的交叉路径是 `(A0, B1)`；
  - 若配置为 `PreferSameRailPolicy`：两端均选出 `(A0, B1)`，`min(NodeId)` 发起 `kQpOpenReq`，若在信息尚未完全收敛前发出针对已失效卡的请求，对端依据 `nic_epoch` 直接拒绝并携带最新 `NicDesc`，触发立即重试收敛到 `(A0, B1)`；
  - 若配置为 `StrictRailPolicy`：无存活同 Rail 路径，两端自动降级至 **Tier 2 (`TcpBond`)** 继续提供无中断服务。

### 6.5 双向对称完成日志与 Exactly-Once 恢复

为确保**任何时刻、任何方向、任意层级切换**都保持 100% Exactly-Once：

1. **每条 `LogicalQueue` 在两端各持有一份对称 `inbound_log`**（由固定 16B `CompletionLogSlot` 写日志环 + `AtomicBuffer` 两阶段 CAS 扩展状态区构成），并在本节点**所有本地 PD** 上注册 `rkey[0..M-1]`，同时向 `TcpBond` 的 `kTcpRmaReadLog` 暴露同一份内存视图。
2. **统一落盘语义**：
   - **默认主层 (`RDMA_RC`)**：非幂等 Write 采用 `IBV_WR_RDMA_WRITE_WITH_IMM`（14-bit timestamp + 16-bit slot），对端 `ImmCqWorker` 轮询 RQ 写入 `inbound_log[slot]`；CAS 采用两阶段 UID 占位或快路径。
   - **兜底层 (`TcpBond` RMA)**：TCP 服务端 Worker 在执行完内存写/原子操作后，同步更新同一份 `inbound_log[slot]`（含 CAS 旧值）。
   - **[可选插件] 大规模桥接层 (`RDMA_DC`)**：仅当 `DcBridgePlugin` 被激活时，DCQP 上的非幂等 Write 通过目标卡 DCT 关联的 SRQ + `WRITE_WITH_IMM`（或内联日志写）维持同一份 `inbound_log[slot]` 的连续性，确保桥接期间发生二次降级时日志不断档。
3. **故障恢复流程**：
   - 切到新路径（新目标卡 RC、`TcpBond`，或插件激活时的 DCQP）后，使用新路径对应的 `remote_log_rkeys[new_remote_nic]`（或 `kTcpRmaReadLog`）读取对端 `inbound_log`；
   - 对本端 `outbound_ring` 中每一个未确认的在途操作分类：
     - **Post-Failure**（对端日志命中该 `(slot, timestamp)`）：跳过重放，还原原子旧值，直接向上返回成功；
     - **Pre-Failure**（日志未命中）：经新路径安全重放；
     - **Mid-2-Phase CAS**（远端目标字等于本端 UID）：经新路径补完 Phase-2 刷写最终值。

### 6.6 故障恢复与自动回切（Probe + Quiesce Barrier）

当故障网卡 `B0` 物理恢复 `IBV_PORT_ACTIVE` 且获得有效 RoCEv2 GID 后：
1. B 侧 `NicMonitor` 刷新 `B0` 的 GID / LID（若启用插件则同步刷新 DCT），递增 `B0.epoch`，向已连 Peer 广播 `kNicEvent(B, nic=0, UP, epoch, fresh_gid, fresh_lid, fresh_dct)`。
2. A 侧收到后更新 `PeerSession(B).remote_nics[0]`（若启用插件则同步重建 `dc_peer_ext->ah_matrix[*][0]`），并将对应 `path_health[i][0]` 置入 `kProbing` 状态（**不立即盲切**，防止链路抖动 Flapping）。
3. A 侧后台 `ProbeWorker` 通过该路径对应的轻量 **Probe RC QP**（每 `(L_i, R_j)` 仅需 1 条节点级共享探针 QP，不依赖 `mlx5dv`/DCQP）发起 8B RDMA Read 探测，需连续通过 \(S\) 次（默认 \(S=3\)）健康探针且 RTT 达标，才将 `path_health[i][0]` 转为 `kHealthy`。
4. 遍历受影响队列，调用 `RoutingPolicy::should_rebalance()`：
   - 若返回 `false`（如 Sticky 模式下队列已在 `(A1, B1)` 满速运行）：保持现状，仅把 `(A0, B0)` 纳入健康热备池；
   - 若返回 `true`（如当前处于 TCP 降级态、跨 Rail 临时态，或用户配置了 `kPreemptive`）：后台先通过 `kQpOpenReq` 批量建立新 RC QP，就绪后触发 **Quiesce Barrier**（暂停新投递 → 等待旧路径在途数为 0 → `path_epoch++` 原子替换 `active_route` → 恢复投递），实现零停顿无损回切。

### 6.7 可选大规模加速插件：`DcBridgePlugin`（方案 B 架构取舍）

移除 `rdma_cm` 改用纯 Verbs + `TcpBond` 带外建链后，单条 RC QP 重建耗时已降至 **~0.35–0.70 ms**，且多条 QP 可合并为单次 `kQpOpenReq` 批量交换 QPN。因此：
- **中小规模连接（默认，无需 DCQP）**：单卡挂 1–32 条活跃 QP 时，直接批量带外重建 RC 总耗时仅约 **0.4–5 ms**，且切完即恢复满速 RC；彻底省去 `mlx5dv` 厂商依赖、DCT/DCI 资源管理以及 `RC → DC → RC` 二次切换的复杂度与中段吞吐下降。
- **大规模连接风暴（可选启用 `DcBridgePlugin`）**：当单张故障网卡承载数百至上千条并发 QP 时，RNIC 固件串行处理 `ibv_create_qp / ibv_modify_qp` 会形成 **QP 创建风暴**（队尾 QP 停顿可达数百毫秒）。此时若配置 `DcBridgeConfig::mode = kAutoByThreshold`（如 `qp_threshold = 32`）且检测到 `mlx5dv` 可用，插件以零侵入方式介入：
  1. 故障瞬间先用节点级预建的 \(O(1)\) DCQP（每卡 1 个 DCT + DCI 池 + 二维 `AH[i][j]`）立刻接管全部受影响队列；
  2. 后台由 `ControlMux` 分批（如每批 16–32 条）通过 `kQpOpenReq` 异步重建 RC QP，建好一批经 Quiesce Barrier 平滑迁回一批；
  3. 对不支持 `mlx5dv` 的非 Mellanox 网卡或小规模部署，插件保持关闭，核心路径 100% 保持纯标准 `libibverbs`。

---

## 7. 线程模型与热路径性能预算

### 7.1 线程职责划分（控制面零侵入数据面热路径）

| 线程 | 数量 | 阻塞模型 | 职责 |
| :--- | :--- | :--- | :--- |
| **应用/数据面线程** | 由用户决定 | 无锁读 `active_route` | 投递 RDMA WR、轮询 CQ；仅在路由切换/故障恢复瞬间走慢路径锁 |
| **`NicMonitor`** | 每节点 1 个 | `epoll` (`async_fd` + Netlink) | 亚毫秒级捕获本地 NIC DOWN/UP/GID 变更，触发本地围栏与广播 |
| **`ControlMux`** | 每节点 1 个 | `epoll` (全部 `TcpBond` subflows) | 收发控制帧、处理 `kNicEvent` / `kQpOpenReq` / `kQpFence` / `kMrSync` |
| **`ImmCqWorker`** | 每卡或每节点 1 个 | 轮询/事件混合 | 消费入向 RC RQ（及可选插件启用时的 DCT SRQ）的 `WRITE_WITH_IMM` 完成事件，落盘 `inbound_log` |
| **`ProbeWorker`** | 每节点 1 个 | 定时唤醒 | 经每路径轻量 Probe RC QP 发 8B 探测、驱动后台 RC 重建与自动回切 |
| **`TcpRmaWorker`** | 可配置（如 2–4） | 线程池 | 仅在 Tier 2 TCP 兜底激活时处理数据面 RMA 请求 |

### 7.2 性能与收敛目标

| 指标 | 旧单侧 `rdma_cm` 架构实测 | 新双端无 `rdma_cm` 架构设计目标 |
| :--- | :---: | :---: |
| 稳态 Read / Write 额外延迟 | +0.07 ~ +0.10 µs | **≤ +0.10 µs**（热路径无锁数组索引查 `lkey/rkey`） |
| 故障探测时间（对端网卡断链） | ~1,560 ms（硬等 RC 超时） | **< 0.3 ms**（`NicMonitor` + `TcpBond` 推告 + 主动 QP flush） |
| 单/少量 QP 切卡恢复至满速 RC | ~5.4 ms（HERD）/ ~1.6 s（Motor） | **~0.5 ~ 1.0 ms**（纯 Verbs 批量 OOB 直建 RC，无中段降速） |
| 大规模千级 QP 瞬时接管（可选插件） | 受限于单侧 | **< 1.0 ms**（`DcBridgePlugin` 触发阈值自动接管 + 后台分批建 RC） |
| 故障恢复恰好一次正确率 | 100%（单侧） | **100%**（双端对称、交叉故障、二次降级 TCP 全覆盖） |

---

## 8. 面向用户的极简 API 草案

```cpp
namespace raid {

enum class DcBridgeMode : uint8_t {
    kDisabled        = 0,  // 纯标准 libibverbs（完全不依赖 mlx5dv）
    kAutoByThreshold = 1,  // 默认（方案 B）：受影响 QP > qp_threshold 且 mlx5dv 可用时启用
    kAlways          = 2,  // 强制始终使用 DCQP 瞬时桥接（便于对比评测）
};

struct DcBridgeConfig {
    DcBridgeMode mode = DcBridgeMode::kAutoByThreshold;
    uint32_t qp_threshold = 16;  // 双机 ConnectX-5 实测标定交叉点：<=16 走纯 RC 直建，>16 自动激活 DCQP 桥接
};

struct NodeConfig {
    NodeId node_id = 0;
    std::vector<LocalNicConfig> nics;     // 本地实验 RDMA 卡列表 (mlx_name, eth_name, ip, rail_id, ctrl_port)
    std::vector<TcpEndpoint> tcp_binds;   // 可选：单 IP (如 bond0) 或留空自动绑定所有 nics 的 IP
    RoutingPolicy routing = PreferSameRailPolicy();
    HealthConfig health;
    DcBridgeConfig dc_bridge;
    bool enable_tcp_fallback = true;
};

class Node {
public:
    static Status Create(const NodeConfig& cfg, std::unique_ptr<Node>* out);

    // 内存注册（自动跨所有本地 RDMA PD + TCP 注册）
    Status RegisterMemory(void* ptr, size_t size, MemRegion* out);
    Status UnregisterMemory(const MemRegion& mr);

    // 启动对等监听（仅启动 TcpBond 控制面与可选 TCP RMA，无 rdma_cm）
    Status Start();
    void Stop();

    // 只需提供对端任意一个 Seed TCP 地址即可自动完成全网卡拓扑发现与多路 TcpBond 建立
    Status ConnectPeer(const std::string& seed_ip, uint16_t ctrl_port, PeerHandle* out);

    // 在已连对端上打开一条双向容错逻辑队列（两端均可自由发起 Read/Write/CAS/FAA）
    Status OpenChannel(PeerHandle peer, const ChannelOptions& opts,
                       std::unique_ptr<Channel>* out);

    // 注册远端/本端入向通道接收回调（用于对等双向通信场景）
    void SetIncomingChannelCallback(std::function<void(std::unique_ptr<Channel>)> cb);

    // 运行时热更新选路策略与事件观测
    void SetRoutingPolicy(RoutingPolicy policy);
    void SetFailoverCallback(FailoverCallback cb);
};

} // namespace raid
```

---

## 9. 分阶段实施路线图与硬件验证矩阵

为保证工程可验证性与平滑演进，按 3 个独立里程碑推进：

### M1：去 `rdma_cm` 纯 Verbs 建链 + `NicMonitor` + `TcpBond` 控制面
- 实现纯 Verbs 全双工 RC QP 转换工具（`INIT → RTR → RTS`，协商 MTU、GID Index、ACK Timeout）。
- 实现 `TcpBond`（支持单 IP 模式与多卡 `SO_BINDTODEVICE` 用户态热备模式，Seed IP 自动拓扑发现）与 `ControlMux` 协议帧。
- 实现 `NicMonitor`（`ibv_get_async_event` + Netlink 监听）。
- **验收标准**：双机纯实验网口（`10.10.1.1/2 ↔ 10.10.1.3/4`）零 `rdma_cm` 建立双向 RC QP 互通；在 `node-1` 执行 `ip link set ens1f0 down` 时，`node-0` 在 **< 1 ms** 内收到 `kNicEvent(DOWN)`。

### M2：二维路径矩阵 + `RoutingPolicy` + 纯 Verbs 双端自动切卡与围栏恢复
- 落地 `LocalNicPool`、`PeerSession`（二维 `PathHealthMatrix[i][j]` + 轻量 Probe RC QP）与对称 `LogicalQueue`（全程零 `mlx5dv` 依赖）。
- 实现内置 3 套 `RoutingPolicy`（`StrictRail` / `PreferSameRail` / `HashSpread`）与 Sticky/Preemptive 回切。
- 打通 Fast Path 推告秒切 + 主动 QP `IBV_QPS_ERR` 围栏 + 批量纯 Verbs OOB 直建新 RC QP + 双向对称 `CompletionLog` 恢复。
- 提供底层 `zQP` 兼容适配层，使现有 Motor / HERD 评测可直接复用新引擎。
- **验收标准**：
  1. **对端断卡测试**：`node-0` 持续发包，断掉 `node-1` 的 `ens1f0`，验证 `node-0` 自动切向 `node-1` 的 `ens1f1`（`PreferSameRail` 下走 `(A0, B1)`，`StrictRail` 下走 `(A1, B1)`），端到端恢复至满速 RC 从 1.56 s 降至 **~1 ms 级**，0 语义错误；
  2. **双向并发断卡测试**：`node-0` 与 `node-1` 双向互发并发 Write/CAS，随机断开任一侧网卡，验证双端 100% Exactly-Once；
  3. **交叉双故障测试**：同时断开 `node-0` 的 `ens1f1` 与 `node-1` 的 `ens1f0`，验证 `PreferSameRail` 自动收敛到 `(A0, B1)`，`StrictRail` 自动降级 `TcpBond`。

### M3：统一 SDK 整合 + L2 `TcpBond` 降级 + 可选 `DcBridgePlugin` 大规模插件（已完成 ✅）
- 将上层 `raid::Engine / Channel` 接入新核心（移除 `libraid.a` 对 `zQP` / `rdma_cm` 的全部依赖），打通 `多卡双向纯 Verbs RC ↔ DcBridgePlugin ↔ TcpBond RMA → Probe RC + Quiesce Barrier Sticky 自动回切`。
- 将 `mlx5dv` DCQP 封装为可插拔的 `DcBridgePlugin`（独立静态库 `libraid_dc_mlx5.a`，`libraid_core.a` 保持 0 `rdma_cm`、0 `mlx5dv` 符号依赖；支持 `kDisabled / kAutoByThreshold / kAlways`），并完成 1 / 8 / 32 / 128 / 512 QP 双机硬件规模扫描实验，实测标定默认交叉阈值 `qp_threshold = 16`。
- 输出完整端到端对比报告（见第 10 节）。

---

## 10. M3 端到端双机硬件实测与全维度对比报告

测试平台：CloudLab 双节点 100GbE RoCEv2 实验数据面（每节点双口 Mellanox ConnectX-5：`ens1f0 / mlx5_2` Rail 0 `10.10.1.1 ↔ 10.10.1.3`，`ens1f1 / mlx5_3` Rail 1 `10.10.1.2 ↔ 10.10.1.4`；全程严格隔离管理口 `enp1s0f0`）。

### 10.1 符号级纯净度与统一 SDK 全链路验收

1. **零 `rdma_cm` / 厂商解耦验证**：
   - `libraid_core.a`：外部未定义符号中 **`0` 个 `rdma_*`、`0` 个 `mlx5dv_*`、`0` 个 `zQP`**，100% 纯标准 `libibverbs` + POSIX TCP。
   - `libraid.a`（`raid::Engine` + `raid::Channel`）：完全移除旧 `zQP` 与 `rdma_cm` 依赖，保留 `raid_demo`、`raid_transport_test`（7/7 通过）与新增双端 P2P 接口（`Start` / `ConnectPeer` / `OpenChannel` / `OpenChannelBatch`）100% 兼容。
2. **双端并发双向负载 + `DcBridgePlugin` 瞬时桥接 + Sticky 回切（Stage 2a）**：
   - `node-0` 与 `node-1` 同时在同条 `Channel` 上全双工压测 CAS + 4KB Exactly-Once Write；断开 `node-1 ens1f0` 后，双端 `0 µs` 指针级切入 `RDMA_DC(1->1)`（桥接期间零停顿承载 `659 + 564` 次 DC RMA），后台 `RebuildDcQueuesInBatches` 经 Quiesce Barrier 平滑升级至 `RDMA_RC(1->1)`（`15.76 ms`）；恢复 `ens1f0` 后严格保持 Sticky 不抖动。双端累计完成 **`240,272 + 231,611` 次 CAS 验证，`0` 语义错误**。
3. **`StrictRail` 多级降级至 `TcpBond` L2 RMA + Probe RC Sticky 自动回切（Stage 2b）**：
   - 故障 1（断 `node-1 ens1f0`）：`RDMA_RC(0->0) => RDMA_RC(1->1)`（`6.08 ms`）。
   - 故障 2（摘除 `ens1f1` RoCEv2 GID，保留实验网口 `TcpBond` 子流）：`4 µs` 切换至 `TCP(-1->-1)`，持续承载 **`48,295` 次 `TcpBond` RMA 操作**，并同时触发真实 `pre_failure_retransmits = 1` 与 `post_failure_skipped = 1` 跨层日志恢复。
   - 故障恢复（恢复 `ens1f1` RoCEv2 GID + `ens1f0`）：`ProbeWorker` 探测通过后经 Quiesce Barrier 在 **`1.98 ms`** 内无损回切至满速 `RDMA_RC(1->1)`，累计 **`261,732` 次 CAS + `261,732` 次 Write `0` 错误**。

### 10.2 对比一：单侧 RC 超时探测 vs. 双端 `NicMonitor + TcpBond` 推告秒切

在 `node-1` 执行完全相同的物理断链 `ip link set ens1f0 down`，对比 `node-0` 在持续 CAS 负载下的端到端恢复停顿时间（`tests/eval/results/m3/detect_cmp.csv`）：

| 故障探测与切换机制 | `rc_ack_timeout` | 端到端最大恢复停顿 (`recovery_stall_ms`) | 加速比 | CAS 正确性 |
| :--- | :---: | :---: | :---: | :---: |
| **传统单侧硬件 RC 超时**（关闭 OOB 推告） | `17` (~536 ms × 重传) | **1,145.87 ms** | 1.0× (基线) | 699/699 (0 err) |
| **调优单侧硬件 RC 超时**（静默黑洞兜底档） | `14` (~67 ms × 重传) | **562.82 ms** | 2.04× | 572/572 (0 err) |
| **R-AID 双端 `NicMonitor` + `TcpBond` `kNicEvent` 推告** | `17` | **4.90 ms** | **234.0×** | 562/562 (0 err) |

### 10.3 对比二：旧 `rdma_cm` (`zQP`) 串行建链 vs. 零 `rdma_cm` 纯 Verbs OOB 批量建链

在双机实验网口上建立 `1 ~ 512` 条双向可用 RC QP 的总耗时对比（`tests/eval/results/m3/setup_cmp.csv`）：

| 并发建链规模 (`QPs`) | 旧 `zQP` (`rdma_cm` 串行) | 零 `rdma_cm` 纯 Verbs (逐条 OOB) | 零 `rdma_cm` 纯 Verbs (`OpenChannelBatch` 批量 1-RTT) | 批量 OOB 相比 `rdma_cm` 加速比 |
| :---: | :---: | :---: | :---: | :---: |
| **1** | 12.36 ms (12,363 µs/QP) | 8.11 ms | **4.52 ms** (4,518 µs/QP) | **2.74×** |
| **8** | 78.04 ms (9,755 µs/QP) | 18.88 ms | **15.97 ms** (1,997 µs/QP) | **4.89×** |
| **32** | 299.98 ms (9,374 µs/QP) | 66.09 ms | **58.35 ms** (1,823 µs/QP) | **5.14×** |
| **64** | 616.20 ms (9,628 µs/QP) | 127.91 ms | **110.46 ms** (1,726 µs/QP) | **5.58×** |
| **128** | 1,203.87 ms (9,405 µs/QP) | 243.44 ms | **216.07 ms** (1,688 µs/QP) | **5.57×** |
| **512** | 4,594.08 ms (8,973 µs/QP) | 1,008.69 ms | **875.33 ms** (1,710 µs/QP) | **5.25×** |

![M3 Setup and Detection Comparison](../tests/eval/results/m3/m3_setup_and_detect.png)

### 10.4 对比三：多 QP 并发断卡规模扫描（纯 Verbs 批量直建 RC vs. 可选 `DcBridgePlugin`）与阈值标定

在 `1 / 8 / 32 / 128 / 512` 条并发活跃 QP 同时遭遇对端 `ens1f0` 物理断卡时，借助 Dekker 软硬自适应围栏（`SoftOrHardFence`：无在途 WQE 的空闲 QP 走 50ns 纯用户态原子失效 + `RcReaperThread` 异步销毁，仅对在途 WQE 执行硬件 `IBV_QPS_ERR` 冲刷），实测三种模式的路由切换延迟与应用尾延迟（`tests/eval/results/m3/scale_sweep.csv`）：

| 并发断卡 QP 数 | 纯 Verbs 批量直建 RC (`kDisabled`)<br>`sw_p50 / sw_p99` (`op_max`) | 强制 DCQP 桥接 (`kAlways`)<br>`sw_p50 / sw_p99` (`op_max`) | 标定自适应 (`kAutoByThreshold = 16`)<br>`sw_p50 / sw_p99` (`op_max`) | DC 桥接承载请求数 (`auto`) | 语义错误数 |
| :---: | :---: | :---: | :---: | :---: | :---: |
| **1** | **3.88 / 3.88 ms** (**6.05 ms**) | 2.65 / 2.65 ms (10.70 ms + 19ms 重建) | **12.70 / 12.70 ms** (18.74 ms, 走纯 RC) | 0 | **0** |
| **8** | **14.88 / 15.73 ms** (20.50 ms) | 12.18 / 13.60 ms (14.75 ms + 40ms 重建) | **27.42 / 28.90 ms** (38.37 ms, 走纯 RC) | 0 | **0** |
| **32** | 51.21 / 55.45 ms (61.14 ms) | **10.74 / 20.81 ms** (**19.81 ms**) | **13.57 / 22.46 ms** (**20.14 ms**, 自动激活 DC) | 29,772 | **0** |
| **128** | 110.73 / 206.23 ms (109.86 ms) | **4.15 / 5.24 ms** (**4.74 ms**) | **20.37 / 58.48 ms** (**41.12 ms**, 自动激活 DC) | 73,596 | **0** |
| **512** | 371.98 / 814.93 ms (416.80 ms) | **11.01 / 109.42 ms** (60.07 ms) | **6.91 / 114.82 ms** (**34.27 ms**, 自动激活 DC) | 323,077 | **0** |

**定量交叉阈值结论**：
- **`N <= 16`（中小规模连接）**：ConnectX-5 固件批量新建 `1 ~ 8` 条 RC QP 仅需 `3.9 ~ 15 ms`，一步直达满速 RC，避免了 `RC -> DC -> Quiesce Barrier -> RC` 二次状态跃迁及 SRQ/DCI 额外开销（`N = 1` 时纯 RC 最大应用停顿 `6.05 ms` 优于强制 DC 的 `10.70 ms`）。
- **`N > 16`（32 ~ 512+ 大规模多租户连接）**：受限于网卡固件串行 `ibv_create_qp / ibv_modify_qp` 开销（~1.7 ms/QP），纯 Verbs 直建 RC 的停顿呈 \(O(N)\) 线性增长（`32` QP 达 `51 ms`、`128` QP 达 `206 ms` p99、`512` QP 达 `815 ms` p99）；而 `DcBridgePlugin` 利用预热就绪的池化 `DCI + DCT + ibv_ah*` 实现近 \(O(1)\) 瞬时接管，在 **`128` QP 下取得 `39.4×` p99 切换加速，在 `512` QP 下将中位切换延迟从 `372 ms` 压降至 `6.9 ~ 11.0 ms`（`33.8×` 加速）、最大应用尾停顿压降 `12.2×`**，同时在后台分批无感完成全部 512 条满速 RC QP 重建。因此将默认阈值标定为 **`qp_threshold = 16`**。

![M3 Multi-QP Scale Sweep](../tests/eval/results/m3/m3_scale_sweep.png)

### 10.5 高并发流水线优化、Fence-and-Drain-Before-Replay 不变量与全栈应用实测

在完成 `HERD`、`Motor TPC-C` 与 **`Mooncake Transfer Engine` (`RaidTransport`)** 三大真实系统接入与双机 5 轮硬件压测过程中，我们进一步沉淀了两项核心核心层优化与正确性不变量：

1. **高并发单边流水线、分片 `imm_cq` 与零拷贝扩展 Verbs 路径（`LogicalQueue` + `Node`）**
   - **轻量同步、单线程扩展 Verbs CQ (`ibv_cq_ex`) 与栈上描述符**：以用户态 TTAS `FastSpinLock` 替代 `RcRouteInstance::sq_mu`、`AsyncChainState::mu` 与 `ImmCqShard::poll_mu` 上的 `pthread_mutex_t`；出入向 CQ 统一使用纯标准 `libibverbs` 的 `ibv_create_cq_ex` + `IBV_CREATE_CQ_ATTR_SINGLE_THREADED`（入向仅开启 `IBV_WC_EX_WITH_IMM`、出向 `wc_flags = 0`），通过 `ibv_start_poll / ibv_next_poll / ibv_end_poll` 原位读取硬件 CQE，彻底消除 `libmlx5` 内部 CQ 自旋锁与每次 `64 B` `ibv_wc` 结构体清零/拷贝开销；`PostSendChain` 栈上快速通道收紧至 `16` 条 WR（`< 4 KiB` 栈帧，规避编译器 `-fstack-clash-protection` 栈页探测指令）。
   - **接收端每网卡 `K` 分片 `imm_cq` 池（`ImmCqShard[nic][0..K-1]`）**：将原本每卡单一共享 `imm_cq` + 单工作线程重构为默认 `K = 4`（`NodeConfig::imm_cq_shards_per_nic`，支持 `RAID_IMM_SHARDS=1..16` 运行时消融）条独立 `8,192` 深 `ibv_cq_ex` 与独立工作线程，通过每网卡独立原子轮转计数器（`rr_seq`）均匀分配队列，彻底避免多卡轮转下的步长混叠；`ImmRouteSlot` 严格按 `alignas(64)`（`sizeof == 64`）独占缓存行以根除跨核 `pending_repost` 伪共享，并以单条 32 位原子 Release 存储一次性写入 `(time_stamp, finished=1)`；每条 RC QP 接收环加深至 `2,048`（预投递 `1,920` 条 0-SGE WR，每 `64` 条聚合敲一次 `ibv_post_recv` 门铃，`min_rnr_timer = 1`），配合 `~15 ms` 自适应 `C0` 自旋窗口（纯发起端或空闲节点自动休眠保持 **0% CPU**）。
   - **大小包分层备份**：对 `<= 64 B`（`64 KiB` L2 常驻环）与 `65..1024 B`（`1 MiB` 环）写载荷执行无条件拷贝备份，保证任意单边写（如 `HERD` RPC）在 Pre-Failure 下无需调用方额外声明即可安全重放；对 `> 1 KiB` 大块传输（如 Mooncake 4–64 KiB KV Block）保持 **100% 零拷贝**。
2. **分片感知 Fence-and-Drain-Before-Replay 跨层切换正确性不变量**
   - **竞态根因**：当主动端 `NicMonitor` 捕获本地主网口 `DOWN` 并瞬间将 `path_epoch_` 推进至 `kRdmaDc` 时，被动端可能尚未处理完对应 `ImmCqShard` 中属于旧世代 RC QP 的尾部 `WRITE_WITH_IMM` CQE；若主动端立即通过存活网卡 RDMA Read 被动端 `CompletionLog`，尾部已送达写操作会被误判为 Pre-Failure 重复重放。
   - **不变量实现**：(a) 在 `RecoverAsyncChainsLocked` 读取远端 `CompletionLog` 之前，凡存在未决异步链（`head_seq < tail_seq`），强制调用同步带外控制帧 `Node::FenceRemoteQueueEpoch(peer_id, queue_id, failed_epoch)`；(b) 对端在 `FenceLocalQueueEpoch`、`UnregisterImmRoute` 与 `~RcRouteInstance` 中先将旧 RC QP 置入 `IBV_QPS_ERR`，随后针对该路由所属 `(nic_idx, shard_idx)` 循环执行 `while (DrainImmShardOnce(nic_idx, shard_idx) > 0) {}` 直至彻底排空再退役路由槽位，严格保证「先围栏、再按分片排空全部已到达 `WRITE_WITH_IMM` 见证、最后读取日志决定重放」。

#### 三大上层系统双机 5 轮实测汇总（`10.10.1.0/24` ConnectX-5 RoCEv2）

| 上层系统与评测集 | 稳态吞吐 / 延迟（R-AID vs. 原生基线） | 物理断卡故障注入恢复表现（5 轮中位数） | 精确一次语义与数据一致性 |
| :--- | :--- | :--- | :--- |
| **`HERD` RPC & 多队列分片扩展**<br>(`tests/herd_rpc/perf/`) | 单 QP `depth=1`: **243.0 kops** (**98.7%**, `+61 ns`)；`depth=16`: **1.97 Mops** (**87.7%**)<br>16 QP (`256` 在途): **15.83–16.16 Mops** (**25 GbE 线速的 82.1%–83.8%**，较 `K=1` 提升 **380×**，P99 `20.6 µs`) | **2.73 ms** 恢复稳态（对比 `rc_rebuild` `5.12 ms` **快 1.9×**） | **3,200 / 3,200 (100%)** 恰好一次（0 重复、0 丢失） |
| **`Motor` 分布式事务 (TPC-C)**<br>(`tests/eval/results/multi/`) | 16 线程快路径：**32.69 ktps** vs `35.45 ktps` (**92.8%**, P50 `+15.7 µs`)<br>16 线程二阶段 CAS：**24.34 ktps** | 故障探测 **4.9–5.3 ms**（较传统 `1.62 s` **快 ~305×**）<br>切口后恢复 **265.8 µs**（快路径）/ **308.7 µs**（二阶段 CAS，较阻塞重建 **快 >6,100×**） | 快路径与二阶段 CAS 均 **5 / 5 (100%) `TPCC_CHECK pass=1`**（`0` 误判；Blind 出现库损坏与重复写，Native 3/3 挂死） |
| **`Mooncake Transfer Engine`**<br>(`tests/mooncake/`, `-DUSE_RAID=ON`) | 4 KiB×64 批写：**22.84 Gbps** vs `22.46 Gbps` (**101.7%**, P99 更优)<br>16/64 KiB×64 读写：**23.12–23.14 Gbps** (**99.98%–100.00% 线速**) | 持续 KV 流跨 `ens1f0` 断链最大批停顿 **9.18 ms**（对比原生双卡 Mooncake `4,963.4 ms` **快 541×**，全程 `0` 失败批次） | 全量 KV 块 **0 损坏**（精准跳过 `56` 个 Post-Failure Slice）；`submitTransferWithNotify` **320 / 320 (100%)** 送达（原生静默丢失 **68.4%**） |


