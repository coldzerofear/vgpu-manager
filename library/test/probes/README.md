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
| `probe_library_residency` | At which API boundaries does a CUDA library allocate and release memory? | Prints samples for EAGER and LAZY. Use `file` for `cuLibraryLoadFromFile` or `split` for two GPUs. With preload, one visible GPU and EAGER mode, `quota` checks rejection, unchanged current context, recovered headroom and successful retry. Set `VGPU_PROBE_LIBRARY_GETPROC=1` to cover procedure lookup |
| `probe_array_residency` | How much device memory do narrow and tall CUDA arrays commit? | Prints residency before and after destruction. With `quota`, requires OOM and restored headroom, then checks that retry succeeds after releasing the filler. Select `3d-api` for `cuArray3DCreate` or `mipmap` for an eight-level mip chain |
| `probe_launch_stack_quota` | When does a large local frame increase the context stack? | Run with EAGER and LAZY. `preflight` measures an explicit raise and restore. `graph` samples capture, instantiate, upload and launch, and `graph-foreign` instantiates with another context current. With preload, `graph-quota` and `graph-foreign-quota` check OOM, cleared exec, restored stack and headroom, and correct output after retry. `quota` reproduces the remaining ordinary launch gap |
| `probe_graph_conditional` | Do conditional nodes and their body graphs exist on this driver, when do their kernels grow the stack, and does admission cover every body? | Ample runs verify outputs and stack growth at instantiate for `if`, `ifelse`, `switch`, `while`, nested conditionals, child graphs, captured bodies, and `destroy-node`/`destroy-graph`/`destroy-stress`/`restrict`; `v2` selects `cuGraphAddNode_v2`. Under preload, `tight` refuses with OOM before any growth, leaves outputs zero and stack/headroom unchanged, then succeeds with correct outputs and a restorable stack after the filler is freed |
| `probe_graph_stack_owner` | Do graphs whose kernel or child context ownership is null, implicit, or in another context extend the right stack? | Ample runs print the resolved context and match native output; with preload, `tight` refuses before materialization, keeps the other context's stack unchanged, and succeeds with correct outputs after the filler is freed for `kern-null`, `func-ctx-null`, `kern-ctx`, `graph-move`, `graph-clone` and `cond-cross` |
| `probe_pool_reuse` | How the graph pool reuses memory inside a graph and across graphs, and whether the library's checks agree. Run by hand, with and without the library: see 6.14 and 6.15 for the commands and the known refusals | Prints; `recapture` returns 1 when the second capture is refused. `model N` and `dagmodel N` compare `include/graph_pool_sim.h` with the driver, on one dependency line and on random graphs |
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

Run `probe_explicit_pool_device` directly from the build's `test/probes`
directory under `LD_PRELOAD=libvgpu-control.so` in an isolated configuration
with each GPU's quota below its physical free memory. Set different quotas
with `CUDA_MEM_LIMIT_0` and `CUDA_MEM_LIMIT_1` when creating the configuration
from the environment. Repeat after reversing CUDA's visible device order.

For ordinary launches, run both `probe_launch_stack_quota` and
`probe_launch_stack_quota_ptsz` in EAGER and LAZY modes. Set
`VGPU_PROBE_LAUNCH_EX=1` to use `cuLaunchKernelEx` and
`VGPU_PROBE_LAUNCH_STREAM=1` to use an explicit nonblocking stream. Run without
arguments on the native driver and with `quota` under preload. The quota check
asserts rejection before any output is written and clears the output again
before verifying the retry. Until ordinary launch admission is implemented,
the quota check is expected to fail after observing a successful submission.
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
