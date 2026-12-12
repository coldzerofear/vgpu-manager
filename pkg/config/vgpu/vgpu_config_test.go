/*
Copyright 2024-2026 coldzerofear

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

package vgpu

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"unsafe"

	"k8s.io/apimachinery/pkg/util/runtime"
	"k8s.io/component-base/featuregate"

	"github.com/NVIDIA/go-nvml/pkg/nvml"
	"github.com/coldzerofear/vgpu-manager/pkg/config/node"
	"github.com/coldzerofear/vgpu-manager/pkg/device"
	"github.com/coldzerofear/vgpu-manager/pkg/device/manager"
	"github.com/coldzerofear/vgpu-manager/pkg/device/nvidia"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/stretchr/testify/assert"
	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/util/uuid"
)

func TestModifyDevicePublishesCompleteUpdate(t *testing.T) {
	path := filepath.Join(t.TempDir(), "vgpu.config")
	data := &ResourceDataT{}
	data.Devices[1].HardCore = 40
	if err := WriteResourceDataToDisk(path, data); err != nil {
		t.Fatal(err)
	}
	writer, err := NewMmapResourceData(path)
	if err != nil {
		t.Fatal(err)
	}
	defer writer.Close()
	reader, err := NewMmapResourceDataReadOnly(path)
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	if err := reader.ModifyDevice(1, func(*DeviceT) {}); !errors.Is(err, os.ErrPermission) {
		t.Fatalf("read-only mutation: %v", err)
	}
	func() {
		defer func() {
			if recover() == nil {
				t.Fatal("expected callback panic")
			}
		}()
		_ = writer.ModifyDevice(1, func(d *DeviceT) {
			d.HardCore = 90
			panic("failed update")
		})
	}()
	if got := reader.GetDeviceSnapshot(1); got == nil || got.HardCore != 40 || got.Seq != 0 {
		t.Fatalf("failed callback published data: %v", got)
	}
	reject := errors.New("reject update")
	if err := writer.ModifyDeviceContext(context.Background(), 1, util.RecordLockTimeout, func(d *DeviceT) error {
		d.HardCore = 99
		return reject
	}); !errors.Is(err, reject) {
		t.Fatalf("callback error = %v", err)
	}
	if got := reader.GetDeviceSnapshot(1); got == nil || got.HardCore != 40 || got.Seq != 0 {
		t.Fatalf("rejected update was published: %v", got)
	}
	if err := writer.ModifyDevice(1, func(d *DeviceT) {
		d.Seq = 15
		d.HardCore = 70
	}); err != nil {
		t.Fatal(err)
	}
	if got := reader.GetDeviceSnapshot(1); got == nil || got.HardCore != 70 || got.Seq != 2 {
		t.Fatalf("completed callback did not publish a stable config: %v", got)
	}
	snapshot := reader.GetResource()
	if snapshot == nil || snapshot.Devices[1].HardCore != 70 {
		t.Fatal("whole-region snapshot did not see the update")
	}
	if err := reader.Close(); err != nil {
		t.Fatal(err)
	}
	if err := reader.Reload(); !errors.Is(err, os.ErrClosed) {
		t.Fatalf("reload reopened a closed mapping: %v", err)
	}
	if snapshot.Devices[1].HardCore != 70 {
		t.Fatal("snapshot did not outlive the mapping")
	}
}

func TestConfigSnapshotRejectsUnfinishedUpdate(t *testing.T) {
	path := filepath.Join(t.TempDir(), "vgpu.config")
	data := &ResourceDataT{}
	data.Devices[1].Seq = 1
	if err := WriteResourceDataToDisk(path, data); err != nil {
		t.Fatal(err)
	}
	mapping, err := NewMmapResourceData(path)
	if err != nil {
		t.Fatal(err)
	}
	defer mapping.Close()
	if got := mapping.GetDeviceSnapshot(1); got != nil {
		t.Fatalf("unfinished update was exposed: %v", got)
	}
	if err := mapping.ModifyDevice(1, func(*DeviceT) { t.Fatal("called mutator for an unfinished update") }); err == nil {
		t.Fatal("unfinished update was silently overwritten")
	}
}

// TestResourceDataStructLayout pins the config-file ABI to the C side
// (library resource_data_t / device_t). Since WriteVGPUConfigFile now writes
// the Go struct's raw bytes directly, any drift in size/padding here would
// silently corrupt what the C reader parses.
func TestResourceDataStructLayout(t *testing.T) {
	if got := unsafe.Sizeof(VersionT{}); got != 8 {
		t.Fatalf("sizeof(VersionT) = %d, want 8", got)
	}
	// device_t is one cache line; resource_data_t = 128B header + 384B pod block
	// + 16*128B devices. Must match the C _Static_asserts in hook.h exactly.
	if got := unsafe.Sizeof(DeviceT{}); got != 128 {
		t.Fatalf("sizeof(DeviceT) = %d, want 128", got)
	}
	if got := unsafe.Sizeof(ResourceDataT{}); got != 2560 {
		t.Fatalf("sizeof(ResourceDataT) = %d, want 2560", got)
	}
	// Offsets pinned against the C layout (frozen header, seqlock word, devices[]).
	if got := unsafe.Offsetof(DeviceT{}.Seq); got != 0 {
		t.Fatalf("offsetof(DeviceT.Seq) = %d, want 0", got)
	}
	if got := unsafe.Offsetof(DeviceT{}.TotalMemory); got != 56 {
		t.Fatalf("offsetof(DeviceT.TotalMemory) = %d, want 56", got)
	}
	if got := unsafe.Offsetof(ResourceDataT{}.Magic); got != 0 {
		t.Fatalf("offsetof(ResourceDataT.Magic) = %d, want 0", got)
	}
	if got := unsafe.Offsetof(ResourceDataT{}.LayoutVersion); got != 4 {
		t.Fatalf("offsetof(ResourceDataT.LayoutVersion) = %d, want 4", got)
	}
	if got := unsafe.Offsetof(ResourceDataT{}.PodUID); got != 128 {
		t.Fatalf("offsetof(ResourceDataT.PodUID) = %d, want 128 (frozen header size)", got)
	}
	// The Vulkan switches sit after vmem_node, cut from the reserved area, so
	// devices[] stays at 512 and the size does not change.
	if got := unsafe.Offsetof(ResourceDataT{}.VMemoryNode); got != 424 {
		t.Fatalf("offsetof(ResourceDataT.VMemoryNode) = %d, want 424", got)
	}
	if got := unsafe.Offsetof(ResourceDataT{}.VulkanMemoryLimit); got != 428 {
		t.Fatalf("offsetof(ResourceDataT.VulkanMemoryLimit) = %d, want 428", got)
	}
	if got := unsafe.Offsetof(ResourceDataT{}.VulkanCoreLimit); got != 432 {
		t.Fatalf("offsetof(ResourceDataT.VulkanCoreLimit) = %d, want 432", got)
	}
	if got := unsafe.Offsetof(ResourceDataT{}.Devices); got != 512 {
		t.Fatalf("offsetof(ResourceDataT.Devices) = %d, want 512", got)
	}
	if MaxDeviceCount != 16 || UuidBufferSize != 48 || NameBufferSize != 64 {
		t.Fatalf("ABI constants drifted: MaxDeviceCount=%d UuidBufferSize=%d NameBufferSize=%d",
			MaxDeviceCount, UuidBufferSize, NameBufferSize)
	}
	if int64(unsafe.Sizeof(ResourceDataT{})) > ConfigFileSize {
		t.Fatalf("sizeof(ResourceDataT)=%d exceeds ConfigFileSize=%d", unsafe.Sizeof(ResourceDataT{}), ConfigFileSize)
	}
}

func Test_WriDriverConfigFile(t *testing.T) {
	driverVersion := nvidia.DriverVersion{
		DriverVersion:     "",
		CudaDriverVersion: nvidia.CudaDriverVersion(12020),
	}
	config, err := node.NewNodeConfig(
		node.WithNodeNameOption("testNode"),
		node.WithDeviceCoresScalingOption(1),
		node.WithDeviceMemoryScalingOption(1),
	)
	if err != nil {
		t.Fatal(err)
	}
	gpuUUID0 := "GPU-" + string(uuid.NewUUID())
	gpuUUID1 := "GPU-" + string(uuid.NewUUID())
	devices := []*manager.Device{
		{
			GPU: &manager.GPUDevice{
				GpuInfo: &nvidia.GpuInfo{
					Index: 0,
					UUID:  gpuUUID0,
					Minor: 0,
					Memory: nvml.Memory{
						Total: 12288 << 20,
					},
					ProductName: "Nvidia RTX 3080Ti",
				},
				NumaNode: 0,
				Healthy:  true,
			},
		}, {
			GPU: &manager.GPUDevice{
				GpuInfo: &nvidia.GpuInfo{
					Index: 1,
					UUID:  gpuUUID1,
					Minor: 1,
					Memory: nvml.Memory{
						Total: 12288 << 20,
					},
					ProductName: "Nvidia RTX 3080Ti",
				},
				NumaNode: 0,
				Healthy:  true,
			},
		},
	}
	nodes := []*corev1.Node{
		{
			ObjectMeta: metav1.ObjectMeta{
				Annotations: map[string]string{util.VGPUComputePolicyAnnotation: string(util.NoneComputePolicy)},
			},
		}, {
			ObjectMeta: metav1.ObjectMeta{
				Annotations: map[string]string{util.VGPUComputePolicyAnnotation: string(util.BalanceComputePolicy)},
			},
		}, {
			ObjectMeta: metav1.ObjectMeta{
				Annotations: map[string]string{util.VGPUComputePolicyAnnotation: string(util.FixedComputePolicy)},
			},
		},
	}
	featureGate := featuregate.NewFeatureGate()
	runtime.Must(featureGate.Add(map[featuregate.Feature]featuregate.FeatureSpec{
		util.SharedSMUtilizationWatcher: {Default: true, PreRelease: featuregate.Alpha},
		util.VirtualMemoryTracking:      {Default: true, PreRelease: featuregate.Alpha},
		util.DevicePluginClientMode:     {Default: true, PreRelease: featuregate.Alpha},
		util.VulkanMemoryLimit:          {Default: false, PreRelease: featuregate.Alpha},
		util.VulkanCoreLimit:            {Default: false, PreRelease: featuregate.Alpha},
	}))

	devManager := manager.NewFakeDeviceManager(
		manager.WithNodeConfigSpec(config),
		manager.WithDevices(devices),
		manager.WithNvidiaVersion(driverVersion),
		manager.WithFeatureGate(featureGate))
	tests := []struct {
		name    string
		path    string
		nodes   []*corev1.Node
		pod     *corev1.Pod
		devices device.ContainerDeviceClaim
	}{
		{
			name:  "example 1",
			path:  "/tmp/vgpu1.config",
			nodes: nodes,
			pod: &corev1.Pod{
				ObjectMeta: metav1.ObjectMeta{
					Name:      "test1",
					Namespace: "default",
					UID:       uuid.NewUUID(),
				},
			},
			devices: device.ContainerDeviceClaim{
				Name: "test",
				DeviceClaims: []device.DeviceClaim{
					{
						Id:     0,
						Uuid:   gpuUUID0,
						Cores:  0,
						Memory: 1024,
					},
				},
			},
		},
		{
			name:  "example 2",
			path:  "/tmp/vgpu2.config",
			nodes: nodes,
			pod: &corev1.Pod{
				ObjectMeta: metav1.ObjectMeta{
					Name:      "test2",
					Namespace: "default",
					UID:       uuid.NewUUID(),
				},
			},
			devices: device.ContainerDeviceClaim{
				Name: "test",
				DeviceClaims: []device.DeviceClaim{
					{
						Id:     0,
						Uuid:   gpuUUID0,
						Cores:  20,
						Memory: 1024,
					},
				},
			},
		},
		{
			name:  "example 3",
			path:  "/tmp/vgpu3.config",
			nodes: nodes,
			pod: &corev1.Pod{
				ObjectMeta: metav1.ObjectMeta{
					Name:      "test3",
					Namespace: "test",
					UID:       uuid.NewUUID(),
				},
			},
			devices: device.ContainerDeviceClaim{
				Name: "test",
				DeviceClaims: []device.DeviceClaim{
					{
						Id:     0,
						Uuid:   gpuUUID0,
						Cores:  20,
						Memory: 1024,
					}, {
						Id:     1,
						Uuid:   gpuUUID1,
						Cores:  30,
						Memory: 2048,
					},
				},
			},
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			for _, node := range test.nodes {
				func() {
					err = WriteVGPUConfigFile(test.path, devManager, test.pod, test.devices, false, node)
					if err != nil {
						t.Fatal(err)
					}
					resourceData1, err := NewMmapResourceData(test.path)
					if err != nil {
						t.Fatal(err)
					}
					defer func() { _ = resourceData1.Close() }()
					resourceData2 := NewResourceDataWithOptions(
						ResourceOption{},
						WithPodInfo(test.pod),
						WithDeviceManager(devManager),
						WithContainerName(test.devices.Name),
						WithDeviceClaims(test.devices.DeviceClaims),
						WithMemoryOversold(false),
						WithComputePolicy(GetDefaultComputePolicy(test.pod, node)),
					)
					// Round-trip: bytes written to disk, mmap'd back, must equal
					// the in-memory builder output (byte-compatible with C reader).
					assert.Equal(t, *resourceData1.GetResource(), *resourceData2)
					if err = os.RemoveAll(test.path); err != nil {
						t.Error(err)
					}
				}()
			}
		})
	}
}

// TestGetDefaultComputePolicy pins the precedence the two arguments carry: the
// object asking for a policy first, the object holding the node-wide default
// second, and fixed when neither says anything usable.
func TestGetDefaultComputePolicy(t *testing.T) {
	withPolicy := func(policy string) metav1.Object {
		return &metav1.ObjectMeta{Annotations: map[string]string{util.VGPUComputePolicyAnnotation: policy}}
	}

	tests := map[string]struct {
		current metav1.Object
		fallout metav1.Object
		want    util.ComputePolicy
	}{
		"current wins over the default": {
			current: withPolicy(string(util.NoneComputePolicy)),
			fallout: withPolicy(string(util.BalanceComputePolicy)),
			want:    util.NoneComputePolicy,
		},
		"an empty current value falls through to the default": {
			current: withPolicy(""),
			fallout: withPolicy(string(util.BalanceComputePolicy)),
			want:    util.BalanceComputePolicy,
		},
		"no annotation at all falls through to the default": {
			current: &metav1.ObjectMeta{},
			fallout: withPolicy(string(util.BalanceComputePolicy)),
			want:    util.BalanceComputePolicy,
		},
		"neither carries one": {
			current: &metav1.ObjectMeta{},
			fallout: &metav1.ObjectMeta{},
			want:    util.FixedComputePolicy,
		},
		// A caller with nothing to read passes nil, e.g. the DRA path before it
		// has a node object.
		"nil objects": {
			want: util.FixedComputePolicy,
		},
		"an unknown value is fixed": {
			current: withPolicy("round-robin"),
			want:    util.FixedComputePolicy,
		},
	}

	for name, tc := range tests {
		t.Run(name, func(t *testing.T) {
			assert.Equal(t, tc.want, GetDefaultComputePolicy(tc.current, tc.fallout))
		})
	}
}

// The Vulkan switches come from the options, and a config built without them
// has both at 0 (the layer a forwarder).
func TestResourceDataVulkanSwitches(t *testing.T) {
	for _, tc := range []struct {
		name         string
		opts         []OptionFunc
		wantMemory   int32
		wantCoreFlag int32
	}{
		{name: "no options"},
		{name: "memory", opts: []OptionFunc{WithVulkanMemoryLimitEnabled(true)}, wantMemory: 1},
		{name: "core", opts: []OptionFunc{WithVulkanCoreLimitEnabled(true)}, wantCoreFlag: 1},
		{
			name: "both",
			opts: []OptionFunc{WithVulkanMemoryLimitEnabled(true), WithVulkanCoreLimitEnabled(true)}, wantMemory: 1, wantCoreFlag: 1,
		},
		{
			name: "both off",
			opts: []OptionFunc{WithVulkanMemoryLimitEnabled(false), WithVulkanCoreLimitEnabled(false)},
		},
	} {
		t.Run(tc.name, func(t *testing.T) {
			data := NewResourceDataWithOptions(ResourceOption{}, tc.opts...)
			if data.VulkanMemoryLimit != tc.wantMemory || data.VulkanCoreLimit != tc.wantCoreFlag {
				t.Fatalf("vulkan_memory_limit=%d vulkan_core_limit=%d, want %d and %d",
					data.VulkanMemoryLimit, data.VulkanCoreLimit, tc.wantMemory, tc.wantCoreFlag)
			}
			// the rest of the pod block is untouched by them
			if data.VMemoryNode != 0 || data.SMWatcher != 0 {
				t.Fatalf("neighbouring switches moved: vmem_node=%d sm_watcher=%d", data.VMemoryNode, data.SMWatcher)
			}
		})
	}
}

// WithDeviceManager takes the two switches from the gates of the device
// manager, the same way it takes vmem_node from VirtualMemoryTracking.
func TestWithDeviceManagerVulkanSwitches(t *testing.T) {
	nodeConfig, err := node.NewNodeConfig(node.WithNodeNameOption("testNode"))
	if err != nil {
		t.Fatal(err)
	}
	for _, tc := range []struct {
		name         string
		memory, core bool
	}{
		{name: "neither"},
		{name: "memory", memory: true},
		{name: "both", memory: true, core: true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			gate := featuregate.NewFeatureGate()
			runtime.Must(gate.Add(map[featuregate.Feature]featuregate.FeatureSpec{
				util.SharedSMUtilizationWatcher: {Default: false, PreRelease: featuregate.Alpha},
				util.VirtualMemoryTracking:      {Default: false, PreRelease: featuregate.Alpha},
				util.DevicePluginClientMode:     {Default: false, PreRelease: featuregate.Alpha},
				util.VulkanMemoryLimit:          {Default: tc.memory, PreRelease: featuregate.Alpha},
				util.VulkanCoreLimit:            {Default: tc.core, PreRelease: featuregate.Alpha},
			}))
			devManager := manager.NewFakeDeviceManager(manager.WithNodeConfigSpec(nodeConfig), manager.WithFeatureGate(gate))

			data := NewResourceDataWithOptions(ResourceOption{}, WithDeviceManager(devManager))

			want := func(on bool) int32 {
				if on {
					return 1
				}
				return 0
			}
			if data.VulkanMemoryLimit != want(tc.memory) || data.VulkanCoreLimit != want(tc.core) {
				t.Fatalf("vulkan_memory_limit=%d vulkan_core_limit=%d for gates memory=%v core=%v",
					data.VulkanMemoryLimit, data.VulkanCoreLimit, tc.memory, tc.core)
			}
		})
	}
}
