# lupine 环境变量参考（供 vgpu-manager 远程 GPU 设计使用）

> 来源：`D:\WorkSpace\GoCode\src\lupine` 源码逐处核对（含 README 已记录与代码内未记录项）。
> 用途：为 vgpu-manager 的远程 GPU 注入层、lupine-server 部署、测试与排查提供权威配置语义。
> 关联：设计文档 `docs/remote_gpu_pool_research_design.md`（§2.2 lupine 概览、§6.2.1 会话判别、§7 版本分发）。

---

## 0. 约定

- **作用域**：`client`=lupine CUDA/NVML shim（客户端进程）；`server`=`lupine_driver_server`；
  `python`=`python/lupine` 包；`deploy`=镜像/脚本的部署约定（shim 进程不读取）。
- **默认值**以代码实测为准（不只看 README）。
- 以 `LUPINE_` 开头的**编译期宏**（`LUPINE_CUDA_VERSION`、`LUPINE_RPC_*`、`LUPINE_ROUTE_*`、`LUPINE_LOG_*`
  等）**不是环境变量**，见 §4。

---

## 1. 连接与会话

### `LUPINE_SERVER`
| | |
|---|---|
| 作用域 | client（CUDA shim `client.cpp:8215` 与 NVML shim `nvml_client.cpp:104`） |
| 默认 | 无（未设置则连接失败） |
| 语义 | 逗号分隔的 `host[:port]` 端点列表（最多 16 个）。可选 `https://`（TLS，经终止代理，默认端口 443）
  或 `http://`（默认端口 14833）。设备按 server 顺序平铺成虚拟序号。连接在**首次 CUDA/NVML 初始化时**建立，
  进程内后续改动不生效。 |

**对设计的意义**：注入层（device-plugin/DRA Allocate）必须给远程 pod 设置 `LUPINE_SERVER=<gpu-node>:14833`；
多节点资源池时可用逗号列表。

### `LUPINE_PORT`
| | |
|---|---|
| 作用域 | server（`server.cpp:545`） |
| 默认 | `14833` |
| 语义 | server 监听端口。值须为 1–65535（非法直接退出，防 atoi 回退到 0）。绑定 `INADDR_ANY`。 |

### `LUPINE_SESSION`（lupine ≤ v2.1 的客户端读取）
| | |
|---|---|
| 作用域 | client（`h2.cpp:711`）→ server（`h2.cpp:525, 850-857`） |
| 默认 | 无（连接不携带会话头） |
| 语义 | 稳定的连接标识。客户端作为 HTTP/2 请求头 `x-lupine-session` 发送；server 每连接解析进各自 transport 的
  `session_id`，子进程经 `rpc_http2_session_id(&conn)` 读取。**目前 lupine 仅用于 checkpoint 恢复**
  （`server.cpp:421-429`），不参与任何记账/过滤。 |
| 版本 | lupine v2.2 起（上游 #1182）客户端**不再读取**本变量，改读 `LUPINE_WORKLOAD_ID`（见下）。 |

**对设计的意义（核心）**：这是方案 C 的**容器判别基础**——注入层给容器所有进程设同一会话令牌，
server 子进程据此派生 `VGPU_CONFIG_PATH`（设计 §6.2.1）。**session id 客户端可控，必须消毒 + 控制面签发令牌 + fail-closed。**

**vgpu-manager 的做法**：同一个会话令牌**同时注入 `LUPINE_SESSION` 和 `LUPINE_WORKLOAD_ID`**（device-plugin
Allocate、DRA CDI、DRA NRI 三条路径一致），两个变量都长期保留：旧 shim 读前者，新 shim 读后者。会话目录仍以令牌命名，
agent SessionStore、监控采集、library 的 C 逻辑都不变。

### `LUPINE_WORKLOAD_ID`（lupine ≥ v2.2 的客户端读取）
| | |
|---|---|
| 作用域 | client（`transport.cpp:798-804`）→ server（请求头 `x-lupine-workload-id`，`h2.cpp:548`）；另被监控读取（`monitor_client.cpp:114`） |
| 默认 | 未设置时回退为本机 `/proc/sys/kernel/random/boot_id`（同机所有进程、所有容器共用同一个值） |
| 语义 | 连接的工作负载标识。客户端作为请求头 `x-lupine-workload-id` 发送；server 把它作为 checkpoint provider 的
  `restore(connection_id)` 参数（即 `library/src/checkpoint_provider.c` 收到的会话 id）；**同时**作为 `/metrics` 的
  `client_id` 标签值（未设置时 `client_id` 是进程号）。经隧道连接时也写进 CONNECT 请求头（`transport.cpp:350-352`）。
  须为合法 UTF-8、≤ 256 字节、无控制字符和首尾空格，非法值被忽略。 |

**对设计的意义**：远程 pod 若**只有** `LUPINE_SESSION`（例如 v2.2 之前创建的 pod 换上了新 shim），新 shim 会发出 boot_id。
provider 的 `restore()` 先幂等建出以 boot_id 命名的会话目录，再因目录里没有配额（`apply_visible_devices()` 读不到
`vgpu.config`）拒绝连接（fail-closed）。这个空目录没有 owner 标记，agent 的周期 GC 会把它当作不完整会话删掉，但客户端
每次重连都会再建出来。因此必须注入本变量；取值与 `LUPINE_SESSION` 相同（见上）。

### `LUPINE_CHECKPOINT_LIBRARY`
| | |
|---|---|
| 作用域 | server（`server_checkpoint.cpp:80`） |
| 默认 | `liblupinecr.so.0` → `liblupinecr.so`（找不到则 checkpoint 禁用，server 正常排空退出） |
| 语义 | 覆盖 checkpoint provider 库路径。provider 是实现 `lupine_checkpoint_provider_v1`（`checkpoint_provider.h`，
  符号 `lupinecr_get_lupine_provider_v1`）的外部插件，lupine 仅 `dlopen` 它（`server_checkpoint.cpp:78-126`）。 |
| 制品 | **lupine 仓库不构建、不发布 `liblupinecr` 编译制品**（CI workflow 均无此产出；`CMakeLists.txt:251-257`
  只把 `test/test_checkpoint_provider.c` 编成测试用的 no-op provider）。需要 checkpoint 能力的部署方须**自研/自建**
  provider 并放到 `LD_LIBRARY_PATH` 或经本变量指定。 |

---

## 2. 路由与本地 GPU

### `LUPINE_DISABLE_LOCAL`
| | |
|---|---|
| 作用域 | client（`client.cpp:651`） |
| 默认 | 未设置 = 启用本地 GPU（若检测到真 libcuda 则加入设备表，且排在远程之前） |
| 语义 | 置为任意非 `0`/`false`/`no` 值即**禁用本地 GPU 探测**，设备表只含远程设备。 |
| 语义细节 | 由 `lupine_env_enabled` 判定（`client.cpp:641-645`）。 |

**对设计的意义（关键）**：**所有远程验收/生产客户端必须设 `LUPINE_DISABLE_LOCAL=1`**。否则同机/有 GPU 的客户端
会把设备 0 路由到本地（`routing.cpp:226-244`），CUDA 调用根本不经过 server（设计 §4.3.2 实测教训）。

### `LUPINE_REAL_LIBCUDA`
| | |
|---|---|
| 作用域 | client（`client.cpp:654`） |
| 默认 | 依次尝试 `/usr/lib/x86_64-linux-gnu/libcuda.so.1`、aarch64 变体、`/usr/lib64/libcuda.so.1`、
  `/usr/lib/wsl/lib/libcuda.so.1` |
| 语义 | 覆盖"本地真 libcuda"路径，供 lupine-client 探测本地 GPU / 本地路由用。vgpu-manager 纯远程场景通常不设。 |

### `LUPINE_DRIVER_VERSION_OVERRIDE`
| | |
|---|---|
| 作用域 | client（codegen `gen_client.cpp:97, 112`） |
| 默认 | 无（返回 server 真驱动版本） |
| 语义 | 若设置，`cuDriverGetVersion` 返回 `atoi(value)`，覆盖 server 驱动版本。用于蒙混 cudart 的最小驱动版本校验。 |
| 风险 | 伪造版本可能让 cudart 走不存在的 API 路径，慎用。 |

---

## 3. 符号面 / 日志 / 统计 / Python

### 符号面（默认值以代码为准）

| 变量 | 默认 | 语义 | 位置 |
|---|---|---|---|
| `LUPINE_STUB_MISSING` | **启用**（未设置即启用；设 `0` 才禁用） | `dlsym` 遇到未知 `cu*` 时返回生成的报错 stub 而非 NULL | `client.cpp:160-166` |
| `LUPINE_STUB_PRIVATE_EXPORTS` | 禁用（需显式设非 `0`） | 启用 stub 私有导出仿真 | `client.cpp:2608-2614` |
| `LUPINE_REMOTE_PRIVATE_EXPORTS` | **启用**（设 `0` 才禁用） | 启用远程私有导出表 | `client.cpp:2616-2622` |
| `LUPINE_PRIVATE_EXPORT_TABLES` | 无 | 逗号分隔 `uuid:tableid`，配置私有导出表映射 | `client.cpp:2860-2874` |

> 这组变量面向 `cuGetExportTable` 等私有/调试面，vgpu-manager 场景保持默认即可。

### 日志 / 调试

| 变量 | 默认 | 语义 | 位置 |
|---|---|---|---|
| `LUPINE_LOG_LEVEL` | `debug` | `none`/`0`、`error`/`1`、`debug`/`2`；控制 `LUPINE_LOG_ERROR/DEBUG`（stderr） | `lupine_log.h:22` |
| `LUPINE_TRACE` | 关 | `0`/空=关；`1`=stdout；`2`=stderr；其他非空=文件路径（追加）。**client/server 共用**；`LUPINE_SERVER_TRACE` 已废弃 | `lupine_log.h:44` |
| `LUPINE_DEBUG` | 关 | 启用 HTTP/2 层调试；trace 开启时自动启用 | `h2.cpp:430-435` |

### 统计

| 变量 | 默认 | 语义 | 位置 |
|---|---|---|---|
| `LUPINE_RPC_STATS` | 无 | 设置后把每 RPC op 的 `op<TAB>count<TAB>wait_ns` dump 到该文件 | `rpc.cpp:362-380` |

### Python 适配器（可选）

| 变量 | 默认 | 语义 | 位置 |
|---|---|---|---|
| `LUPINE_LIBCUDA` | 仓库内 `../build/libcuda.so.1` | `lupine.connect()` 用 `ctypes.CDLL` 提前加载的 shim 路径 | `python/lupine/__init__.py:95` |
| `LUPINE_LIB` | `/opt/lupine/lib/libcuda.so.1`（镜像内） | **部署约定**，供镜像/test 脚本引用 shim 路径；C shim 进程本身不读取 | `Dockerfile:118-119`、`local.sh:220` 等 |

---

## 4. 易混淆项：编译期宏 ≠ 环境变量

以下以 `LUPINE_` 开头但**不是环境变量**，勿在部署时设置：

- `LUPINE_CUDA_VERSION`（编译期注入的 CUDA 版本，作为 `x-lupine-cuda-version` 响应头发给客户端）
- `LUPINE_RPC_*`（RPC op id，CRC32 哈希）
- `LUPINE_ROUTE_LOCAL/REMOTE/INVALID/UNKNOWN_DEVICE`（路由枚举）
- `LUPINE_LOG_LEVEL_NONE/ERROR/DEBUG`、`LUPINE_LOG_AT` 等（日志枚举/宏）
- `LUPINE_COMPRESS_BLOCK_BYTES`、`LUPINE_EVENT_QUERY_BATCH_MAX`、`LUPINE_DEVICE_SNAPSHOT_NAME_BYTES` 等（常量）

---

## 5. 对 vgpu-manager 远程 GPU 设计的使用矩阵

| 设计环节 | 需要设置/依赖的变量 | 说明 |
|---|---|---|
| 客户端注入（DRA/device-plugin Allocate） | `LUPINE_SERVER`、`LUPINE_SESSION` + `LUPINE_WORKLOAD_ID`（同值）、`LUPINE_DISABLE_LOCAL=1` | 缺一不可：连哪、是谁（新旧 shim 各读一个）、强制远程 |
| 容器判别（方案 C §6.2.1） | `LUPINE_WORKLOAD_ID`（v2.2+）/ `LUPINE_SESSION`（≤ v2.1） | server 子进程据其派生 `VGPU_CONFIG_PATH`；消毒+令牌+fail-closed |
| server 部署（GPU 节点） | `LUPINE_PORT` | 默认 14833，节点网络放行 |
| 验收测试（§4.3.2） | `LUPINE_DISABLE_LOCAL=1` | 无 GPU 客户端或强制远程，否则远程路径不执行 |
| cudart 版本校验兜底 | `LUPINE_DRIVER_VERSION_OVERRIDE`（慎用） | 一般依赖 server 驱动版本 ≥ pod cudart（§7.2） |
| 排查/性能 | `LUPINE_TRACE=2`、`LUPINE_LOG_LEVEL=debug`、`LUPINE_RPC_STATS=<file>` | 追踪链路、RPC 耗时 |
| 混合本地+远程 | `LUPINE_REAL_LIBCUDA`、不设 `LUPINE_DISABLE_LOCAL` | 设备表本地在前、远程在后 |
| checkpoint（不用） | `LUPINE_CHECKPOINT_LIBRARY` | vgpu-manager 不依赖 checkpoint |

> 注：会话令牌（`LUPINE_SESSION`/`LUPINE_WORKLOAD_ID` 的值）在我们设计中应由**控制面签发不可预测令牌**（设计 §6.2.1），
> 而非裸 pod UID，因为 lupine 对 session id 完全不做校验。v2.2 起令牌会出现在 `/metrics` 上，见 §6.4。

---

## 6. lupine v2.2 适配与运维须知

lupine v2.2.1 有两处上游变更影响 vgpu-manager：#1182（客户端改读 `LUPINE_WORKLOAD_ID`，见 §1）与 #1187
（lupine-server 不再内嵌、下发客户端 bundle，`/.well-known/lupine/client/v1/<platform>` 与
`LUPINE_CLIENT_ETAG`/`LUPINE_CLIENT_PLATFORM` 的 426 构建校验一并删除）。vgpu-manager 已删除整条 bundle 链路
（agent 的 `FetchClientBundle`、插件侧下载/安装/etag 比对、`--ignore-client-shim-etag` 参数）。

### 6.1 client 制品：init 容器预置是必需的

- client shim 只能由消费节点（DRA 模式下 GPU 节点本机消费也算）上的 **init 容器预置**到
  `<manager-dir>/driver/<CUDA 版本>/`；插件不再下载。没有满足条件的版本目录时，NodePrepare / Allocate 失败并由 kubelet 重试。
- 选版规则不变：取 **≤ min(节点驱动 CUDA 上限, server 构建 CUDA 版本)** 的最高版本目录（`StageClientArtifact`）。
- **client 与 server 镜像必须来自同一个 lupine release。** 426 校验已经没有了，版本不一致不会在建连时被拒绝，
  只会表现为运行时错误（未知 RPC、协议解析失败等）。升级时两边一起换 tag。

### 6.2 遗留文件的手动清理

旧版本的 bundle 下载会在节点 artifacts 目录（默认 `/etc/vgpu-manager/driver/`）留下以下内容，现在没有任何程序会清理：

| 遗留物 | 来源 | 是否影响选版 | 处理 |
|---|---|---|---|
| `.stale-<版本>-<时间戳>/` | bundle 替换旧版本目录时挪开保留（给仍在使用的 pod） | 否（名字不是版本号） | 确认没有 pod 再挂载后删除 |
| `.install-<版本>-*/` | 安装中途进程退出留下的临时目录 | 否 | 直接删除 |
| `.bundle-*.zip` | 下载中途进程退出留下的临时文件 | 否 | 直接删除 |
| 版本目录里的 `.etag` 文件 | 标记该目录是 bundle 安装的 | 文件本身否 | **见下方警告，不能只删文件** |

> **警告：带 `.etag` 的版本目录必须整个删除。** 这类目录是旧版自动下载装的，以 server 的完整 CUDA 版本命名
> （例如 `13.3.73/`），内容是**旧 server 内嵌的 client**。它的版本号通常高于 init 容器预置的目录（例如 `13.3.1/`），
> 若参与选版会压过后者；server 升到 v2.2.x 后这份 client 与新 server 协议不兼容。
> 插件现在会**跳过**带 `.etag` 的版本目录（不参与选版），并对每个这样的目录在每个插件进程里打一次 Warning
> （含该目录在插件容器内和节点上的完整路径）；如果节点上只剩这类目录，NodePrepare / Allocate 按"没有可用版本"失败，
> 错误信息里会列出被跳过的目录。这只是兼容升级用的保护（代码里带 TODO，所有节点清理完后会删除），**仍要求手动删除**。
> init 容器只管理自己预置的版本目录，不会替换它。

检查与清理：在每个消费节点上执行（DRA 模式下也包括 GPU 节点）。前提是本节点已经没有远程 pod，按 §6.3 的升级顺序
执行时自然满足。

```bash
DIR=/etc/vgpu-manager/driver           # 以部署里 manager 目录下的 driver/ 为准
# 列出遗留物
ls -d "$DIR"/.stale-* "$DIR"/.install-* "$DIR"/.bundle-*.zip 2>/dev/null
ls "$DIR"/*/.etag 2>/dev/null          # 每一行对应一个由 bundle 安装的版本目录
# 清理
rm -rf "$DIR"/.stale-* "$DIR"/.install-* "$DIR"/.bundle-*.zip
for f in "$DIR"/*/.etag; do [ -e "$f" ] && rm -rf "$(dirname "$f")"; done
```

删除 bundle 安装的版本目录后，确保 init 容器预置了覆盖所需 CUDA 上限的版本（必要时重启 DaemonSet 让 init 容器重跑）。

### 6.3 升级须知：server 升到 v2.2.x 时所有远程 pod 必须重建

- 新旧 lupine 协议不兼容；且升级前创建的 pod 只注入了 `LUPINE_SESSION`，换上新 shim 后读不到 `LUPINE_WORKLOAD_ID`，
  会发 boot_id 而被 fail-closed 拒绝（见 §1）。
- 顺序：停掉/删除所有远程 pod → 同 release 升级 server 镜像与 client 制品镜像、升级 vgpu-manager → 按 §6.2 清理节点 →
  重建远程 pod。
- `--ignore-client-shim-etag` 参数（两个插件）与 `IGNORE_CLIENT_SHIM_ETAG` 环境变量已直接删除，没有弃用期：命令行里仍传
  该参数会让插件因未知参数启动失败（有意为之，升级前从 DaemonSet 的 args 里删掉）；环境变量则只是不再被读取。
- 旧版 NRI 模式留在 claim 上的 `claim-prepare` 令牌注解不需要处理：它只用于下载授权，从未物化会话，随 NodeUnprepare
  与其他会话注解一起清理。旧节点注解里的 `bundleEtag` 字段会被忽略。

### 6.4 已知安全风险（有意接受）

- lupine 把 `LUPINE_WORKLOAD_ID` 同时作为 `/metrics`（与数据面同在 14833 端口，**无鉴权**）的 `client_id` 标签。
  vgpu-manager 注入的值就是会话令牌，因此**令牌会被公开**：能访问该端口的人都能读到同一台 server 上所有会话的令牌。
- 后果：同一台 server 上的租户可以冒用别人的会话——白用对方的 GPU 和配额、污染对方的记账；但**读不到**对方的数据
  （每条连接是独立子进程、独立 CUDA 上下文）。
- 这是权衡后**有意接受**的风险，代码中不做缓解。
- 待办：收紧 14833 端口的 NetworkPolicy（目前对消费方放行整个端口，`/metrics` 与数据面无法按路径区分）。

### 6.5 每次同步上游 lupine 的检查项

`workload_id` 在我们的部署里就是会话令牌。每次同步 lupine，都要检查它有没有被暴露到新的地方，至少包括：

- 日志（server/client 的 `LUPINE_LOG_*`、`LUPINE_TRACE` 输出）；
- CONNECT 隧道请求头（v2.2.1 已经会写入 `x-lupine-workload-id`，`transport.cpp:350-352`，经代理时代理可见）；
- tracing / 新增的监控指标或标签、状态接口；
- 其他新增的 HTTP 端点或响应头。

发现新的暴露面时，更新本节与 §6.4 的风险描述。
