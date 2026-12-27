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
	"errors"
	"path/filepath"
	"sort"
	"sync"
	"time"

	"github.com/NVIDIA/go-nvlib/pkg/nvlib/device"
	"github.com/NVIDIA/go-nvml/pkg/nvml"
	"github.com/coldzerofear/vgpu-manager/pkg/config/watcher"
	"github.com/coldzerofear/vgpu-manager/pkg/device/nvidia"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"golang.org/x/exp/maps"
	"k8s.io/apimachinery/pkg/util/wait"
	"k8s.io/klog/v2"
)

const (
	WatcherDir   = util.ManagerRootPath + "/" + util.Watcher
	SMUtilFile   = util.SMUtilFile
	MaxBatchSize = 4
	// minWatcherSleep floors the per-device sleep so an overrunning batch loop
	// cannot busy-loop. Kept below the interval (80ms / batch.Count, and
	// batch.Count <= MaxBatchSize=4 => interval >= 20ms) so the normal cadence
	// is unaffected.
	minWatcherSleep = 10 * time.Millisecond
)

func WrapChannelWithContext[T any](ch <-chan T) (context.Context, context.CancelFunc) {
	ctx, cancel := context.WithCancel(context.Background())

	go func() {
		defer cancel()
		for {
			select {
			case _, ok := <-ch:
				if !ok {
					return
				}
			case <-ctx.Done():
				return
			}
		}
	}()

	return ctx, cancel
}

func (m *DeviceManager) doWatcher() {
	ctx, cancelFunc := WrapChannelWithContext(m.stop)
	defer cancelFunc()
	filePath := filepath.Join(WatcherDir, SMUtilFile)
	SMUtilWatcherStart(ctx, m.DeviceLib, m.getGPUDeviceMap(), filePath)
	klog.V(3).Infoln("DeviceManager sm watcher stopped")
}

func SMUtilWatcherStart(ctx context.Context, deviceLib *nvidia.DeviceLib, gpuDeviceMap map[string]*GPUDevice, filePath string) {
	wait.UntilWithContext(ctx, func(ctx context.Context) {
		if err := watcher.PrepareDeviceUtilFile(filePath); err != nil {
			klog.ErrorS(err, "PrepareDeviceUtilFile failed")
			return
		}
		deviceUtil, err := watcher.NewMmapDeviceUtil(filePath)
		if err != nil {
			klog.ErrorS(err, "WatchDeviceUtilFile failed")
			return
		}
		defer func() {
			if err := deviceUtil.Sync(); err != nil {
				klog.V(3).ErrorS(err, "failed to sync mmap", "filepath", filePath)
			}
			if err := deviceUtil.Close(); err != nil {
				klog.V(3).ErrorS(err, "failed to close mmap", "filepath", filePath)
			}
		}()

		keys := maps.Keys(gpuDeviceMap)

		if len(keys) == 0 {
			klog.V(3).Infoln("no gpu devices, will exit retry")
			return
		}

		if err = deviceLib.NvmlInitWithFlags(nvml.INIT_FLAG_NO_GPUS); err != nil {
			klog.Errorln(err)
			return
		}
		defer deviceLib.NvmlShutdown()

		gpuDevices := make([]*GPUDevice, 0, len(keys))
		deviceHandlers := make([]device.Device, 0, len(keys))
		// Ensure stable devices sequence
		sort.Strings(keys)
		for _, key := range keys {
			dev := gpuDeviceMap[key]
			devHandle, err := deviceLib.NewDeviceByUUID(dev.UUID)
			if err != nil {
				klog.V(1).ErrorS(err, "Failed to obtain device handle, will exit retry")
				return
			}
			gpuDevices = append(gpuDevices, dev)
			deviceHandlers = append(deviceHandlers, devHandle)
		}

		subCtx, subCancelFunc := context.WithCancel(ctx)
		defer subCancelFunc()

		wg := sync.WaitGroup{}
		batches := watcher.BalanceBatches(len(deviceHandlers), MaxBatchSize)
		utilAdapter := watcher.NewDeviceUtilAdapter(
			watcher.WithExtendedInterface(deviceLib.Extensions()),
		)

		for _, batch := range batches {
			wg.Add(1)
			go func(config watcher.BatchConfig, devices []*GPUDevice, handles []device.Device) {
				defer wg.Done()
				err := smWatcherBatchWithContext(subCtx, utilAdapter, deviceUtil, config, devices, handles)
				if err != nil {
					subCancelFunc()
				}
			}(batch, gpuDevices, deviceHandlers)
		}
		wg.Wait()
	}, time.Second)
}

func smWatcherBatchWithContext(
	ctx context.Context, utilAdapter watcher.DeviceUtilInterface, mmapUtil *watcher.MmapDeviceUtil,
	batch watcher.BatchConfig, devices []*GPUDevice, handles []device.Device,
) error {
	interval := 80 * time.Millisecond / time.Duration(batch.Count)
	// Absolute-time cadence, mirroring the in-container watcher: sleep until a
	// fixed monotonic grid instead of time.Sleep(interval) after each device, so
	// the sampling period does not drift by each device's processing time. The
	// first pass runs immediately (no sleep) so a freshly-(re)started watcher
	// publishes util without a startup delay; the grid is anchored after it.
	var next time.Time
	firstCycle := true
	for {
		for i := batch.StartIndex; i <= batch.EndIndex; i++ {
			select {
			case <-ctx.Done():
				return nil
			default:
			}

			if !firstCycle {
				next = next.Add(interval)
				// Floor the sleep: if processing overran and the grid deadline is
				// already at/behind now, still sleep a minimum so a persistently
				// slow watcher does not busy-loop. next stays on the grid, so the
				// drift-free cadence re-syncs once processing catches up.
				d := time.Until(next)
				if d < minWatcherSleep {
					d = minWatcherSleep
				}
				t := time.NewTimer(d)
				select {
				case <-ctx.Done():
					t.Stop()
					return nil
				case <-t.C:
				}
			}

			gpuDevice := devices[i]
			gpuHandle := handles[i]

			if err := smWatcherSingleDevice(ctx, utilAdapter, mmapUtil, gpuDevice, gpuHandle); err != nil {
				klog.ErrorS(err, "sm watcher single device failed")
				return err
			}
		}
		if firstCycle {
			firstCycle = false
			next = time.Now()
		}
	}
}

func smWatcherSingleDevice(
	ctx context.Context, utilAdapter watcher.DeviceUtilInterface, mmapUtil *watcher.MmapDeviceUtil, info *GPUDevice, d device.Device,
) error {
	if !info.Healthy {
		return nil
	}
	// Skip utilization monitoring based on the actual MIG activation status of the current device.
	if migEnabled, _ := d.IsMigEnabled(); migEnabled {
		return nil
	}
	i := info.Index

	computeProcesses, rt := utilAdapter.DeviceGetComputeRunningProcessesByCount(d, watcher.MaxPids)
	if rt != nvml.SUCCESS {
		klog.ErrorS(errors.New(rt.Error()), "GetComputeRunningProcesses failed", "device", i)
		return nil
	}

	graphicsProcesses, rt := utilAdapter.DeviceGetGraphicsRunningProcessesByCount(d, watcher.MaxPids)
	if rt != nvml.SUCCESS {
		klog.ErrorS(errors.New(rt.Error()), "GetGraphicsRunningProcesses failed", "device", i)
		return nil
	}

	procUtilSamples, lastTs, rt := utilAdapter.DeviceGetEnhanceCompatibilityProcessUtilSamplesByCount(d, watcher.MaxPids)
	if rt != nvml.SUCCESS && rt != nvml.ERROR_NOT_FOUND {
		// NOT_FOUND just means the driver holds no samples newer than lastTs. At
		// this poll rate that is the common answer even for a busy GPU, so it stays
		// silent; anything else is worth a line.
		klog.V(3).ErrorS(errors.New(rt.Error()), "DeviceGetProcessUtilSamples failed", "device", i)
	}

	unlock, err := mmapUtil.WLockContext(ctx, i)
	if err != nil {
		if errors.Is(err, util.ErrRecordLockTimeout) {
			klog.V(4).InfoS("Skipping contended watcher update", "device", i, "err", err)
			return nil
		}
		if ctx.Err() != nil {
			return nil
		}
		klog.V(3).ErrorS(err, "DeviceUtil WLock failed", "device", i)
		return err
	}
	defer func() { _ = unlock() }()

	devUtil, err := mmapUtil.GetDeviceUtil(i)
	if err != nil {
		klog.V(3).ErrorS(err, "get device util failed", "device", i)
		return err
	}

	computeProcessesSize := min(len(computeProcesses), watcher.MaxPids)
	devUtil.ComputeProcessesSize = uint32(computeProcessesSize)
	for index, process := range computeProcesses[:computeProcessesSize] {
		devUtil.ComputeProcesses[index] = process
	}

	graphicsProcessesSize := min(len(graphicsProcesses), watcher.MaxPids)
	devUtil.GraphicsProcessesSize = uint32(graphicsProcessesSize)
	for index, process := range graphicsProcesses[:graphicsProcessesSize] {
		devUtil.GraphicsProcesses[index] = process
	}

	// Refreshed on successful queries, including NOT_FOUND. Readers take this as
	// the cutoff to filter the cached samples against, so advancing it is what
	// ages stale samples out (~1s, the sample window); it also proves the watcher
	// is alive, which is what their 5s expiry check is really looking for. The
	// samples themselves are only replaced when the driver actually produced a
	// fresh batch -- clearing them on NOT_FOUND would collapse utilization to zero
	// on the majority of ticks.
	if rt == nvml.SUCCESS || rt == nvml.ERROR_NOT_FOUND {
		devUtil.LastSeenTimeStamp = lastTs
	} else {
		// Zero is already treated as expired by readers. Let them try local
		// NVML rather than treating a failed poll as a fresh empty window.
		devUtil.LastSeenTimeStamp = 0
	}
	if rt == nvml.SUCCESS {
		processUtilSamplesSize := min(len(procUtilSamples), watcher.MaxPids)
		devUtil.ProcessUtilSamplesSize = uint32(processUtilSamplesSize)
		for index, sample := range procUtilSamples[:processUtilSamplesSize] {
			devUtil.ProcessUtilSamples[index] = sample
		}
	}
	return nil
}
