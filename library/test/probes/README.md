# Probes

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

Run `probe_async_pool_quota{,_ptsz} default|explicit idle|live|same|wait|independent|capture|race|undo`.
Without preload it checks the driver's reuse/growth behavior; with preload,
use a 1024 MiB quota without overselling. The probe leaves 34 MiB of quota room
with one 64 MiB pool block reserved. Its preload assertions describe the
current baseline, including false OOMs for `idle`, `same` and `wait`. `undo`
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
`probe_device_malloc_heap /var/tmp/heap.cubin used|used64|unused "$gpu_uuid" [within|over]`
in fresh processes, with `CUDA_MODULE_LOADING=EAGER` and `LAZY`. For each,
compare native against 3072 and 512 MiB preload cases in a private config.
The two functions are in the same cubin and both must read back 73. The probe
samples NVML through context destruction and reports `exceeded=1` if actual
residency exceeds the CUDA quota view. This reproduces the open admission gap;
a successful probe execution can report an overage when no expectation is
specified. Use `used64` to exercise a 64-byte allocation. Use `within` or
`over` to assert the expected quota comparison after synchronization.
Set `VGPU_PROBE_HEAP_GRAPH=1` to capture the kernel and sample after capture,
instantiation, upload, and launch. Set `VGPU_PROBE_HEAP_SAME_LIMIT=1` to
record the result of setting the effective limit again at the observation
points outside capture. Repeat with this option unset to measure residency
without the extra driver calls.

Use `VGPU_PROBE_HEAP_BYTES` to request a specific positive size in bytes, or
`VGPU_PROBE_HEAP_DEFAULT=1` without a byte request to leave the default limit
untouched. The probe reports the driver readback. For the controlled
two-context comparison, use `VGPU_PROBE_HEAP_PEER=1` with `used64` and
`unused` in separate processes. Use an idle GPU and, with preload, sufficient
quota for both contexts (1536 MiB for the 512 MiB heap on the Pascal fixture).
This mode allocates 64 MiB in the peer, checks the target's same-value setter
before and after first use, and verifies that the first-use PID increase
matches the decrease in available memory. It also checks that the unused
peer stays mutable after target execution and that destroying the peer does
not change the target's setter result. The exact view comparison in this
mode is for the controlled fixture with adequate headroom.

With `VGPU_PROBE_HEAP_PEER=1`, set `VGPU_PROBE_HEAP_PEER_INTERLEAVE=alloc`
or `free` to put the peer allocation or release between the target's
first-use return and its accounting sample. With the 512 MiB Pascal heap,
`VGPU_PROBE_HEAP_PEER_MATCH=1` changes the peer allocation to 514 MiB.
Run `alloc` with `unused` and `free` with `used64` to verify that the
process and quota deltas can fully imitate or hide the target's first
backing. The probe separately checks the two contexts' setter results.

Add `VGPU_PROBE_HEAP_ISOLATED_SAMPLE=1` to first take a bounded sample
with the peer operation deferred. The probe verifies distinct CUDA
context IDs where supported, the expected PID and quota changes, and
the same quota headroom from the peer context before allowing its
allocation or release. The 250 ms cap is a measurement deadline, not
an assumption about NVML publication latency.

In a private one-device preload fixture, set `VGPU_PROBE_HEAP_DEVICE_LOCK`
to the actual device lock file, typically `/tmp/.vgpu_lock/vgpu_0.lock`
in local mode. With peer interleaving enabled, the probe holds the same
OFD record lock and runs the peer operation on another thread in the same
process. It samples NVML while the lock is held, then verifies completion
and residency after releasing the lock. The current production baseline
expects allocation to wait and free to finish under the lock. Compile
with `-pthread` when building this probe manually.

For the test-only CUDA free candidate, compile `heap_free_lock_candidate.c`
with the CUDA driver headers, `-shared -fPIC`, and `-ldl`. Preload it
before libvgpu-control and set `VGPU_PROBE_HEAP_SERIALIZE_FREE=1`.
With `VGPU_PROBE_HEAP_PEER_INTERLEAVE=free` and
`VGPU_PROBE_HEAP_PEER_MATCH=1`, the probe expects the peer free to wait
until the sampling lock is released, then drop residency by 514 MiB.
`VGPU_PROBE_HEAP_CHECK_INVALID_FREE=1` checks the downstream invalid
pointer return. Use `VGPU_PROBE_HEAP_PEER_INTERLEAVE=destroy` with the
device lock option to check the separate context teardown path.

Set `VGPU_PROBE_HEAP_SERIALIZE_DESTROY=1` with the test interposer and
`destroy` to require the peer teardown to wait for the sample.
`VGPU_PROBE_HEAP_CHECK_INVALID_DESTROY=1` checks the original null-context
return. To probe lock re-entry, set `VGPU_PROBE_HEAP_OUTER_LOCK=1` and the
device lock path with no peer. This holds a separate OFD lock across the
public first-use call and reports its duration and CUDA result. Use an
external timeout. This is a negative lock-ordering check, not a way to
protect production launches.

For the separate Vulkan release probe, build a private test library with
`-DVGPU_TEST_HEAP_VULKAN_FREE_LOCK` in `CMAKE_C_FLAGS`. Run
`vk_free_lock_probe DEVICE_LOCK_PATH wait` with that layer and the
1536 MiB fixture. The unmodified-versus-test comparison uses the same
probe without `wait` for the baseline. Set
`VGPU_PROBE_HEAP_PEER_MATCH=1` for 514 MiB instead of 64 MiB.

To test actual lock-token ownership, build a separate library with
`-DVGPU_TEST_HEAP_TOKEN` in `CMAKE_C_FLAGS`, and build the probe with
`-pthread -rdynamic` so the library can call the probe's test callback.
Preload `heap_free_lock_candidate.so` ahead of this library. For each
test, initialize a fresh file with one native-endian 64-bit value of
538968064, and set `VGPU_TEST_HEAP_TOKEN_FILE` to that path. Use
`VGPU_PROBE_HEAP_PEER=1`, `VGPU_PROBE_HEAP_PEER_INTERLEAVE=free`,
`VGPU_PROBE_HEAP_PEER_MATCH=1`, and the actual
`VGPU_PROBE_HEAP_DEVICE_LOCK` path. Run `used64` at 1536 MiB
with `CUDA_MODULE_LOADING=EAGER` and `LAZY`, with and without
`VGPU_PROBE_HEAP_GRAPH=1`. The probe starts the peer free from the
callback inside the hook, verifies it is still waiting, then confirms
publication and the peer's 514 MiB release. The record is fixture state
and is independent of the production quota view.

For the actual shared ledger experiment, build the library with
`-DVGPU_EXPERIMENTAL_HEAP_LEDGER -DVGPU_TEST_HEAP_LEDGER` in
`CMAKE_C_FLAGS` and set `VGPU_EXPERIMENTAL_HEAP_LEDGER=1` for both
probe processes. Preload only that library. Use a fresh private
1536 MiB fixture with the same UID and one CUDA context per process.
Pass `--real-ledger --reservation-bytes 538968064` to the Python
controller. The `--pause-handoff`, `--lose-backing-sample`, and
`--unused` cases check publication, recovery, and teardown respectively.
This scope is the GTX 1050 Ti fixture on 580.196.07, with a 512 MiB
explicit heap, ordinary default-stream launch and Graph instantiate
with flags zero. The runtime switch requires the experimental build.

For independent reservations inside one PID, run
`probe_heap_context_concurrency CUBIN GPU_UUID direct|graph one|both`
under the same private 1536 MiB configuration. Two CUDA threads submit
at a barrier, with either one or both heaps used. The probe checks
two charges, unchanged headroom as backing replaces those charges,
and refunds when the two contexts are destroyed out of order.
Use `loss` with `VGPU_TEST_HEAP_HANDOFF_SAMPLE_LOSS=1` to test that peer
teardown invalidates the pending sample and that owner teardown restores
headroom. The Python controller's `--kill-owner reserved|uncertain`
asserts recovery from SIGKILL. The uncertain case requires
`--lose-backing-sample` and the interleave backing size.

For the mixed-process fixture, activate the actual vGPU Vulkan layer
and supply `--vulkan-peer /path/to/vk_free_lock_probe` with
`--real-ledger --pause-handoff large`. A separate Vulkan process holds
16 MiB, attempts a large allocation while CUDA holds a reservation, then
queues its release before publication. The release waits for the device
lock. The controller checks that only that Vulkan release increases
headroom.

To run the same-PID Vulkan fixture, compile
`probe_device_malloc_heap.c` with `-DVGPU_PROBE_HEAP_VULKAN -rdynamic`,
the repository Vulkan probe headers, and `-ldl`. With the actual
experimental vGPU layer active, set `VGPU_TEST_HEAP_MIXED=1` and run
`used64` in the 1536 MiB configuration. The test allocates 514 MiB
in Vulkan and queues its free from the library's test callback while CUDA
holds the device lock. With `VGPU_TEST_HEAP_HANDOFF_SAMPLE_LOSS=1` it
instead releases after the missing sample and verifies that the reserve
cannot be settled from the now-ambiguous PID delta.

The context concurrency probe also accepts `primary-reserved`,
`primary-backed`, and `primary-loss`. Use the sample-loss switch for
`primary-loss`.

Run `async`, `async-legacy`, `async-ptds`, `async-foreign`, and
`async-retired` with a 1536 MiB quota, both `direct` and `graph`, and
both CUDA module-loading modes. An application event behind a blocked
callback witnesses completion independently of the ledger. The foreign
case submits from a different current context on the same device. The
retired case destroys the stream while the callback is still blocked.
The legacy and PTDS cases pass a null stream to their respective ABI
entry points. Both implicit streams and the retired stream require a
successful application `cuCtxSynchronize` on the owning context. The
probe checks that synchronizing the other context leaves the fence in
place. A live explicit stream can complete through a nonblocking query.
The probe compares restored quota byte for byte with actual NVML
reclamation, including any storage kept by the pool until trim.

`async-capture` verifies that the captured graph still contains exactly
the allocation and free nodes, can execute unchanged, and provides no
evidence for a heap settlement. The library adds no capture nodes and
forces no synchronization. Use `VGPU_TEST_HEAP_ASYNC_TRACE=1` in the
test build to see the stream classification and completion markers.

An optional build with `-DVGPU_PROBE_HEAP_CUPTI`, the local CUPTI headers,
and `libcupti.so.12` records MEMORY2 activity and context IDs. Use only
the headers paired with the local CUPTI library. The ordinary build
has no CUPTI dependency. The tracing build flushes activity before
and after first use, after synchronization, and after teardown, and
fails the probe if CUPTI reports dropped records.

Run `check_device_malloc_heap_shared.py` under the same preload and private
quota configuration used for the probe. It starts a target and an observer
under that configuration and controls the probe checkpoints over stdin.
For the 1536 MiB old-library baseline:

```sh
python3 library/test/probes/check_device_malloc_heap_shared.py \
  ./probe_device_malloc_heap /var/tmp/heap.cubin "$gpu_uuid" \
  --quota-bytes 1610612736 --reservation-bytes 0
```

Repeat with `CUDA_MODULE_LOADING=EAGER` and `LAZY`, independently selecting
`--graph` and `--unused`. For a candidate library, pass the expected setter
reservation as `--reservation-bytes`. A pre-use sample checks that the
reservation remains charged through module loading and capture. The
first-use check expects the observed real growth minus the consumed
reservation, with the observer's own residency unchanged. The unused case
expects its reservation to persist until target exit. For a measured budget
envelope, pass `--heap-bytes` and `--max-backing-overhead-bytes`; the bound is
relative to the driver readback. Checkpoints compare stable views with both
processes alive and do not resolve ordering between the checkpoints.

Pass `--interleave-backing-bytes 538968064` for the 512 MiB Pascal fixture
to interleave actual allocations in the observer with the target. The
controller tests a request 32 MiB above the expected post-backing headroom
before first use. While the target is paused just after launch or
instantiation returns, the controller requires that request to fail and
one 32 MiB below the expected headroom to succeed. Each successful request
is freed and the observer's view must recover. The larger request is
expected to fit before first use on the old library with no reservation.
With a full reservation it should be refused before and after first use.
The checkpoints surround the public CUDA call. A candidate implementing
settlement inside the hook needs an additional internal test synchronization
point to exercise the interval before publication.

The standalone `heap_handoff_candidate.c` interposer provides that point
for the controlled Pascal experiment. Compile it with the CUDA 12.9 driver
headers and the Linux driver library:

```sh
cc -O2 -Wall -Wextra -shared -fPIC -I"$CUDA_HOME/include" \
  library/test/probes/heap_handoff_candidate.c -o candidate.so \
  -ldl -l:libcuda.so.1
```

Use a fresh eight-byte zeroed state file per run and set
`VGPU_TEST_HEAP_HANDOFF_FILE` to its absolute path. Preload the interposer
before the archived vGPU library in the private fixture. It handles the
512 MiB request, the observed 514 MiB backing, and only the launch,
instantiation, allocation, and quota view entry points used by this
fixture. Run the shared controller with `--reservation-bytes 538968064
--interleave-backing-bytes 538968064 --pause-handoff large`, then with
`--pause-handoff small`. Repeat in EAGER/LAZY with and without `--graph`.
The allocator must report the contended lock before publication and may
only complete after the controller tells the target to publish.

For a separate 768 MiB private configuration, use
`VGPU_PROBE_HEAP_TIGHT_SETTER=1` and `used64 ... within`. The probe allocates
a 320 MiB filler, expects the setter to return OOM while the limit, PID
residency, and headroom stay unchanged, frees the filler, and retries in
the same context. Run the same test with and without the interposer, using
a fresh configuration when changing quotas.

The controller also verifies that the observer's headroom recovers after
target context destruction while the target process is still alive.
With the test interposer, run the shared controller with the nonzero
reservation and `--unused` to exercise an unconsumed reservation. Run
with `--interleave-backing-bytes 538968064 --lose-backing-sample` instead
to suppress the candidate's post-driver sample. In that case the small
allocation is expected to remain blocked by the conservative accounting
until the context is destroyed. The injected loss affects the interposer
only and does not cause host NVML queries to fail.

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
