/*
 * Copyright 2026 coldzerofear
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Whether a kernel launch is skipped by the SM token bucket because it is
 * being CAPTURED into a graph rather than run. Pure, so the no-GPU tests run
 * the shipped decision.
 *
 * A kernel launched into a capturing stream does not execute; its cost is
 * already part of the graph's (walk_graph_nodes / capture_graph_cost at
 * instantiate) and is charged when the graph is launched. Charging it here
 * too is a double charge that makes graph-heavy start-up (vLLM,
 * torch.compile) sleep for nothing and run up token debt.
 *
 * `query_ok` is whether cuStreamIsCapturing was available and returned
 * CUDA_SUCCESS; `status` is the capture status it reported. Anything but a
 * successful answer of "capturing" charges: this is the opposite of
 * stream_is_capturing(), whose "error means capturing" keeps the library from
 * injecting events into a live capture. Here an error that skipped the charge
 * would be a way around the limit, so it is charged (at worst twice).
 * INVALIDATED counts as capturing: the driver refuses that launch and the
 * kernel never runs. */
#ifndef VGPU_CAPTURE_CHARGE_H
#define VGPU_CAPTURE_CHARGE_H

#include "include/cuda-subset.h"

static inline int capture_launch_uncharged(int query_ok, CUstreamCaptureStatus status) {
  return query_ok && status != CU_STREAM_CAPTURE_STATUS_NONE;
}

#endif /* VGPU_CAPTURE_CHARGE_H */
