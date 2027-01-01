# Probes

## CUDA Library 显存准入验收

在独占的 Linux 单卡测试环境中配置 1024 MiB 限额并关闭超售。需要完整的 CUDA 开发环境（含 /usr/local/cuda）、NVML 进程显存采样、CMake、C 编译器、Python 3 和 readelf。确保临时目录有空间容纳源码副本及构建产物。在仓库根目录执行以下命令。

```bash
bash library/test/probes/run_library_acceptance.sh
```

脚本从当前源码构建，逐组检查退出状态和不同通过记录的数量。全部成功时输出 `PASS library acceptance cases=188`。此矩阵的预期值来自 GTX 1050 Ti、580.196.07。其他硬件或驱动需要重新验证驻留时机和粒度。以下各节还保留了早期实验及其失败结果，不能用早期实验的退出码代替本矩阵的通过结果。

| 入口 | 组数 | 核对项 |
|---|---:|---|
| growth、cold | 8 + 28 | 原生及受限加载，冷查询、预算拒绝和恢复。cold 还会校验生成的 CUBIN 样本 |
| first | 13 | 插入同步点，保留 PTX 预测，覆盖首次访问、单输出、多变量和 EAGER |
| pool-overlap、load-overlap | 29 + 8 | 临时构建关闭内存 PTX 预测，分别隔离成本学习及 EAGER 返回后复核的交错 |
| completion | 12 | 原生与受限各 6 组，检查释放完成和保留 backing 的区别 |
| 普通及 PTSZ 异步分配 | 90 | 三种池各跑原生 8 组、受限 7 组，undo 只跑原生 |

### 生产行为和限制

- EAGER 加载后按设备复核。拒绝且卸载成功才清空句柄并返回显存不足。卸载失败时保留可用句柄并记录警告。原生加载过程中的瞬时峰值、缺少卸载入口及捕获期间跳过复核的路径没有硬上限保证。
- LAZY 首次访问按库和设备保存成本，按库和 context 记录驻留。能解析归属的 cuLibraryGetGlobal、cuLibraryGetModule、cuKernelGetFunction 和 cuKernelGetParamInfo 共用准入检查。已驻留的 context 不再预扣。学习值用于判断是否放行，实际用量仍来自采样。
- 提前预测要求驱动 API 13000、SM 6.1、2 MiB 最小分配粒度、LAZY 模式、无加载选项、当前设备加载前后用量相同。PTX 文本短于 16 KiB，含全局变量且排除 managed。文件使用封存快照。预算来自驱动链接或受支持的文件 CUBIN 中的 .nv.global 和 .nv.global.init，每节最多 256 MiB。合计不超过一粒度时取一粒度，否则分别向上取整后相加。此公式是实测模型。
- 无长度的内存 CUBIN、不支持的布局或预测失败时，首次物化可能在学习到成本之前超额。进程用量、设备用量和驱动可用量同时滞后，或窗口内有未跟踪的等量变化时，差值无法证明归属。辅助驱动调用还可能影响异步错误的报告时机。
- 异步释放已入队时，same 和 wait 即使原生可复用也可能被保守拒绝。只有实际回收且重新采样确认后才计入可用额度。避免按入队字节提前退款。

### 模块与数据加载模式对照

`bash library/test/probes/run_library_data_modes.sh /绝对路径/libvgpu-control.so` 在单 GPU、1024 MiB、禁用超售的环境中使用未插桩动态库，每个组合启动独立进程。交叉设置 `CUDA_MODULE_LOADING` 和 `CUDA_MODULE_DATA_LOADING`，分别输出驱动报告的模式、加载及两个 context 首次解析并写入后的可用量降幅、卸载后的差额，单位为字节。模式值 1 为 EAGER，2 为 LAZY。驱动可能忽略不支持的环境变量，不能仅凭配置值认定物理驻留时机。

### 多变量及 EAGER 对照

`run_library_first_global.sh` 的 `multi` 组在 128 MiB 变量外增加一个 64 MiB 变量，分别报告第一次和第二次查询的可用量变化。`eager` 组要求已经驻留的第二个 context 在剩余额度较低时仍可正常查询。

### LAZY 变量大小查询与驻留成本

`run_library_first_global.sh` 还覆盖两种可空输出。`pointer-only` 在首次学习时省略大小输出，并在窗口内回收同等容量的池。`size-only` 在首次紧配额查询时省略地址输出，读取查询后的可用量后再解析地址并写入。退出 2 表示有超额放行，不能当成通过。

在 GTX 1050 Ti 上，将成功查询的符号大小无条件作为新 context 的成本下限，会误拒 EAGER 已驻留的对象。该方案不适合直接启用。

### LAZY Library 首次全局变量访问

在单卡、1024 MiB、关闭超售的隔离环境运行 `bash library/test/probes/run_library_first_global.sh`。脚本编译临时库，在 `cuLibraryGetGlobal` 原生调用返回后、用量复采前，等待另一 context 完成释放。`learned` 正常学习，`fresh` 未学习，`release` 释放 128 MiB 普通分配，`trim` 和 `partial` 分别回收 128 MiB、96 MiB 池驻留。每组独立进程，剩约 64 MiB 时请求 128 MiB 全局变量。

返回 0 表示全部拒绝超额访问，2 表示至少一组仍可写入完整变量，1 表示夹具异常。检查拒绝时输出清零、释放填充后重试、原 context 标记及卸载后额度恢复。该脚本用于复现问题，不能把退出 2 当成通过。

### Linux CUDA Library 配额回归

在已隔离且仅暴露一张 GPU 的环境中设置显存限额、关闭超售，执行 `bash library/test/probes/run_library_growth.sh /绝对路径/libvgpu-control.so`。脚本复用 `probe_library_residency.c`，每组单独启动进程，覆盖 EAGER 和 LAZY、内存和文件入口、原生和受限环境。受限组分别传入 `quota` 与 `lazy-quota`。任何跳过、超时或失败均使脚本返回非零。脚本不修改系统配置，原生组不预加载控制库。

### 加载回滚与异步池交错

在单卡 1024 MiB、非超售的隔离环境执行 `bash library/test/probes/run_library_first_global.sh --load-overlap`。临时构建在原生加载成功后、按设备复核额度前插入同步点。两个 context 属于同一进程，另一个线程执行独立分配或回收已同步且仍保留 backing 的显式池。GTX 1050 Ti、580.196.07、EAGER 模式下，Module 在当前 context 驻留 128 MiB，Library 在两个 context 共驻留 256 MiB。

分配组按 2 MiB 向下对齐填充量。加载后余量为 160 至不足 162 MiB 时，另一 context 申请 128 MiB 应成功，卸载只退加载占用。余量为 64 至不足 66 MiB 时，申请应被拒，卸载后重试应成功。两组均核对当前 context、实际余量和最终恢复值。下表为池回收组。

| 场景 | 池回收 | 预期 |
|---|---:|---|
| load-module-equal | 128 MiB | 放行，余量不变 |
| load-library-equal | 256 MiB | 放行，余量不变 |
| load-module-partial | 32 MiB | 拒绝，回滚后余量增加 32 MiB |
| load-library-partial | 160 MiB | 拒绝，回滚后余量增加 160 MiB |

四组初始余量约 64 MiB，同时断言当前 context 未切换、回调只执行一次和卸载后回收。部分回收组还要求拒绝后句柄为空，移除填充后可立即重试。完整采样下旧版和新版均应通过。

`test_driver_growth_limit` 的 `load_sample_failures` 对四个 Module 和两个 Library 加载入口分别注入十组状态。加载前失样不等于零用量。若加载后持锁且完整的额度视图确认能够容纳，保留成功结果。超额时只有完整的前后视图能证明未增长。持锁失败或复采仍无法确认时尝试卸载；原生卸载失败保留活句柄。该判断针对已映射且受限的设备，未改变其他驱动增长入口。

加载后回滚不能消除驱动调用中的短时峰值，进程级视图也不能独立区分同时加载的各个 context。无可用卸载入口、捕获期间跳过的 Library 加载、驱动未报告的设备和未命中预算预测的 LAZY 首次驻留，均不具备严格的事前限额保证。

`probe_library_context_windows.ps1` 先在 A 调用 `cuLibraryGetModule`，再通过 Library 与 Module 两种入口查询同一全局变量。检查每个 context 内的地址和长度一致，销毁并替换 B 后再次检查 A 的数据。

`probe_library_context_windows.ps1` 默认在四个独立进程中运行 EAGER/LAZY 和第二个 context 预建/后建的组合。单独运行后建场景可指定 `-Mode LAZY -LateContext`。在共享 Library 仍有效时销毁并重建 context B，断言 A 的全局变量地址与标记保持不变，替代 context 可独立写入。创建 context 本身可能消耗显存，不能把创建阶段的全部变化归给 Library。

### Library 多上下文与配额对照

运行 `probe_library_context_windows.ps1`，在同一设备的两个存活 context 中使用同一 Library，按 EAGER 和 LAZY 分进程执行。检查缺失符号返回 `CUDA_ERROR_NOT_FOUND` 后仍可访问原符号，重查地址保持稳定，两个 context 的写入标记互不影响。可用显存只用于观察阶段变化，原生符号查找失败与配额拒绝是两种独立场景。

### CUDA Library 与 Module 驻留对照

Windows 原生对照使用 `probe_library_growth_windows.ps1`。独立进程分别验证 EAGER 和 LAZY，加载同一份含 128 MiB 全局变量的 PTX。输出的五次可用显存采样依次位于加载前、加载后、获取全局变量后、写入同步后和卸载同步后。设备级可用量受并发活动影响，不能用于认定进程归属或限额是否有效。

Checks too slow or too dependent on the machine for `run_all_tests.sh`, which never
runs them. `make test-probes` builds and runs them; they need a GPU, take several
minutes, and on a bare host need root for the reclaim probe's pid list.

The results these were written for are in `docs/library_graph_memory_accounting.md`
(6.5 to 6.15).

| Probe | Question | Passes when |
|---|---|---|
| `probe_churn` | Does each graph cost, capture, pool and held-block table entry get reclaimed, or does a table grow for as long as the process runs? | The `table stats` line the library logs at exit (`LOGGER_LEVEL=4`) shows the expected capacity and count; `run_probes.sh` holds them |
| `probe_fork` | Do the hooks survive a fork while other threads change and grow the tables? | No child hangs or crashes |
| `probe_reclaim` | When the driver gives idle graph-pool pages back under memory pressure from another tenant, is the relaunch still checked? | The relaunch is refused. Skips if the driver did not reclaim |
| `probe_capture_apis` | Which stream queries does a capture survive on this driver? Run it on a new driver: the library's rule of never asking during a capture rests on this. Runs on one device too, with a second context | Prints the table; fails if a query that must be safe breaks a capture, or if the library changes any line of it |
| `probe_graph_throttle` | Is every graph charged to the core limit, however many live, while the table grows under load? | Read the rates: all about equal and far below the rate without the library |
| `probe_launch_device` | Is a graph launch charged to the exec's device with another device current, also after an update there? Do the gap events stay in their context, and does such a launch count as activity on its device? | Checked: no rate above 3x the first, a launch after an idle gap waits out its duty cycle, one right after a launch from the other device does not. Run with both limits at 100 for the rate to compare with |
| `probe_explicit_pool_device` | Do an explicit pool and a VMM allocation on CUDA device 1 use its quota when the stream and current context are on device 0? | Each allocation reports device 1, succeeds with only device 0 squeezed, and gets an OOM with only device 1 squeezed |
| `probe_green_ctx_quota` | Does green context creation respect 16 MiB of quota headroom? | The old library allows creation and clamps headroom to zero; the fixed library returns OOM with a null handle, unchanged current context and headroom, and succeeds after freeing the filler |
| `probe_async_pool_quota{,_ptsz}` | Which ordinary async allocations reuse backing, and can an enqueued allocation be undone on a blocked stream? | Samples pool counters and headroom around reuse, required growth, capture, and concurrent submissions; `undo` demonstrates retained backing after async free and trim |
| `probe_library_residency` | At which API boundaries does a CUDA library allocate and release memory? | Prints samples for EAGER and LAZY. Use `file` for `cuLibraryLoadFromFile` or `split` for two GPUs. With preload, one visible GPU and EAGER mode, `quota` checks rejection, unchanged current context, recovered headroom and successful retry. Set `VGPU_PROBE_LIBRARY_GETPROC=1` to cover procedure lookup |
| `probe_array_residency` | How much device memory do narrow and tall CUDA arrays commit? | Prints residency before and after destruction. With `quota`, requires OOM and restored headroom, then checks that retry succeeds after releasing the filler. Select `3d-api` for `cuArray3DCreate` or `mipmap` for an eight-level mip chain |
| `probe_launch_stack_quota` | When does a large local frame increase the context stack? | Run with EAGER and LAZY. `preflight` measures an explicit raise and restore. `graph` samples capture, instantiate, upload and launch, and `graph-foreign` instantiates with another context current. With preload, `graph-quota` and `graph-foreign-quota` check OOM, cleared exec, restored stack and headroom, and correct output after retry. `quota` checks ordinary launch admission and retry. |
| `probe_graph_conditional` | Do conditional nodes and their body graphs exist on this driver, when do their kernels grow the stack, and does admission cover every body? | Ample runs verify outputs and stack growth at instantiate for `if`, `ifelse`, `switch`, `while`, nested conditionals, child graphs, captured bodies, and `destroy-node`/`destroy-graph`/`destroy-stress`/`restrict`; `v2` selects `cuGraphAddNode_v2`. Under preload, `tight` refuses with OOM before any growth, leaves outputs zero and stack/headroom unchanged, then succeeds with correct outputs and a restorable stack after the filler is freed |
| `probe_graph_stack_owner` | Do graphs whose kernel or child context ownership is null, implicit, or in another context extend the right stack? | Ample runs print the resolved context and match native output; with preload, `tight` refuses before materialization, keeps the other context's stack unchanged, and succeeds with correct outputs after the filler is freed for `kern-null`, `func-ctx-null`, `kern-ctx`, `graph-move`, `graph-clone` and `cond-cross` |
| `probe_pool_reuse` | How the graph pool reuses memory inside a graph and across graphs, and whether the library's checks agree. Run by hand, with and without the library: see 6.14 and 6.15 for the commands and the known refusals | Prints; `recapture` returns 1 when the second capture is refused. `model N` and `dagmodel N` compare `include/graph_pool_sim.h` with the driver, on one dependency line and on random graphs |
| `run_session_probes.sh` | Do two processes share a quota in one remote session or one local container, and do separate remote sessions stay isolated? | Native allocations succeed. Preloaded workers see the expected shared or separate quota, refuse with OOM without changing the output pointer or headroom, and succeed after freeing space. Remote setup errors exit 1 with the matching FATAL message |
| `torch_pool_reuse.py` | The same two questions with real torch graphs, on the `cudaMallocAsync` backend | Prints |
| `torch_many_graphs.py` | Real `CUDAGraph` objects at the number vLLM's piecewise mode keeps | Completes, and `table stats` shows the cost table empty |

Interpreting `table stats`: capacity never shrinks, so it reads as the high-water mark.
A count above what the application holds is a leak. Two counts that look like leaks
and are not, because the application really does hold them: pools created and not
destroyed, which survive a device reset; and execs instantiated under one context from
a graph made under another, which belong to the first and survive the second.

Run `probe_library_residency lazy-quota` under preload with one visible GPU
and `CUDA_MODULE_LOADING=LAZY`. Add `file` to exercise file loading. The
probe checks that a second context cannot exceed quota on its first function
lookup, that the first context's function still runs, and that retry works
after releasing the filler. The current library reproduces the quota failure.

To run the driver-API GPU tests against an instrumented library, see
`make test-gpu-sanitize`.

Run `probe_green_ctx_quota native|old|fixed direct|proc|proc-v1` on one visible GPU
with CUDA 12.4 or newer. Use no preload for `native`, and the corresponding
library with a 1024 MiB memory limit and no overselling for `old`/`fixed`.
`proc` uses the five-argument resolver; `proc-v1` uses the four-argument ABI.
The native control uses a 961 MiB filler and reports physical free memory;
the preload runs fill the configured quota until exactly 16 MiB remains.
Run each case in a fresh process; unsupported SM resource queries exit 77.

Run `probe_async_pool_quota{,_ptsz} default|explicit|current idle|live|same|wait|independent|capture|race|undo`.
The `current` case installs a private pool, calls ordinary async allocation,
and verifies the original pool is restored before destroying the private pool.
Without preload it checks the driver's reuse/growth behavior; with preload,
use a 1024 MiB quota without overselling. The probe targets 34 MiB of quota room
after rounding the filler down to the device granularity. It verifies a 64 MiB
increase in pool backing, an equal drop in headroom and less than one block
remaining. Under preload, `idle` must succeed and exactly one `race` submission
must succeed without increasing the pool high-water mark or reducing headroom.
Pending frees in `same` and `wait` still trigger conservative OOMs. `undo`
runs natively only. Each invocation uses a fresh process and trims after
synchronizing; a timeout around the process detects accidental synchronization
while the host callback deliberately blocks its stream.

Run `probe_explicit_pool_device` directly from the build's `test/probes`
directory under `LD_PRELOAD=libvgpu-control.so` in an isolated configuration
with each GPU's quota below its physical free memory. Set different quotas
with `CUDA_MEM_LIMIT_0` and `CUDA_MEM_LIMIT_1` when creating the configuration
from the environment. Repeat after reversing CUDA's visible device order.

### Single-GPU Python and fork controls

With one visible GPU, run a native checksum for each installed framework before
running it under preload. Use the same Python environment for both commands:

```bash
env -u LD_PRELOAD python3 library/test/probes/probe_python_gpu.py torch
env LD_PRELOAD="$b/libvgpu-control.so" python3 library/test/probes/probe_python_gpu.py torch
```

Replace `torch` with `tensorflow`, `cupy` or `mxnet` as needed. A pass requires
device 0 and a synchronized checksum of 16777216. An import or native CUDA
failure blocks the corresponding preload check.

Run `probe_cuda_fork_control` with `child-first`, `initialized` and `fork-exec`
in separate native processes; then repeat with `LD_PRELOAD` under the usual
single-GPU quota environment. Each successful CUDA path copies back 42.
`initialized` reports exit 77 if the child's `cudaDeviceReset` returns a CUDA
initialization error. The initialized-parent inheritance assertions remain in
`test_fork_inherit`.

### Real lupine RPC quota probe

On a single-GPU Podman host with NVIDIA CDI, CUDA headers and the matching
12.9.1 static lupine images, run:

```bash
bash library/test/probes/run_rpc_quota_probe.sh \
  "$cuda_build" "$rockylinux8_build/libvgpu-control.so" "$gpu_uuid"
```

Use a CUDA build containing `vgpu-session-config` and a control library built
against the server image's glibc baseline (for example, build the library in
the project base image with glibc 2.28). The server uses host PIDs and its CDI
driver directory in `LD_LIBRARY_PATH`. The client has no GPU device or local
driver and links to the matching shim. The probe requires both 512 and 768 MiB
quotas to reject a 96 MiB request with 64 MiB left, then retry, read back 42,
and restore headroom. It checks a live session PID and disconnect cleanup,
then separately checks missing-session rejection at `cuInit` and in server logs.

### Dual-GPU acceptance

Build with `BUILD_TESTS=ON` and `BUILD_VULKAN_LAYER=ON`, including the CUDA
probes (`nvcc` on `PATH` or under `CUDA_HOME`). Install the NVIDIA Vulkan ICD
and a Vulkan loader with `VK_ADD_LAYER_PATH` support. Select two distinct GPUs
with at least 3277 MiB of free physical memory each. Record the model, UUID,
compute capability and available memory of both GPUs before selecting a driver
and CUDA toolkit. For final acceptance, build with CUDA 13.4+ headers, leave the
host PID namespace visible and run the combined entry point:

```bash
sudo env CUDA_HOME=/usr/local/cuda-13.4 bash \
  library/build/test/probes/run_dual_gpu_acceptance.sh library/build "$gpu_uuid_a" "$gpu_uuid_b"
```

The entry point mounts a fresh private `/etc/vgpu-manager` and `/tmp`, checks
both query ABIs and standard/PTSZ explicit Graph synchronization on each UUID,
then runs the strict matrix in both orders serially. Logs default to `/var/tmp`;
keep the build and log directories outside the private mounts. To rerun only
the strict matrix in a fresh mount namespace:

```bash
sudo unshare --mount --propagation private bash
work=$(mktemp -d /var/tmp/vgpu-dual-config.XXXXXX)
mkdir -p "$work/manager/config" "$work/manager/.host_proc"
mount --bind "$work/manager" /etc/vgpu-manager
mount --bind /proc /etc/vgpu-manager/.host_proc  # run from the host PID namespace
mount -t tmpfs -o size=64m tmpfs /tmp
b=$(realpath library/build)
bash "$b/test/probes/run_dual_gpu_matrix.sh" "$b" "$gpu_uuid_a" "$gpu_uuid_b"
```

Use the same physical pair in both directions; the script reverses CUDA ordinals
while keeping the 3072/2560 MiB quotas attached to their host slots. It requires
two devices and records driver and physical free memory before checking CUDA/NVML
UUID/total pairs. Each case starts with a fresh cached config to let per-case
environment settings take effect. Per-case logs and `summary.log` show both
orders. An exit 77, timeout, failed assertion, missing marker or blocked
prerequisite leaves the matrix incomplete.
Graph and async-ledger binaries run with `--dual` so unrelated single-device
regression cases cannot determine the dual-device verdict.

| Case | Required evidence |
| --- | --- |
| Mapping and lock | Both ordinal UUIDs and CUDA/NVML quota totals match; the host slot for ordinal 0 is contended in another process while ordinal 1 still allocates. |
| Two-process contention | In cgroup v2 mode, one process leaves 64 MiB on ordinal 0 and a fresh exec in the same cgroup gets OOM for 96 MiB, with no pointer or room change. While the filler is still live, the parent allocates 96 MiB on ordinal 1 and reads back 42. Check both rooms recover and the worker retries successfully. |
| OOM metrics | Each device rejects one request with OOM, preserves the pointer slot and room, then reads back 42 on a small allocation. With ordinary quotas only `oom_total_limit` must increment; with per-card quotas temporarily above physical memory and a matching native driver refusal, only `oom_driver_return` must increment. Expect exactly one `total=1` sample per UUID-bound host slot, with no duplicate, second count, or other classification. |
| Explicit pool and VMM | Allocation targets ordinal 1 while current and stream are on ordinal 0; success when only ordinal 0 is squeezed, OOM when ordinal 1 is squeezed, success after release. |
| Graph launch/upload | Alloc/free nodes on both devices; launch and upload each refuse on either tight device and synchronize successfully after both fillers are gone. Peer reservation also requires a synchronized first launch and a second-launch OOM on the contended peer. Run both ABIs. |
| Ledger | Both ABIs verify the cross-device async delta lands in the target slot only and restore all slots after both async free and allocation-context destroy. |
| CUDA library | EAGER/LAZY, memory/file, native/preload: normal execution on both devices must read back 73 on each and restore both headrooms on unload. A passing native control must show growth above 64 MiB on ordinal 1 before running `split-tight`: EAGER loads from ordinal 0 while only ordinal 1 is squeezed; LAZY learns ordinal 1's growth and tries a fresh context on it. Expect OOM, null handle, unchanged caller and both rooms, then release, retry, execute and unload. Record a confirmed cross-device admission miss separately. |
| Conditional | `cond-dual` uses a root kernel on ordinal 0 and conditional body on ordinal 1. Native must accept and execute both kernels before interpreting the tight preload result. The preload probe fills only the body device, expects OOM/null exec/unchanged headroom and stack on both devices, zero output, then successful retry on both. Driver rejection and quota failures remain visible. |
| Green context | Direct and both lookup ABIs, native and preload: ordinal 0 stays current while ordinal 1 owns the resource descriptor, filler, creation and growth. Check both headrooms, handle, retry and destroy. |
| SM | Compare 100/100 and 10/100 (10 on the exec's physical GPU), including foreign-current launch, GAP timing, and exec update. The mapping must follow CUDA ordinal reversal; the limited run must log a GAP metric on the exec's UUID-bound host slot and no throttle metric on the peer. The control must log none. |
| Vulkan and mixed submission | Select each Vulkan GPU by UUID and run native first. Both layer-loaded runs use the same UUID-bound 30% cap; core-off must log no throttle metric, while core-on must complete GPU work at a lower positive submit rate and log rate-limit hits only on the target host slot. Both layer runs must map the UUID to that slot. In mixed runs, the CUDA runtime must report the other UUID and show positive synchronized kernel counts within a Vulkan sampling interval and at exit. Vulkan device-group masks are a separate case. |

On a failing row, keep its log and rerun the same visibility order and API
sequence in fresh processes, first on the native driver and then under preload.
Record native capability errors separately from quota refusals. When a native
case cannot use a vGPU-derived filler, use its unconstrained growth/control
and retain the tight preload result in a separate log.

CUDA 13.4 locality-domain checks first require native support for attribute 149,
allocation granularity and `cuMemCreate` with location type `0x6` on each UUID.
The probe verifies pointer placement and readback natively, then repeats under
preload after requiring a tight-quota OOM, unchanged handle/room, and exactly
one total-limit metric. An out-of-range domain must return the same driver
error and leave the handle unset both natively and with a tight quota.

The same runner tries localized explicit, default and current pools, plus
Graph launch and upload, in standard and PTSZ binaries. On native success,
each tight pool row must preserve the output and room on OOM, then allocate
after releasing the filler. Each tight Graph row independently checks node
creation and launch or upload, so it requires total-limit samples 1 and 2.
Successful retries must report the expected pointer domain and read back 73.
The runner reports a native capability refusal and its return code separately;
that row's tight case is blocked. These are cold placement checks; they do
not establish backing reuse between domains.
A single-domain device returns ordinary device memory;
at least one tested GPU must expose multiple domains and place memory in domain
1. Native capability rejection is retained with its return code and blocks
the corresponding tight-quota row. If neither GPU supplies positive localized
placement and quota evidence, acceptance remains incomplete. The GTX 1050 Ti
cannot supply this evidence.

### Device malloc heap residency

Compile the device code for the test GPU, for example with CUDA 12.9 and a
Pascal card: `nvcc -arch=sm_61 -cubin library/test/probes/heap_device_kernel.cu -o /var/tmp/heap.cubin`.
With one visible GPU and host PID visibility, run
`probe_device_malloc_heap /var/tmp/heap.cubin used|unused "$gpu_uuid"`
in fresh processes, with `CUDA_MODULE_LOADING=EAGER` and `LAZY`. For each,
compare native against 3072 and 512 MiB preload cases in a private config.
The two functions are in the same cubin and both must read back 73. The probe
samples NVML through context destruction and reports `exceeded=1` if actual
residency exceeds the CUDA quota view. This reproduces the open admission gap;
a successful probe execution can report an overage.

For ordinary launches, run both `probe_launch_stack_quota` and
`probe_launch_stack_quota_ptsz` in EAGER and LAZY modes. Set
`VGPU_PROBE_LAUNCH_EX=1` to use `cuLaunchKernelEx`,
`VGPU_PROBE_LAUNCH_COOPERATIVE=1` to use `cuLaunchCooperativeKernel`, or
`VGPU_PROBE_LAUNCH_STREAM=1` to use an explicit nonblocking stream. Run without
arguments on the native driver and with `quota` under preload. Set the total
quota high enough to hold the backed stack after releasing the filler. The
probe leaves 400 MiB available for the first submission, checks the native
invalid-launch error and unchanged output, stack and headroom, then verifies
readback after release and retry. `VGPU_PROBE_LAUNCH_TIMING=1` also measures
mean submission time over 1,000 launches in a successful run.
Set `VGPU_PROBE_LAUNCH_FOREIGN=1` to submit to a nonblocking stream while a
second context on the same GPU is current. The probe checks that the caller's
context and stack survive both the first submission and the retry.

Set `VGPU_PROBE_INSTANTIATE_PARAMS=1` with `probe_launch_stack_quota` to
exercise `cuGraphInstantiateWithParams`. Set `VGPU_PROBE_INSTANTIATE_UPLOAD=1`
with it to include upload. Add `VGPU_PROBE_CAPTURE_ALLOC=1` in `graph-quota`
mode to cover upload with an alloc/free node and verify that trimming the pool
recovers any backing retained after rejection. Use the `_ptsz` executable to
exercise the per-thread entry.
Set `VGPU_PROBE_CHILD_GRAPH=1` to wrap the captured kernel graph in a child
node. Use a run without `VGPU_PROBE_CAPTURE_ALLOC` for this case.
Use `graph-mixed-quota` under preload with a 3072 MiB quota to exercise two
kernel contexts on one device. It verifies both stack limits and available
quota after rejection, then checks both kernels' output after retry.

Run `probe_graph_conditional <kind> <default> [tight] [v2]` on a new driver
first without preload to confirm conditional node support and growth stage.
Kinds are `if`, `ifelse`, `switch`, `while`, `nested`, `nested-child`, `child`,
`capture-body`, `destroy-node`, `destroy-graph`, `destroy-stress` (200
alternating destroy rounds) and `restrict`. Under preload, `tight` requires
preload, so native tight runs skip. Run `probe_graph_stack_owner <kind> [tight]`
with the same rule for `kern-null`, `func-ctx-null`, `kern-ctx`, `graph-move`,
`graph-clone` and `cond-cross`; `cond-cross` uses two contexts on one device.

For a launch-quota control on a large GPU, set
`VGPU_PROBE_LAUNCH_HEADROOM_MIB` to leave less virtual room than the measured
native stack growth, while keeping enough physical room for that growth.
The default is 400 MiB. The tighter physical-memory case can make the
unmodified driver return OOM before the library's quota guard matters.

### Multi-process quota and session probes

Build `vgpu-control`, `vgpu-session-config`, `probe_session_client`, and
`vgpu_copy_test_scripts`. Run each case serially on an idle GPU with at least
1.25 GiB of physical memory free and no system-wide preload. The runner uses
the first GPU reported by `nvidia-smi` and retains logs in a fresh directory
under `TMPDIR` (default `/tmp`).

```bash
b=$(realpath library/build)
bash "$b/test/probes/run_session_probes.sh" "$b/test/probes" "$b/libvgpu-control.so"
```

Run this command on the GPU server in a private mount namespace with a fresh
`/etc/vgpu-manager` and `/tmp`, and with the host PID namespace so NVML and
the provider use the same PIDs. The runner calls the real checkpoint provider
and checks `pids.config` before CUDA initialization and after provider stop.
It tests server-side CUDA without the lupine RPC transport. Set
`VGPU_SESSION_CONFIG` if the quota writer is not beside the preload library.

For local container accounting, run the same command with `local` appended
inside a GPU-enabled cgroup v2 container with its own PID namespace, fresh
`/etc/vgpu-manager/config` and `/tmp`, and host procfs visible read-only at
`/etc/vgpu-manager/.host_proc`. Both workers must share the runner's cgroup.
This case uses a 1024 MiB quota with virtual-memory tracking disabled. In both
shared-quota cases A must fit a 512 MiB retry while B continues holding 320 MiB.

### LAZY 模式的符号大小下限实验

在同一个 1024 MiB、关闭超售的单卡隔离环境中，分别执行以下两条命令。每条命令独立构建副本，每个场景用独立进程。整组返回 2 时仍需运行另一组。

```sh
bash run_library_first_global.sh
bash run_library_first_global.sh --lazy-symbol-floor
```

实验仅在驱动查询成功、持锁且报告 LAZY 时，使用返回的非零符号大小更新后续 context 的成本下限。仅请求指针时使用临时大小输出，双空参数保持原样。生产库不包含实验逻辑。

GTX 1050 Ti，580.196.07。0 表示符合该场景预期，2 表示超额后仍可访问，1 表示夹具错误。

| 场景 | 基线 | 实验 |
| --- | ---: | ---: |
| learned | 0 | 0 |
| fresh | 2 | 2 |
| release | 2 | 0 |
| trim | 2 | 0 |
| partial | 2 | 0 |
| pointer-only | 2 | 0 |
| size-only | 2 | 2 |
| multi | 0 | 0 |
| eager | 0 | 0 |

**已知缺陷**　首次访问前没有符号大小，单查大小本身也可能物化数据。多变量对照中，查询 128 MiB 符号可使整库增长 192 MiB。multi 场景只验证正常学习，不能证明并发回收后的下限足够。模块加载模式也无法证明指定 context 的数据此前尚未驻留。额外驱动查询可能影响异步错误的报告，因此此实验不能作为严格配额保证。

### 多变量与并发回收组合对照

在上述 1024 MiB 隔离环境中，基线和符号下限实验各追加四组进程。第二个 context 剩余额度限定在 128 MiB 与 192 MiB 之间，确保能容纳单个符号，但无法容纳整库数据。夹具核对第一次查询净增长、第二次查询零增长，并在超额放行后写入两个变量。另运行 `bash run_library_first_global.sh --pool-delta` 单独检验池回收校正。

GTX 1050 Ti，580.196.07。0 表示符合场景预期，2 表示超额后仍可访问。各列独立运行。

| 场景 | 基线 | LAZY 符号下限 | 池校正 |
| --- | ---: | ---: | ---: |
| learned | 0 | 0 | 0 |
| fresh | 2 | 2 | 2 |
| release | 2 | 0 | 2 |
| trim | 2 | 0 | 0 |
| partial | 2 | 0 | 0 |
| pointer-only | 2 | 0 | 0 |
| size-only | 2 | 2 | 2 |
| multi | 0 | 0 | 0 |
| eager | 0 | 0 | 0 |
| multi-control | 0 | 0 | 0 |
| multi-release | 2 | 2 | 2 |
| multi-trim | 2 | 2 | 0 |
| multi-partial | 2 | 2 | 0 |

无干扰时首次增长 192 MiB。普通释放和池回收 128 MiB 时净增长均为 64 MiB，池回收 96 MiB 时净增长为 96 MiB。符号下限不足以恢复整库成本。池校正仅用于夹具独占的单个池，在驱动查询前和释放线程结束后读取 reserved，按实际回收量下调初始采样值，再交给原有学习逻辑。夹具保证池只在两次读取之间回收。生产环境仍需解决多池归属、快照一致性、失样和普通释放。首次访问前成本未知仍是已知缺陷。

### 普通释放与首次采样的可控交错

在同一隔离环境中分别运行 `bash run_library_first_global.sh --free-window` 和 `bash run_library_first_global.sh --free-and-pool`。后者同时启用独占单池校正。每组仍包含已知超额场景，整组应返回 2。

测试在首次查询准入后、调用驱动前持有进程内互斥锁。驱动返回后启动另一 context 的释放线程，等它进入 cuMemFree_v2 并确认锁忙，再允许复采。原设备锁释放后才打开测试锁并等待线程结束。单变量时回收后净增长为零，多变量时为 64 MiB。两组都要求释放成功、配额视图恢复到预期值，并检查第二个 context 的准入和释放填充内存后的重试。

| GTX 1050 Ti，580.196.07 | 基线 | 仅等待 | 等待与单池校正 |
| --- | ---: | ---: | ---: |
| release、multi-release | 2 | 0 | 0 |
| trim、partial、pointer-only、multi-trim、multi-partial | 2 | 2 | 0 |
| fresh、size-only | 2 | 2 | 2 |
| learned、multi、eager、multi-control | 0 | 0 | 0 |

此握手只验证单次采样先进入、另一个线程随后释放的顺序。它没有覆盖前采样到加锁的间隔、已经进入驱动的释放、反向锁序、旧版 cuMemFree、同线程重入或其他进程。测试互斥锁不能直接用于生产。

### 普通释放先进入的反向交错

在同一 1024 MiB 隔离环境运行 `bash run_library_first_global.sh --release-first`。release 和 multi-release 中，释放线程先进入 cuMemFree_v2 的测试包装并取得实验锁，查询线程在 library_call_begin 之前确认锁忙。释放线程随后在同一线程嵌套调用一次无效指针释放，再完成外层真实释放。查询线程确认释放成功并等待线程结束，之后才开始首次采样。单独的无效释放同时核对原始错误码、失败后可重新取得实验锁以及原分配仍可写。

GTX 1050 Ti，580.196.07 上两组均输出 `reverse waited=1 released=1 nested=1 invalid=1`。第二个 context 的超额查询被拒绝，移除填充后重试成功。该选项没有启用池校正，13 组中预期 6 组符合限额，其余 7 组复现已知超额，整体返回 2。

这是测试包装主动构造的同线程嵌套，不能说明驱动内部回调、跨设备并发或生产锁顺序已验证。实验锁在首次采样前已经释放，未把生产设备锁嵌套在实验锁内。

### 同一候选覆盖整个采样区间

在同一隔离环境分别执行 `bash run_library_first_global.sh --full-window` 和 `bash run_library_first_global.sh --full-reverse`。两种时序共用测试副本中的同一套设备采样队列，同时启用单池校正。首次访问在已有设备锁内、读取前样本之前取得实验锁，完成复采和成本记录后先释放实验锁，再释放设备锁。普通释放在 mem_free_with_sequence 内部等待，保持原始 ABI 派发。仅在首次准入成功且需要采样时进入此区间。

GTX 1050 Ti，580.196.07 上正反两种顺序各 11/13。release、multi-release 要求真实锁竞争、完成事件、原生释放成功、回收及后续准入符合预期。反向还要求同线程嵌套无效释放保留 CUDA_ERROR_INVALID_VALUE。fresh 和 size-only 仍超额，整组退出码 2。

仅限单设备实验。同线程嵌套成功释放仍可能污染采样，驱动回调跨线程等待也可能阻塞。未验证地址复用、旧 ABI 真机、多设备、线程取消或多池快照，禁止直接移入生产。

### 按设备区分采样和释放

完整窗口实验改用每个进程内 CUDA 设备序号独立的准入队列。首次采样独占，普通释放共享。实验在 mem_free_with_sequence 已有的 cuCtxGetDevice 成功后进入，原生调用返回即退出，随后按原顺序处理成功记账。这样等待不增加设备查询，旧版、新版及到达此处的 UVA 内部释放均走同一段测试代码。尚未单独验证旧 ABI 和 UVA 真实调用。分配序列的捕获点不变，等待期间地址复用仍需专测。

在探针目录执行以下无 GPU 测试。两个线程都持锁后才能越过屏障，15 秒超时用于识别意外串行化。

```sh
cc -std=gnu11 -Wall -Wextra -Werror -O2 -pthread test_library_sample_gate.c -o /tmp/test_library_sample_gate
/tmp/test_library_sample_gate
```

同设备双释放、不同设备采样与释放的两种顺序、不同设备双采样各 100 次。设备序号为模拟输入，未做双卡实测。1050 Ti 上重新运行完整窗口的两种顺序，各 11/13，fresh 和 size-only 仍超额。

该实验仅支持 0 至 63 的逻辑序号，遇到嵌套采样直接终止。当前 context 所在设备未必是指针的实际归属设备。跨线程回调也可能导致循环等待，不能将此测试锁直接用于生产。

### 双向压力和同卡跨 context 释放

上述无 GPU 程序还会在 8 个线程持续释放时请求采样，并在 8 个线程持续采样时请求释放。每次模拟操作占用约 1 ms，若等待达到 2 秒或看门狗停止负载才取得锁，返回 2。

在 1050 Ti 节点，默认读写锁两次让采样等到看门狗停止负载。预处理检查发现原先的条件编译跳过了写优先设置。启用 glibc 非递归写优先后，反向两次均让释放等到看门狗停止负载。当前实验按设备在互斥区内排队，按序准入，连续释放可以重叠。两种压力测试均在停止负载前进入。此结果只描述该负载，不承诺等待上界。

在探针目录编译，在原生和单卡 1024 MiB 限额环境各运行一次。

```sh
cc -O2 -Wall -Wextra -Werror -I/usr/local/cuda/include probe_free_context.c -o /tmp/probe_free_context -Wl,-l:libcuda.so.1
/tmp/probe_free_context
```

GTX 1050 Ti，580.196.07 上两组均由 context A 分配，context B 查询到指针归属 A，随后从 B 释放成功。调用方 context 保持不变，回收 134217728 字节。两个 context 都在逻辑设备 0 上，不能据此推断跨物理设备时指针归属。

### 等待取消和持有线程退出

在探针目录运行独立的 POSIX 线程测试，无需 CUDA。

```sh
cc -std=gnu11 -Wall -Wextra -Werror -O2 -pthread test_library_gate_cancel.c -o /tmp/test_library_gate_cancel
/tmp/test_library_gate_cancel
```

旧序号队列在取消等待者后超过 4 秒仍未完成。条件等待被取消时，线程会重新取得互斥锁。当前候选通过清理函数摘除等待项、通知后继并释放互斥锁。若取消发生在已解锁的观察回调中，清理函数先重新取得互斥锁。已经进入的线程使用线程退出析构函数，按设备归还最外层占用。

每轮覆盖采样和释放两种角色，共 120 次队首、队中、队尾取消和 80 次持有期间取消或 pthread_exit。队中线程在观察回调中取消。持有线程同时使用两个模拟设备并嵌套释放，退出后两个设备都必须能再次独占采样。

仅覆盖默认延迟取消和正常 pthread_exit。没有验证异步取消、驱动内部中断、动态库卸载、进程崩溃或外层共享设备锁的清理。该实验不会在 GPU 驱动调用中主动取消线程。

### 两个独占异步池的稳定采样

在相同的单卡 1024 MiB 隔离环境中分别执行。两个选项各自只运行下表的六个场景。整体退出码 2 表示仍有可用的超额分配，退出码 1 表示夹具或断言失败。

```sh
bash run_library_first_global.sh --two-pools-base
bash run_library_first_global.sh --two-pools
```

同一进程的另一 context 持有两个各 64 MiB 的池。在首次访问 192 MiB 全局数据后、复采前，另一线程依次回收两个池。原始用量净增 64 MiB。第二个 context 留有约 159.55 MiB，能区分低估与完整成本。

候选在每次 NVML 读取两侧逐池比较 reserved 和代次，最多尝试三次。只有两侧一致且扣减不会下溢时才计算池外用量。首次访问前后的代次也必须匹配。测试直接断言首次学习调用次数和字节数，并用下一次真实准入交叉验证。基线未启用池采样，失样和漂移只注入候选的第二个池读数。

| GTX 1050 Ti，580.196.07 | 基线 | 候选 | 首次记录 |
| --- | ---: | ---: | --- |
| dual-trim 双池回收 | 2 | 0 | 1 次 192 MiB |
| dual-retry 一次缺样后恢复 | 2 | 0 | 1 次 192 MiB |
| dual-drift 两侧读数相差 1 MiB 后恢复 | 2 | 0 | 1 次 192 MiB |
| dual-lost 连续三次缺样 | 2 | 2 | 0 次 |
| dual-empty 确认空池后销毁 | 2 | 0 | 1 次 192 MiB |
| dual-destroy 仍有保留内存时直接销毁 | 2 | 2 | 0 次 |

dual-empty 由夹具独占池，确认回收为零后到销毁之间没有其他使用者，因此保留零值。dual-destroy 使代次变化，丢弃整个样本。两种路径都不再访问已销毁句柄。丢弃不可信样本仍会留下未知成本，不能保证下一次严格准入。

本实验由夹具提供两个池的身份和生命周期，释放线程结束后才复采。没有验证进程池表的并发枚举、句柄复用、异步延迟销毁、跨进程池变化或 NVML 本身失样。生产池表在驱动销毁成功后才删除条目，仅复制其中的句柄不能保证读取期间有效。

### 真实池表的销毁与句柄复用

生产路径为池映射记录代次。创建成功时分配新代次，查询已知池时沿用原代次。销毁前记录代次，原生销毁成功后仅移除同代记录。原生调用期间不持有池表锁。无 GPU 测试通过驱动桩在旧销毁返回前用相同句柄创建替代池，同时验证销毁失败保留映射、正常销毁移除映射。句柄复用由桩构造，未在真机上强制复用。

以下采样协调只注入独立测试构建。在上述单卡隔离环境运行：

```sh
bash run_library_first_global.sh --registry-pools
```

实验从 g_pool_dev 枚举目标设备的最多两个池，离开表锁后通过驱动读取保留量。单独的读写锁协调属性读取和显式销毁，池表修订号改变时丢弃跨代样本。夹具只检查读数和注入故障，不向采样代码提供句柄。

GTX 1050 Ti，580.196.07 上 dual-trim、dual-retry、dual-drift 都只记录一次 192 MiB，正确拒绝后续超额。dual-lost、dual-empty、dual-destroy、dual-race 均未记录成本，下一次查询仍超额，整体返回 2。真实池表缺少夹具独占空池的保证，因此即使销毁前已经清空，仍然按成员变化处理。

dual-race 在枚举完成且尚未读取属性时启动销毁线程，要求写锁尝试返回忙，读取结束并解锁后才能销毁并回收线程。该交错证明测试锁保护了这一段读取，不能保证驱动回调重入、取消、隐式 context 销毁或任意数量的池安全。生产库没有启用此读写锁或双池采样。

### 空池销毁与有界重试

在上述环境下分别运行 `bash run_library_first_global.sh --registry-pools` 和 `bash run_library_first_global.sh --registry-recovery`。两种模式都运行原七组和新增三组，均有已知超额场景，整体返回 2。

候选分开检查单次采样的池表修订号和整个成本区间的修订号。一次读取前后若池表改变，重读该样本。成功销毁前只有在保留量和使用量均读到零时，才允许沿用此前的成本区间。实验只协调销毁与属性读取，未排除其他线程在检查后再次分配的可能，不能直接用于生产。

| 1050 Ti，580.196.07 | 池表对照 | 恢复候选 |
| --- | ---: | ---: |
| dual-trim、dual-retry、dual-drift | 0 | 0 |
| dual-empty、dual-race | 2 | 0 |
| dual-lost，前三次缺样 | 2 | 0 |
| dual-persistent，四次缺样 | 2 | 2 |
| dual-retire-miss，销毁前注入属性缺样 | 2 | 2 |
| dual-destroy，保留量非零 | 2 | 2 |
| dual-live，销毁时仍有活跃分配 | 2 | 2 |

候选仅将同一窗口的后采样上限从三次增加到四次，未跨调用补账。成功组要求只记录一次 192 MiB。其余组要求不记录不可信成本，但下一次仍可超额。缺样与漂移由夹具注入。dual-live 在销毁后仍可写入原有的 64 MiB 分配，异步释放并同步后才确认这部分额度恢复。不能将销毁成功等同于全部显存已回收。

### 已销毁池的活跃分配

在相同单卡隔离环境中依次执行 `bash run_library_first_global.sh --registry-recovery` 和 `bash run_library_first_global.sh --registry-retired`。两组均保留已知超额场景，整体返回 2。GTX 1050 Ti，580.196.07 上同组对照分别为 6/12 和 8/12。

候选从显式池分配入口记录指针、池和大小。只有销毁成功、唯一未释放块的大小与销毁前的 reserved、used 三者相等时，才在后续池外用量计算中继续扣除该块。此调整仅参与成本学习，未改变 NVML 实占或共享账本。异步释放入队后保留记录并停用该次学习，直至提交释放的 context 同步成功。其他 context 的同步不能清除记录。

| 场景 | 复采时刻 | 对照 | 候选 |
| --- | --- | ---: | ---: |
| dual-live | 64 MiB 分配仍可用 | 2 | 0 |
| dual-early | 已释放并同步 | 2 | 0 |
| dual-pending | 已提交释放，尚未同步 | 2 | 2 |

前两组净增长分别为 128 和 64 MiB，候选均只记录一次 192 MiB。最后一组不推断异步释放的完成时刻，要求不记录成本，并核对同步后的额度恢复。另有 dual-destroy、dual-persistent 和 dual-retire-miss 仍超额。

仅用于独立测试构建，单设备、两个显式池、默认流、最多两个分配槽，依赖夹具线程时序。未覆盖多块拆分、地址复用、异步流间依赖、PTSZ、并发分配与销毁或真实进程级账本。

### 已销毁池的释放事件和实际回收

在单 GPU Linux 节点的探针目录运行。第二条命令需要独立的 1024 MiB、关闭超售的配额环境。要求可查询当前 PID 的 NVML 用量，测试期间不要运行其他显存负载。

```sh
bash run_pool_completion.sh
bash run_pool_completion.sh "$LIBVGPU_CONTROL"
```

每个场景用独立进程、非阻塞流和 64 MiB 显式池分配。用主机回调阻塞释放前的流，断言释放入队后事件与流均未完成，NVML 进程实占及可用显存不变。回调内只操作信号量。释放后记录禁用计时的事件，比较 cuEventQuery、cuStreamQuery、显式同步和实际读数。原生 cuMemGetInfo 表示设备可用量，限额库返回配额视图。

| GTX 1050 Ti，580.196.07 | 观察结果 |
| --- | --- |
| idle | 已销毁池，事件与流查询成功后，100 ms 内仍未看到回收 |
| query-again | 重复查询事件与流也未在观察期内看到回收 |
| event-sync | 对已经完成的事件执行同步，随后观察到两项读数恢复 |
| tail | 事件之后另有阻塞工作，事件可先于整流完成 |
| prefix-sync | 只同步前面的释放事件，要求两项读数恢复时流仍未就绪 |
| retained | 池保持存活且保留阈值为最大值，整流同步后仍保留 64 MiB，显式 trim 后才恢复 |

poll 的微秒数从首次观察到事件完成算起，到轮询阶段首次读到完整回收为止，包含其他查询和调度时间。-1 表示本次轮询窗口未观察到完整回收。100 ms 是实验观察窗口，不能作为驱动的延迟上界。查询场景允许不同驱动更早回收，最终均要求两项读数恢复。事件和流完成不能单独作为退账依据。实验不覆盖 Graph capture、PTSZ、并发重录事件和其他 context 的工作，未在生产 hook 中添加同步。
### 已销毁池的释放事件与成本复采

在上述单卡 1024 MiB 环境中执行 `bash run_library_first_global.sh --registry-events`，以 `--registry-retired` 为基线。仅在临时构建中为已销毁池的单块异步释放记录私有事件。释放线程在另一个池 trim 后、采样线程读取实占前主动复查。查询成功才同步事件前缀。随后独立核对净增长 64 MiB、成本只记录一次 192 MiB、第二个 context 超额被拒且余量不变、释放填充后重试成功。

- `dual-pending` 仅查一次，允许事件仍未就绪。`dual-tail` 在事件之后阻塞非阻塞流，要求复查成功且流仍未完成。
- `dual-error` 注入查询错误，`dual-capture` 在全局捕获期间复查并要求正常结束捕获，`dual-wrong` 切到另一 context，`dual-busy` 在释放前阻塞流。四组均要求保留记录，跳过本次学习，并由所属 context 同步清理。
- 四组对应的 `-retry` 在解除上述条件后、后采样前再次复查。仅夹具允许最多 1000 次查询，未就绪时每次间隔 100 微秒。此等待没有生产时延保证。

GTX 1050 Ti、580.196.07 实测共同场景从 8/12 提高到 9/12，新增流尾及四组恢复对照均拒绝超额。其余七组仍可超额（退出码 2），包括未恢复的四组及 dual-destroy、dual-persistent、dual-retire-miss。该结果依赖夹具安排释放方主动复查和线程汇合，未覆盖 PTSZ、多块并发释放、捕获与查询同时开始或跨驱动实占更新延迟。生产路径未添加同步或轮询。

### 后采样自动复查与误拒对照

执行 `bash run_library_first_global.sh --registry-auto`。临时构建在 library_call_finish 后采样前持有设备锁，切入释放所属 context 查询一次私有事件，仅在查询成功时同步该事件，随后核对弹出的 context 和恢复的当前 context。释放线程不再接收或调用复查函数。夹具仍用线程汇合保证单条待释放记录的生命周期，未验证销毁并发或生产锁等待上界。

在前采样已扣除两个池各 64 MiB 的条件下，若后采样时无法确认释放，就不再从后采样中扣除这部分待释放字节。此时尚未回收的 64 MiB 可能被算入学习成本。GTX 1050 Ti、580.196.07 上实测如下。

| 对照 | 学习成本 | 第二个 context 的结果 |
|---|---|---|
| dual-pending、dual-tail | 192 MiB | 约 160 MiB 余量，拒绝 |
| dual-error、dual-busy | 256 MiB | 约 160 MiB 余量，拒绝 |
| dual-headroom | 192 MiB | 约 224 MiB 余量，放行并验证两个符号 |
| dual-busy-room | 256 MiB | 约 224 MiB 余量，释放完成后仍误拒 |

单项 verdict 3 表示误拒，2 表示超额放行，1 表示夹具错误。汇总退出码依次优先报告 1、2、3。原有 dual-destroy、dual-persistent、dual-retire-miss 仍超额。待释放字节不能直接固化为长期成本，也不能在释放结束时无条件减去，因为后采样可能已反映回收。该实验仅适用于受控的双池单块变化，未给出任意并发下的成本上界，未改动生产代码。

### 临时预算与已确认成本的校准实验

执行 `bash run_library_first_global.sh --registry-calibrate`。在自动复查候选基础上，未确认释放时把本次增长暂存于独立记录。准入取临时预算与已确认成本的较大值。仅对所属 context 成功执行的无参 cuCtxSynchronize 采集前后读数。要求池版本一致、同步前与首次后采样读数相同、同步后恰好减少一块且剩余增长为正，才将剩余增长写入原有成本缓存。未能确认则保留保守预算至卸载，不再尝试从后续无关的同步中扣减。日志中 estimate 表示暂估值，confirmed 为零表示未写入长期成本。

GTX 1050 Ti、580.196.07 的 1024 MiB 配额实验中，dual-busy-room 从误拒变为放行。dual-transition 在第二个 context 保持相同可用额度（约 224 MiB），先验证暂估 256 MiB 时拒绝、输出清零且余量不变。释放填充并在所属 context 同步后重新填充至相同余量，校准为 192 MiB 后同一查询成功，两个符号均可用。

- dual-already 在首次后采样前完成流同步并注入事件查询失败。估算已经是 192 MiB，不能再次扣除 64 MiB。
- dual-shift 在同步前额外分配 16 MiB。dual-sample-miss 在同步前注入连续四次池采样失败。两者均不得下调预算。
- dual-destroy、dual-persistent、dual-retire-miss 仍超额。临时预算没有可靠校准证据时仍可能误拒。

仅用于单库、单个待释放块、线程汇合且同步窗口无其他显存活动的实验。读数相等不能排除无关的等量分配与释放，也不能证明归属。临时记录没有生产并发保护，不覆盖句柄复用、并发卸载、context 销毁、其他同步入口或跨驱动可见性延迟。

### 同 PID 另一 context 等量释放对照

在相同的单卡配额下串行执行 `bash run_library_first_global.sh --registry-calibrate` 和 `bash run_library_first_global.sh --registry-epoch`。两个模式均运行 dual-equal-free。目标池的 64 MiB 在首次后采样前已经回收，注入查询失败以保留待复查记录。在所属 context 同步的两次采样之间，另一个线程切到首个 context，释放预先分配的独立 64 MiB。此时进程实占恰好下降一块，下降量与待确认字节数相同，归属却不同。

GTX 1050 Ti、580.196.07 上，旧候选把 192 MiB 错校准为 128 MiB，第二个 context 剩余 167297024 字节时两个符号仍可用，verdict 为 2。新候选在普通 cuMemFree 的共享实现中统计在途调用和完成次数。窗口两端有在途调用或窗口内完成次数变化，均放弃本次下调。原 192 MiB 预算继续生效，超额拒绝且余量不变，解除填充后重试成功。

dual-equal-active 仅在新候选运行。用信号量将释放线程停在驱动返回后、完成次数发布前，直到所属 context 同步返回。此时仅比较完成次数会漏掉本次变化，要求在途计数也能阻止错误校准。信号量只用于构造测试时序，检测本身不等待释放线程。

计数范围仅为同进程普通释放，失败调用也会保守地使校准失效。此实验不能排除异步回收、其他进程、其他 API 或采样可见性延迟的影响，临时预算仍可能长期偏高。

### 池后采样缺失时的临时预算

在单卡 1024 MiB 配额下对照 `bash run_library_first_global.sh --registry-epoch` 和 `bash run_library_first_global.sh --registry-raw`。首次前采样已扣除两池保留量。后采样四次失败或池成本版本变化时，实验副本在同一设备锁内再读两次进程实占。两次相等且高于调整后的前采样时，差值仅作临时准入预算。只有两端池快照恢复且一致、成本版本仍匹配时，才从该差值中扣除仍在池内的部分。此路径不更新已确认成本。fallback bytes 表示临时预算，pair 中的 records 仍应为零。

GTX 1050 Ti、580.196.07 的实测结果如下。

| 场景 | 临时预算 | 第二个 context |
|---|---|---|
| dual-destroy、dual-persistent、dual-retire-miss | 192 MiB | 约 160 MiB 下由超额放行转为拒绝 |
| dual-destroy-room、dual-persistent-room、dual-miss-room | 192 MiB | 约 224 MiB 下放行，两个符号均可用 |
| dual-held-tight、dual-held-room | 192 MiB | 四次失样后恢复，识别池内 64 MiB，约 160 MiB 拒绝、224 MiB 放行 |
| dual-tight-offline、dual-held-offline | 256 MiB | 池读数持续缺失，显式 trim 回收 64 MiB 后，约 160 MiB 拒绝、224 MiB 仍误拒 |

新候选预期汇总退出码 3，逐项检查 dual-held-offline 的误拒。失样注入只针对池快照或销毁时的属性读取，进程实占查询仍可用。没有覆盖前采样失败、NVML 持续失样、读数滞后或其他显存同时释放。两次实占相同无法证明变化归属，差值只在夹具的受控条件下有意义。没有确凿证据时保留临时预算至卸载，不能按 trim 请求量直接减账。

### trim 后复核临时预算与实占读数缺失

在同一 1024 MiB 配额下依次运行 `bash run_library_first_global.sh --registry-raw` 与 `bash run_library_first_global.sh --registry-recheck`。仅后者在临时构建的 cuMemPoolTrimTo 和 cuCtxSynchronize 中复核预算。两组均在 library_used_bytes 入口注入成本采样失败，其他配额查询保持正常。这模拟了 NVML 实占对成本学习不可用的情况，未使真实驱动或全部 NVML 调用失效。

- dual-held-offline、dual-tight-offline 在池快照持续缺失时先对空池 trim，再回收另一池的 64 MiB，最后重复 trim。仅当首次实占与 trim 前一致、池登记和句柄代次未变、普通释放未干扰、驱动成功且两次复采确认下降时，才按实际下降量一次性调整临时预算。要求从 256 MiB 调至 192 MiB，约 224 MiB 放行、160 MiB 拒绝。
- dual-trim-miss 在成功回收后的第一次实占读取注入失败，要求保持原预算。该组只测紧张余量，若余量介于 192 和 256 MiB，仍可能误拒。
- dual-usage-miss 在有效前采样后，使四次后采样和一次实占回退都失败。旧候选无成本可用而超额放行。新候选拒绝同库同设备的新 context，原 context 已驻留符号仍可使用。失败期间同步不能生成预算。撤销故障并在原 context 同步后，要求两次池校正读数一致、成本版本未变，恢复 192 MiB 临时预算。重新填充至相同紧张余量仍拒绝，解除填充才允许重试。

该实验只覆盖单库单卡，夹具串行安排 trim、同步、卸载和查询，并确保恢复前填充已全部撤销。跨同步保留的前采样值不能排除其他活动，池代次和普通释放计数也无法证明其他异步回收的归属。未覆盖首次前采样缺失、并发卸载、跨进程干扰、初次没有历史成本的准入或全局 NVML 故障。不得据此直接在生产路径按实占差值退账。

### 没有历史成本时的首次查询

在单卡 Linux 环境运行 `bash run_library_cold.sh` 获取原生对照，再在 1024 MiB 非超售环境运行 `bash run_library_cold.sh /绝对路径/libvgpu-control.so`。每个进程创建两个 context，只加载一次 LAZY Library。两份 PTX 缓冲区均为 280 字节（含结尾零），只将第二个声明前的注释标记换成空格。两者都有 touch 内核和 128 MiB 的 payload，后一份还有 64 MiB 全局数据。限额组在加载前填充到约 160 MiB 余量，missing-room 改为约 224 MiB。

GTX 1050 Ti、580.196.07 的 NVML 进程实占增量如下。first 是前置操作后相对加载前的增量，direct 没有前置操作。total 是有效符号全部使用后相对加载前的增量，已补回重试时撤销的填充。remaining 是前置操作后的可用额度，left 是最终查询后的余额，可能已经撤销填充。

| 前置操作 | 单符号 first | 双符号 first | 观测 |
|---|---:|---:|---|
| direct、metadata、constant | 0 | 0 | 枚举结果均为一个 touch，内核常量字节数均为零 |
| module | 128 MiB | 192 MiB | 取模块时已经驻留 |
| size | 128 MiB | 192 MiB | 两组都仅返回目标符号的 128 MiB |
| missing、missing-room | 128 MiB | 192 MiB | 缺失符号返回 CUDA_ERROR_NOT_FOUND，但已发生增长 |

原生 14 组均通过。限额组 5 项正常、6 项超额（verdict 2）、3 项额度足够但后续有效查询被拒（verdict 3）。夹具错误为 1，汇总优先级为 1、2、3。超过额度的 missing 双符号组即使后续查询被拒也归入超额。

失败后原 context 在撤销填充后重试有效符号，实占没有继续增长。原生对照的另一 context 仍需独立增加相同成本，限额组要求该 context 在余量不足时拒绝且输出清零。早期实现会从失败调用学习增长，但仅成功时标记驻留。本实验没有证明任意失败都会完成全部驻留，不能统一改为失败即驻留。已测的长度、内核信息和目标大小不能单独确定首次预算。结果只针对上述 PTX、驱动和入口，未验证其他二进制格式或跨驱动行为。

### 缺失符号后同一 context 的重试对照

在上述 1024 MiB 单卡环境执行 `bash run_library_retry.sh`。脚本编译三份临时库。0 关闭模块确认，1 仅凭 NOT_FOUND 与正增长给原 context 一次重试机会，2 使用生产判断。三组均先在另一 context 查询有效符号，要求余量不足时拒绝、清空输出且实占不变。每组独立进程、单库、两个存活 context。

| 约 224 MiB 初始余量 | 原准入逻辑 | 一次性允许重试 | 模块确认 |
|---|---|---|---|
| missing-room，真实查询不存在的符号 | 128、192 MiB 两组都误拒，verdict 3 | 两组成功，实占不再增长，verdict 0 | 两组成功且无新增实占，verdict 0 |
| unrelated，模拟未物化的失败且另有等量分配 | 两组拒绝，解除填充后重试成功，verdict 0 | 两组超额，verdict 2 | 两组拒绝，解除填充后重试成功，verdict 0 |

unrelated 只在临时副本内替换第一次查询，调用原生分配取得真实的等量显存并模拟返回 NOT_FOUND。缺失符号的错误由夹具注入，不能据此断定该驱动在真实缺失符号时会跳过物化。两组输入在重试前的进程增长量和剩余额度一致，但卸载时可验证 unrelated 的重试确实又增加了一份库成本。该反例表明，仅凭上述信号推断目标库已驻留会依赖额外假设。

脚本要求 12 个 verdict 均符合表中预期。unrelated 还模拟模块不可用。驱动桩单独覆盖模块入口缺失、调用失败、成功但句柄为空和返回有效模块四种情况。

在已预测成本且未记录驻留的 LAZY PTX 路径中，首次全局查询先完成配额检查，再持同一设备锁调用原生 cuLibraryGetModule。取模块本身可能物化数据，因此必须在查询符号前执行。只有取模块成功且句柄非空时，后续 NOT_FOUND 才能按当前库和 context 记录驻留。原生符号查询的返回码保持不变。已驻留、未限额、捕获中或仅从增量学习成本的路径不额外取模块。

### 函数加载状态与 CUBIN 首次预算

沿用 run_library_cold.sh 的原生及限额两次调用。新增实验需要 GNU readelf、awk、支持 cuFuncIsLoaded 的 CUDA 头文件和驱动。请独占测试设备，其他进程显存变化会影响可用量断言。原有冷查询场景的退出码含义不变。

**函数加载状态。** state-cold 直接检查冷库，state-missing 先查询缺失的全局符号，state-noise 则先分配等量普通显存。每组都为函数句柄解析留足余量。GTX 1050 Ti、580.196.07 上，cuLibraryGetKernel 未增加实占。cuKernelGetFunction 在冷库和普通分配组新增 128 或 192 MiB，缺失符号组不再增长。随后 cuFuncIsLoaded 全部报告 LOADED，查询本身没有再分配。需要先取得函数句柄，因此不能用它区分查询前的驻留状态。保留缺失符号后同一 context 重试可能误拒这一已知限制。

**文件加载预算。** 链接进程用 cuLinkComplete 生成测试 CUBIN，要求链接前后进程实占相同。脚本用 readelf -SW 读取生成文件中唯一的 NOBITS 类型 .nv.global 段的字节数（含符号间填充），按 cuMemGetAllocationGranularity 返回的设备最小分配粒度向上取整。先输出 predict，再启动独立进程用 cuLibraryLoadFromFile 加载同一个文件。要求首次查询的 NVML 进程增量、写入全部符号后的增量和可用额度降幅均等于预测值，卸载后进程实占恢复。

| payload 字节数 | 单符号实占增量 | 另含 64 MiB 全局数据时的增量 |
|---|---:|---:|
| 1、2097151、2097152 | 2 MiB | 66 MiB |
| 2097153 | 4 MiB | 68 MiB |
| 134217728 | 128 MiB | 192 MiB |
| 134217729 | 130 MiB | 194 MiB |

上述驱动的最小粒度为 2 MiB，空闲设备原生和限额各 12 组预测一致。一次其他进程同时增长时，目标进程增长仍为 66 MiB，但总可用量断言失败。保留两项检查以识别采样干扰。

这里只验证受控文件的预测，未接入准入。虚拟内存分配粒度并非驱动对 Library 驻留的保证。不能外推到含初始化数据、多段、其他代码规模、PTX 直接加载、fatbin、其他驱动或设备。脚本只解析自身生成的文件。

### 初始化数据、混合段与首次准入

在独占的单卡 1024 MiB 非超售环境执行 `bash run_library_layout.sh`。需要上述冷查询工具链、Python 3 和构建动态库所需依赖。脚本比较 48 个自己生成的 CUBIN 文件。前 28 个使用空内核。init 只有初始化全局段，many 只有未初始化段和 128 个空内核，mixed 与 mixed-many 均额外含 4096 字节初始化段，分别有 1 和 128 个空内核。核对内核数、初始化首字节、实占变化及卸载回收。

另外 20 个文件用 64 KiB、1 MiB、2 MiB 加 1 字节、4 MiB 四种初始化段，分别搭配 1048576、1048577、2097152、2097153 和 134217729 字节的未初始化段。查询全局符号后，256 个线程各读取一个 payload 字节，加上 seed 首字节及线程索引，再写回原位。逐字节核对计算结果，并要求执行后实占没有继续增长。此处验证先取全局变量再执行内核，未覆盖直接首次启动。

在 GTX 1050 Ti、580.196.07 上，驱动报告的最小分配粒度为 2 MiB。对这里生成的文件，若 .nv.global 与 .nv.global.init 合计不超过一个粒度，合计后向上取整；否则各段分别向上取整后相加。下表给出混合段边界，两个内核数量下结果相同。

| 未初始化段字节数 | 初始化段字节数 | 实占 |
|---:|---:|---:|
| 2093056 | 4096 | 2 MiB |
| 2093057 | 4096 | 4 MiB |
| 2097153 | 4096 | 6 MiB |
| 4190208 | 4096 | 6 MiB |
| 134213632 | 4096 | 130 MiB |
| 134217729 | 4096 | 132 MiB |

每个文件先由脚本读取段表计算预测值，再由四个独立进程分别执行以下操作。

- 原生加载后查询，要求实占增长和余量降幅均与预测一致。
- baseline 在余量略低时不提供预测值，要求复现原有超额放行。
- tight 在余量略低时把预测值提供给临时构建中已有的准入检查，要求返回显存不足、输出清零、实占与余量不变。撤销填充后重试必须成功。
- fit 在余量足够且最多多一个粒度时提供预测值，要求首次查询成功。

四种路径共 192 组，其中 48 组有意复现超额放行。临时构建在 cuLibraryLoadFromFile 成功后通过测试回调读取本次生成的文件预算，按库句柄和当前设备写入原有成本缓存。仅测试路径提供预算，生产库没有接入。

脚本最后对两份 payload 同为 1 MiB、预测成本分别为 2 MiB 和 6 MiB 的文件执行两轮交错，第二轮颠倒加载顺序。两个库同时存在时，要求余量介于 2 和 4 MiB 时拒绝大库、允许小库。另一 context 首次访问小库必须独立准入。卸载大库后首个 context 仍能取回小库原指针；撤销填充后另一 context 再试成功，最终卸载后实占恢复。

仅限单卡、进程独占且测试期间不变的临时文件。按路径查表不能保证生产环境中读取的内容与驱动加载的内容一致。两轮重载不保证驱动复用句柄。还需独立验证并发替换、多设备、其他加载入口及缓存生命周期。实验只支持上述粒度和受控布局，不能据此推断复杂内核、任意初始化段大小、PTX 或 fatbin 的上界。

### 预算计算与文件更新的时序对照

run_library_layout.sh 最后调用 check_library_identity.py。新增对照需要 Linux 的 memfd 文件封存、可访问的 /proc/self/fd，以及提供 os.memfd_create 和 fcntl 封存常量的 Python 3。脚本只操作临时目录内自行生成的测试文件，使用上文同一对 2 MiB 和 6 MiB 的 CUBIN。两者都有 1 MiB 的 payload，初始化符号 seed 的长度分别为 64 KiB 和 4 MiB。

每次先用 readelf 在选定的文件上重新计算预算，再保持原样、用另一个文件原子替换路径，或原地改写原文件。两种成本方向各跑一次。加载进程继承指定的描述符，调用 cuLibraryLoadFromFile 成功后关闭自己的描述符，再在约 3.55 MiB 余量下首次查询。拒绝时校验输出清零、余量及实占不变。解除填充后，在两个 context 分别核对 seed 长度、初值和实际驻留增长，并验证卸载回收。

| 预算和加载使用的来源 | 不更新 | 原子替换 | 原地改写 |
|---|---|---|---|
| 普通路径 | 两组一致 | 一次超额、一次误拒 | 一次超额、一次误拒 |
| 同一只读文件描述符 | 两组一致 | 两组一致 | 一次超额、一次误拒 |
| 同一封存快照 | 两组一致 | 两组一致 | 两组一致 |

identity 行的 verdict 0 表示按实际成本正确准入，2 表示超额，3 表示误拒。脚本要求 18 组均符合表中的预期，其中包括 6 组有意复现的错配。快照组在读取段表前使用 F_SEAL_WRITE、F_SEAL_GROW、F_SEAL_SHRINK 和 F_SEAL_SEAL，并核对封存状态。父进程保留快照描述符至子进程退出。

本实验只说明**同一份不变内容**可供预算计算和驱动加载使用。它没有验证复制源文件期间发生写入、任意文件格式或多线程加载，也没有验证无 procfs 环境下的兼容性。测试回调按路径向临时构建传递预算，仍未在生产 hook 中复制或重新打开应用文件。

### 加载进程内的快照生命周期

run_library_layout.sh 的 lifetime 组在加载进程内创建源文件和快照，父进程不持有快照。需要提供 memfd_create、文件封存和 /proc/self/fd 的 Linux 测试环境。2 MiB 和 6 MiB 两份样本各在自己的进程内先执行四轮以下五种失败检查，再加载有效文件。

| 场景 | 断言 |
|---|---|
| 复制中途同长度改写 | 在两次分段读取之间改写首尾字节，快照与重新读取的源内容不同，停止加载 |
| 复制中途截断 | 后半段读到 EOF，停止加载 |
| 无法添加封存标记 | 提前禁止新增封存，要求后续操作返回 EPERM，停止加载 |
| 文件不存在 | cuLibraryLoadFromFile 返回 CUDA_ERROR_FILE_NOT_FOUND，不绑定预算 |
| 无效 PTX | 此驱动在 LAZY 模式下先返回加载成功，查询 seed 才返回 CUDA_ERROR_INVALID_PTX，要求卸载成功 |

每次检查原描述符已经关闭，并在 /proc/self/fd 中按设备号和 inode 检查快照没有其他打开的描述符。预算绑定计数保持零，进程实占与可用额度恢复到初始值。有效样本在加载成功后、首次访问前关闭源与快照描述符，立即让另一份文件占用原快照描述符编号。两个 context 分别访问 seed，检查符号长度、初值、独立驻留及卸载回收。

测试使用同一进程内的受控交错。重新读取源内容能检测本例的混合版本，无法保证任意并发写入下都获得一致版本。有效快照逐字节比对预先生成的参考文件，预算仍由测试脚本预先计算。无效 PTX 由夹具显式排除在预算表外。前三种失败在调用驱动前停止，未验证生产回退策略。关闭描述符不等于驱动已经解除文件映射，此处只验证这台 GTX 1050 Ti（580.196.07）上两个 context 的后续行为。

### 复制期间写入与封存失败回退

run_library_layout.sh 的 writer 组使用同一对成本为 2 MiB 和 6 MiB 的 CUBIN。读线程复制私有源文件的前半段后唤醒写线程。写线程截断并完整写入另一份样本。overlap=0 等待写完再读取后半段，overlap=1 允许后半段读取与写入自由交错，不能保证两个系统调用同时执行。两个方向都要求首次复制失效，写线程退出后重试一次，核对长度、回读内容和目标样本。

| mode | 处理方式 | 约 3.55 MiB 余量下的预期 |
|---|---|---|
| 0 | 重试后封存成功，按快照路径加载并绑定新预算 | 2 MiB 放行，6 MiB 拒绝 |
| 1 | 注入封存失败，按源描述符加载，不绑定预算 | 2 MiB 放行，6 MiB 超额放行 |
| 2 | 注入封存失败，用私有副本调用 cuLibraryLoadData，按指针绑定预算 | 2 MiB 放行，6 MiB 拒绝 |

每组核对两个 context 的实际增长、seed 长度和初值、卸载回收及源和快照描述符清理。12 组包含 2 组有意复现的超额放行。私有副本保留到库卸载后才释放。该路径只覆盖无加载选项的已知 CUBIN，未证明文件入口和内存入口在其他格式、选项或错误处理上等价。

本实验用已知文件的预计算预算作为对照。两份文件长度不同，首次复制可通过长度变化判定失效。持续写入、同长度并发改写和生产格式识别仍需独立验证。生产加载逻辑不使用此回退。

### 文件与内存入口的选项边界

`run_library_layout.sh` 在独立进程中运行 `options`，用原生驱动和预加载测试库分别对照两个入口。两份已知 CUBIN 各测五种设置，共 40 组。未注入已知预算。成功时检查 LAZY 加载无增长、两个 context 各自首次查询的增量、seed 大小与首字节及卸载回收。输入数据一直保留到卸载。失败时检查返回码与显存基线。

| option | 参数 | 文件入口 | 内存入口 |
|---|---|---|---|
| 0 | 默认 | 成功 | 成功 |
| 1 | `CU_JIT_OPTIMIZATION_LEVEL=3` | 成功 | 成功 |
| 2 | `CU_LIBRARY_BINARY_IS_PRESERVED` | `CUDA_ERROR_INVALID_VALUE` | 成功 |
| 3 | 非法枚举值 `CU_LIBRARY_NUM_OPTIONS` | `CUDA_ERROR_INVALID_VALUE` | `CUDA_ERROR_INVALID_VALUE` |
| 4 | 全零的 `CUlibraryHostUniversalFunctionAndDataTable` | 成功 | 成功 |

文件入口不能无条件转调内存入口，否则第 2 项会把参数错误改成成功。私有副本回退候选仍限无选项的受控样本。这里未验证非空表、组合选项、PTX 编译效果或其他驱动。

### 同长度原地改写

`rewrite` 从布局矩阵复用两份等长 CUBIN。两者的 seed 均为 64 KiB，未初始化的 payload 分别为 1048576 和 2097153 字节，实测驻留分别为 2 和 6 MiB。测试先确认文件长度相等，并选择前后都有差异的切分点。在两段读取之间，写线程用一次 pwrite 原地替换全部内容，不截断文件。夹具要求混合副本与两份完整样本均不同。

- 两个方向各改写一次时，首次回读不匹配，第二次得到新样本。按私有副本的完整内容匹配已知预算，关闭源描述符后加载。在 2 至 4 MiB 余量下，新样本为 6 MiB 时拒绝，为 2 MiB 时放行。释放填充后检查两个 context 的符号大小、初值、实际增长与卸载回收。
- 两个方向每次复制都改写时，两次尝试耗尽后输出 `accepted=-1`。夹具不调用加载入口，检查预算绑定计数与显存基线不变。

四组只覆盖受控交错。写线程在每次回读前已经结束。任意并发写入仍可能让两次读取获得相同的混合内容。生产实现需要从实际交给驱动的不可变副本判断支持范围和成本，不能把回读一致视为原子快照证明，也不能把夹具停止加载直接映射成驱动错误。

### 私有副本直接估算

`run_library_layout.sh` 在上述四种路径之外增加 `copy`，48 份文件各测一次，布局矩阵共 240 组。测试在加载前读取私有副本，按实际长度解析 ELF64 节表，从当前设备查询最小分配粒度。传给 `cuLibraryLoadData` 的同一块内存保留到卸载，期间夹具不修改内容。回调只对该指针返回解析结果。等长改写和封存失败的私有副本分支也使用此路径。

对照用的 readelf 估算只控制测试余量和预期结果。每组检查 C 解析结果与对照一致、低余量时拒绝且实占不变、释放填充后重试成功、NVML 实际增量与估算相等、卸载后回收。另检查截短文件头、缺失节表和非 2 MiB 粒度返回不支持。

仅针对夹具生成的 ELF64 小端 CUBIN。测试要求两个全局段各自不超过 256 MiB，仅按节名、类型和大小推算，不能验证任意镜像的全部驻留成本。未识别时返回 0 会使夹具停止，未定义生产回退。输入长度来自夹具持有的副本，不能从通用 CUDA 裸指针推断。未覆盖 PTX、fatbin、其他驱动或多库并发。

### 临时文件入口直接估算

`run_library_layout.sh` 另建一份不含预算回调的测试库。仅在这份副本的 `cuLibraryLoadFromFile` 中，对无选项的受控普通文件尝试复制至 memfd，封存后只读映射并解析。原生文件入口使用同一份快照的 /proc/self/fd 路径。驱动返回后关闭描述符，原有加载后检查成功才按库句柄和当前设备记录预算。复制和解析发生在显存采样前。

每份样本增加两个独立进程，布局矩阵共 336 组。两组均不设置路径预算，并要求回调绑定计数为零。

- `sealed` 在余量小于预测值时要求首次查询返回显存不足、输出清零且用量不变，释放填充后重试。
- `sealed-fit` 在足额时要求首次查询直接成功。两组均核对符号、真实增量及卸载回收。

该临时库只用于单卡 LAZY 夹具。封存或解析失败时仍走原路径且不预记成本，不能保证首次限额。封存只保证解析和加载使用同一份内容，不能保证复制时没有并发改写。尚未覆盖快照路径不可用、特殊文件、无当前 context、跨设备、并发卸载及 EAGER 驻留。生产文件入口不变。

### 普通释放、显式池释放与首次物化重叠

在 1024 MiB、非超售的隔离环境执行 `bash run_library_first_global.sh --pool-overlap`。临时构建关闭 PTX 预测，在首次查询返回和后采样之间让另一线程执行普通释放或池释放。沿用生产的采样、缓存和准入逻辑。单变量 128 MiB、多变量 192 MiB，余量分别约 64 MiB 和 160 MiB。前 12 组覆盖无释放对照、普通释放、异步释放、单池全部或部分释放、双池 trim 和销毁。要求余量不足时返回显存不足、余量不变，释放填充后重试成功并回收。GTX 1050 Ti、580.196.07 上仅跟踪池释放时，普通释放的两组仍能超额。加入同步释放跟踪后，前 10 组均通过。

cuMemFree 和 cuMemFree_v2 共用同步释放路径，进入驱动前记录在途数量，成功后先记录完成次数再退出。当前 context 无法证明指针归属，普通释放按进程跟踪，可能导致其他设备上的重叠样本也被丢弃。失败且完全处于采样窗口内的释放保留原始错误码，不改变完成次数。若释放跨过任一采样边界，成本学习采用失样保护。

新增的 async 和 multi-async 两组把池释放阈值设为零，用非阻塞流的主机回调暂缓执行。首次查询前已提交 cuMemFreeAsync，查询返回后由另一线程解除阻塞并同步该流。夹具核对同步前流尚未完成、同步后池保留量为零。只跟踪同步释放的版本两组都超额，加入异步记录后 12 组均通过。阻塞回调和主动同步只存在于夹具中。

生产路径按流保留最近一次异步释放的提交序号。成功同步只清除开始同步前已登记的对应记录。默认流按 context 区分，每线程默认流另按线程区分。销毁命名流时，在驱动复用句柄前将未完成记录转给所属 context。即使销毁失败，也需要后续 context 同步或清理来解除该保护。驱动桩覆盖错误流、错误 context、同步失败、同步中再次提交和销毁后地址复用。

第 13 组 query-only 在第二个 context 创建非阻塞流，分配 64 MiB 后提交异步释放，只轮询 cuStreamQuery 至成功并销毁流。第一个 context 接着物化 128 MiB 库，第二个 context 留约 224 MiB 余量再查询。旧版误拒，新版放行，余量恰好减少 128 MiB。驱动桩另测每线程默认流与传统默认流的区分、查询未完成、查询失败和查询时再次提交。查询成功只清理调用前已登记的对应流记录。

第 14、15 组 event-query、event-sync 在异步释放之后记录本地事件，分别只轮询 cuEventQuery 或调用 cuEventSynchronize。两组都要求后续查询成功且余量恰好减少 128 MiB。事件完成只证明记录前对应流的释放已完成。驱动桩覆盖重录、并发记录、查询期间重录、句柄复用、错误返回、每线程默认流及后续释放。

第 16、17 组 retire-stream、retire-context 只在临时构建中插入同步点。驱动接受异步释放后，另一个线程在登记发布前销毁命名流或默认流所属的临时 context。命名流销毁后同步原 context，临时 context 销毁后切回第二个 context。两组均要求 128 MiB 查询成功、扣费准确并且卸载后回收。句柄复用、销毁失败、最终和非最终 detach 由驱动桩控制。销毁开始后新进入的调用保守保留，避免旧清理删除同地址的新记录。

第 18 至 20 组 lag-zero、lag-partial、lag-once 在临时构建中只修改首次物化后的进程读数，分别隐藏 128 MiB、96 MiB 或仅首次隐藏 128 MiB。设备总量使用同一 NVML 设备的原生 v2 读数。GTX 1050 Ti、580.196.07 上三组都读取两次进程用量，旧版在余量不足 64 MiB 时放行，修复后拒绝、余量不变，解除压力后可重试。该实验模拟读数滞后，不能推断自然发生频率。

第 21 至 24 组 late-pool、multi-late-pool、late-stream、late-event 先在高阈值下完成异步释放，再把阈值调为零。在第一次物化窗口中由另一个线程同步 context、流或事件。后两组还要求查询成功时保留量仍为 128 MiB，同步后才降为零。全程不调用显式 trim。多变量用例验证 192 MiB 物化被回收抵消 128 MiB 后，不能按 64 MiB 准入。旧版四组都超额，修复后四组拒绝并可重试。

第 25 至 29 组 both-lag-zero、both-lag-partial、both-lag-multi、both-lag-blocked 和 both-lag-tail 在首次物化后同时压低进程和设备 NVML 读数，保留原生 CUDA 可用量。单变量组隐藏全部或 96 MiB 增长，多变量组把 192 MiB 报成 128 MiB。第二个 context 分别剩约 64 MiB 或 160 MiB，均须拒绝、余量不变，解除压力后重试成功。这是可控失真注入，未测自然发生频率。

blocked 在查询前阻塞同 context 的非阻塞流，在原生物化前确认流尚未完成并放行。tail 在原生物化后才阻塞，返回应用后确认流尚未完成再放行。两组分别验证前、后采样未等待该流。不能把放行一直推迟到整个物化返回，GTX 1050 Ti、580.196.07 上新旧版在这种安排下都超时。

仅在未测量或使用临时预算、释放窗口干净且捕获未开启时，用原生 cuMemGetInfo_v2 的可用量降幅补充设备 NVML 读数。两者只用于识别进程增量偏小，不直接充当库成本。进程复采仍矛盾时沿用临时预算。原生查询可能报告先前异步错误，缺少前置读数时沿用原有 NVML 判断。其他进程增长或无关同步可能导致保守误拒。所有读数同时滞后、同一窗口内回收抵消增长或后续准入时仍未报告实占，仍无法仅凭差值保证精确限额。没有预测预算的首次物化也没有事前上界。

跨进程事件、无法确认所属 context 的事件、捕获期间的记录和跨 Graph 启动的完成通知都不用于冲销。此时仍需成功查询原流或同步流、context 才能恢复学习。事件表容量不足时同样保守处理。

待完成记录会暂停整个进程的首次驻留成本学习，已有预算仍可用。只查询 CUDA 事件、只同步其他流或未观察到同步时可能保守误拒。无法建表或丢失流归属且无法继续按流追踪时，保守状态可能持续到进程退出。同步完成也不能证明 NVML 已更新，或池中空闲物理页此后不会被驱动回收。

生产路径在显式 cuMemPoolTrimTo 和 cuMemPoolDestroy 调用期间记录在途数量及成功完成次数。设备归属未知时影响所有设备。任一采样边界有在途释放，或中间有成功释放，均不学习净增量。没有已有预算时沿用失样保护。不会按 trim 请求量退账，也不会枚举并访问其他线程的池句柄。成功但未释放的调用可能导致保守拒绝。驱动内部自动回收、延后到销毁返回之后才释放的 backing、未经过这些入口的变化仍不在此保证内。

### 首次驻留后 NVML 连续失样

`test_driver_growth_limit` 的 `library_lost_post_sample` 用无 GPU 驱动桩复现。配额 512 MiB，单个 context 驻留 64 MiB。第一次查询已成功，后采样分别注入计算进程列表、图形进程列表和设备句柄错误。未知成本时在同一设备锁内最多读取四次完整视图。能恢复就沿用原基线，全部失败后保留待确认状态。已有驻留记录仍可复用，其他 context 在无法取得完整视图时返回显存不足。

恢复后，若还没有可靠成本，以当前进程实占作为临时请求量。无法单独识别进程时使用配额视图中的实占。临时请求量仅参与本次准入，不写入共享账本，也不把跨调用的用量差当作库成本。夹具验证余量 32 MiB 时拒绝，另一个 context 成功测得 64 MiB 后，第三个 context 在正好 64 MiB 余量时可以通过。另测卸载、销毁最后一个 context、两个 context 连续失样及第二个调用返回前销毁第一个 context。

这个估计依赖同设备各 context 的驻留成本相近，且 NVML 已报告存活副本。进程内其他分配和无法区分的同配额进程会抬高临时请求量，可能导致误拒。枚举成功但读数滞后、同一窗口内池释放抵消增长、首次使用前没有预算等情况仍无法保证精确限额。双池实验注入自己的配对采样和恢复逻辑，其结果不能用于证明这条生产失样路径。

### 内存 PTX 的链接预测与原始输入对照

在空闲单卡上运行 `bash run_library_ptx.sh`。默认启动 102 个独立进程。48 份布局样本复用 CUBIN 测试的 PTX 生成器，另两份使用冷查询测试的单变量和双变量原文。每份分别执行原生加载和预测后加载。预测组把 PTX 副本交给 cuLink，在销毁链接状态前解析输出 CUBIN。两组都将原始 PTX 交给 cuLibraryLoadData。逐组比较返回码、两个 context 各自首次驻留的 NVML 增量、符号大小和卸载回收。额外两组验证无效 PTX 的延迟错误。

在 1024 MiB、禁用超售的隔离环境中加 `--admission`，共 209 组。默认构建生产库，也可以传入 `--admission /绝对路径/libvgpu-control.so`。生产库先完成原生加载和已有增长检查，再用当前设备对夹具提供的 PTX 做一次额外链接。只在链接、解析和清理成功后按库和设备记录成本。无预算回调。50 份样本各测低余量拒绝后重试和足额放行。PTX_COST 仅给测试进程设置填充量与预期值。另检查一组无效 PTX，以及约 160 MiB 余量下双变量的直接查询、枚举后查询、常量属性后查询、取模块、查询缺失符号和只查大小。输出中 link=-1 表示探针本身未显式链接，expected 为探针的预测值或对照值，0 表示未设置。

GTX 1050 Ti、580.196.07、CUDA 12.9 的 LAZY 对照中，50 份预测与实占相等。单变量为 128 MiB，双变量为 192 MiB。无效输入显式链接返回 218，原始加载仍成功，首次查询才返回 218。双变量查询缺失符号时，低余量先返回显存不足，释放填充后才返回找不到符号。该顺序变化与足额时缺失符号后的重复准入需要分别评估。

link_ns 记录独立预测组从创建链接状态到销毁的耗时，含解析，不包含加载及首次查询，未清空驱动缓存。额外 JIT 有成本且可能提前遇到编译错误。生产预测只处理原生加载成功、无选项、跳过前导空白、行注释和块注释后以 `.version` 和空格或制表符开头、含前缀的全文小于 16 KiB、含 `.global` 且不含 `.managed` 的 PTX。要求当前设备受限、驱动 API 版本 13000、计算能力 6.1、粒度 2 MiB、LAZY 模式且未观察到加载增长。API 版本不能区分驱动补丁版本。未命中条件或链接失败时保留原生结果和已有学习逻辑，首次驻留仍可能超额。历史池实验在临时构建中关闭预测，避免混淆实测增量与预置成本。

冷查询脚本另测 header-direct 和 header-size 的单变量、双变量组合。前缀包含空白、行注释、CRLF 和块注释。保留完整 PTX 传给链接器。测试要求约 160 MiB 余量可容纳 128 MiB 单变量，拒绝 192 MiB 双变量并在移除填充后重试成功。

file-direct、file-size 将同一份含前导注释的 PTX 写入独占临时文件，文件末尾不附加零字节，使用 cuLibraryLoadFromFile 原生入口。满足上述预测条件时，加载和预算链接使用同一份封存快照，只有链接器的私有文本副本需要补零。文件中间含零、不能封存或不支持的输入保留原始文件路径。原生加载失败时不做预测。GTX 1050 Ti、580.196.07 上旧版两组双变量均超额，新版两组均拒绝，单变量仍可用。

驱动桩还检查辅助显存查询报 CUDA_ERROR_LAUNCH_FAILED、原生取模块返回 CUDA_ERROR_ILLEGAL_ADDRESS 时，保留原生错误及未写入的输出，释放设备锁后可重试。该测试不能证明额外驱动调用不会改变真实异步错误的报告时机。
