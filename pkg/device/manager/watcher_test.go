/*
Copyright 2025-2026 coldzerofear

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

package manager

import (
	"context"
	"os"
	"path/filepath"
	"testing"
	"unsafe"

	"github.com/NVIDIA/go-nvlib/pkg/nvlib/device"
	"github.com/NVIDIA/go-nvml/pkg/nvml"
	"github.com/coldzerofear/vgpu-manager/pkg/config/watcher"
	"github.com/coldzerofear/vgpu-manager/pkg/device/nvidia"
	"golang.org/x/sys/unix"
)

type watcherTestGPU struct{ device.Device }

func (watcherTestGPU) IsMigEnabled() (bool, error) { return false, nil }

type watcherTestSamples struct{ watcher.DeviceUtilInterface }

func (watcherTestSamples) DeviceGetComputeRunningProcessesByCount(nvml.Device, uint32) ([]nvml.ProcessInfo, nvml.Return) {
	return nil, nvml.SUCCESS
}

func (watcherTestSamples) DeviceGetGraphicsRunningProcessesByCount(nvml.Device, uint32) ([]nvml.ProcessInfo, nvml.Return) {
	return nil, nvml.SUCCESS
}

func (watcherTestSamples) DeviceGetEnhanceCompatibilityProcessUtilSamplesByCount(nvml.Device, uint32) ([]nvml.ProcessUtilizationSample, uint64, nvml.Return) {
	return nil, 12345, nvml.SUCCESS
}

func TestContendedWatcherCardDoesNotRestartBatch(t *testing.T) {
	path := filepath.Join(t.TempDir(), "util")
	if err := watcher.CreateDeviceUtilFile(path); err != nil {
		t.Fatal(err)
	}
	m, err := watcher.NewMmapDeviceUtil(path)
	if err != nil {
		t.Fatal(err)
	}
	defer m.Close()
	f, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	fl := unix.Flock_t{Type: unix.F_RDLCK, Whence: unix.SEEK_SET, Start: int64(unsafe.Offsetof(watcher.DeviceProcessT{}.LockByte)), Len: 1}
	if err := unix.FcntlFlock(f.Fd(), unix.F_OFD_SETLK, &fl); err == unix.EINVAL {
		t.Skip("kernel lacks OFD locks")
	} else if err != nil {
		t.Fatal(err)
	}

	for _, index := range []int{0, 1} {
		info := &GPUDevice{GpuInfo: &nvidia.GpuInfo{Index: index}, Healthy: true}
		if err := smWatcherSingleDevice(context.Background(), watcherTestSamples{}, m, info, watcherTestGPU{}); err != nil {
			t.Fatalf("card %d update must not restart the batch: %v", index, err)
		}
	}
	busy, err := m.GetDeviceUtil(0)
	if err != nil || busy.LastSeenTimeStamp != 0 {
		t.Fatalf("contended card must retain its old timestamp: %v, %v", busy, err)
	}
	free, err := m.GetDeviceUtil(1)
	if err != nil || free.LastSeenTimeStamp != 12345 {
		t.Fatalf("another card must publish its sample: %v, %v", free, err)
	}
}
