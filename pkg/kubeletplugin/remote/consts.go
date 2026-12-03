/*
Copyright 2026 coldzerofear

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

// Package remote implements the k8s control-plane side of the remote GPU
// (lupine-backed) data path: the `--plugin-mode=inject` consumer-node driver, and the
// shared vocabulary (device attributes, node labels, env names, artifact
// layout) that the server-side publisher must agree on. Design reference:
// docs/remote_gpu_k8s_integration_design.md (v2.0 model: no separate remote
// pool — the node's existing devices carry an accessMode attribute and the
// pool's node scope is widened to the reachability zone).
//
// This package must not import pkg/kubeletplugin: the server-side publisher
// imports this package from there, and a reverse edge would be a cycle.
package remote

import "github.com/coldzerofear/vgpu-manager/pkg/util"

const (
	// Device attributes are published unqualified, i.e. under the driver's
	// own domain, like every other attribute of this driver; CEL reads them
	// as device.attributes["manager.nvidia.com"].<name>.

	// AttrAccessMode is always published: AccessModeLocal on nodes without
	// the RemoteGPUSupport gate (pool scoped to the node, prepared by the
	// local path — today's behaviour); AccessModeRemote on nodes with it
	// (pool scoped to the reachability selector, and EVERY consumer of the
	// device goes through lupine — including pods scheduled onto the GPU
	// node itself, design v2.1 D23). One device carries exactly one value.
	AttrAccessMode   = util.AccessModeAttribute
	AccessModeLocal  = util.AccessModeLocal
	AccessModeRemote = util.AccessModeRemote

	// AttrServerEndpoint is the lupine-server endpoint, verbatim (IP or domain,
	// optional scheme/port, design D3/§6.1). Published only for remote, and
	// only once the remote-agent reported it (design D26).
	AttrServerEndpoint = "serverEndpoint"
	// AttrAgentEndpoint is the remote agent endpoint, verbatim (IP or domain,
	// optional scheme/port, design D3/§6.1). Published only for remote, and
	// only once the agent reported its routable address (design D26).
	AttrAgentEndpoint = "agentEndpoint"
	// AttrNodeName is the node publishing the device. The webhook matches on it
	// to keep a remote request with a topology mode on one GPU server.
	AttrNodeName = "nodeName"

	// TaintKeyRemoteUnavailable marks a remote device whose endpoints are
	// not published yet (the agent has not answered, or lupine-server has
	// no routable address): NoSchedule until the next republish clears it.
	TaintKeyRemoteUnavailable   = util.DRADriverName + "/remote-unavailable"
	TaintValueRemoteUnavailable = "no-endpoint"

	// Capacity names, aligned with the local vgpu share semantics
	// (pkg/kubeletplugin/vgpu.go).
	CapacityCores  = "cores"
	CapacityMemory = "memory"

	// Existing attributes reused by the inject side (pkg/kubeletplugin/deviceinfo.go).
	AttrUUID              = "uuid"
	AttrMinor             = "minor"
	AttrMemoryRatio       = "memoryRatio"
	AttrCUDADriverVersion = "cudaDriverVersion"
	AttrDriverVersion     = "driverVersion"

	// AttrServerCUDAVersion is the CUDA version the node's lupine-server binary
	// was built with, read from its x-lupine-cuda-version header. Published only
	// after the server has answered. The driver ceiling above can be higher than
	// this, and the client artifact must stay below the lower of the two.
	AttrServerCUDAVersion = "serverCudaVersion"

	// The lupine client env injected into remote containers
	// (docs/lupine_env_reference.md §5): LUPINE_SERVER, LUPINE_SESSION,
	// LUPINE_WORKLOAD_ID and LUPINE_DISABLE_LOCAL.
	// LUPINE_DISABLE_LOCAL has had no effect since upstream lupine #721
	// (commit 0895213, v2.1.0): the client now treats a GPU as local only if
	// it can dlopen a real libcuda.so.1. What keeps remote containers off a
	// local GPU is NVIDIA_VISIBLE_DEVICES=void (the runtime injects no real
	// driver) plus an image that ships no real libcuda of its own.
	EnvLupineServer = "LUPINE_SERVER"
	// EnvLupineSession and EnvLupineWorkloadID both carry the session token,
	// always with the same value. The token travels to the server as the
	// connection id and the provider in library/ names the session directory
	// after it. Client shims up to lupine v2.1 read LUPINE_SESSION; since
	// v2.2 (upstream #1182) they read LUPINE_WORKLOAD_ID instead and, when it
	// is unset, fall back to the host boot_id, which the provider refuses
	// (fail-closed). Injecting both keeps either shim generation working, so
	// neither variable may be dropped while old shims can still be mounted.
	EnvLupineSession    = "LUPINE_SESSION"
	EnvLupineWorkloadID = "LUPINE_WORKLOAD_ID"
	// Deprecated: Lupine has removed environment variables and temporarily retained them for compatibility reasons
	EnvLupineDisableLocal = "LUPINE_DISABLE_LOCAL"

	// CDI vendor/class must match the values used by the local plugin
	// (pkg/kubeletplugin/cdi.go) so that all claim devices of this driver live
	// under one naming convention.
	cdiVendor     = "k8s." + util.DRADriverName
	cdiClaimClass = "claim"

	// RemoteLdPreload is the generated preload list shipped next to the
	// client shims and bind-mounted at /etc/ld.so.preload in remote pods.
	// The dynamic loader reads that file directly for every process (unlike
	// ld.so.conf.d, which only ldconfig consumes), and later
	// dlopen("libcuda.so.1") calls resolve to the already-loaded shim by
	// SONAME — no env and no ldconfig run needed.
	//
	// The client-shim init containers in
	// deploy/classic-remote/vgpu-manager-deviceplugin-consumer.yaml and
	// deploy/dra-remote/vgpu-manager-dra-remote-inject.yaml leave this file
	// (and its ".tmp" sibling) out of their artifact manifest; keep their
	// exclusion in sync when renaming it.
	RemoteLdPreload = "remote-ld.so.preload"
)
