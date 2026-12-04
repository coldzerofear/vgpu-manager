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

package kubeletplugin

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"github.com/coldzerofear/vgpu-manager/pkg/client"
	vgpu2 "github.com/coldzerofear/vgpu-manager/pkg/config/vgpu"
	"github.com/coldzerofear/vgpu-manager/pkg/device/registry"
	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/vgpu"
	"github.com/coldzerofear/vgpu-manager/pkg/kubeletplugin/featuregates"
	"github.com/coldzerofear/vgpu-manager/pkg/kubeletplugin/nri"
	"github.com/coldzerofear/vgpu-manager/pkg/kubeletplugin/remote"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/coldzerofear/vgpu-manager/pkg/version"
	"github.com/docker/go-units"
	"github.com/google/uuid"
	"github.com/opencontainers/cgroups"
	resourceapi "k8s.io/api/resource/v1"
	"k8s.io/apimachinery/pkg/api/resource"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/dynamic-resource-allocation/kubeletplugin"
	"k8s.io/klog/v2"
	"k8s.io/utils/pointer"
	"k8s.io/utils/ptr"
	client2 "sigs.k8s.io/controller-runtime/pkg/client"
	pkgflags "sigs.k8s.io/dra-driver-nvidia-gpu/pkg/flags"
	cdiapi "tags.cncf.io/container-device-interface/pkg/cdi"
	cdispec "tags.cncf.io/container-device-interface/specs-go"
)

type VGpuDeviceInfo struct {
	*GpuDeviceInfo    `json:",inline"`
	deviceCoresRatio  uint
	deviceMemoryRatio uint
}

func (d *VGpuDeviceInfo) CanonicalName() string {
	return fmt.Sprintf("vgpu-%d", d.Minor)
}

// memoryCapacityBytes is the memory capacity published for a vGPU: the
// device size after the oversold ratio, floored to a whole MiB. Requests are
// MiB-granular, and the API server wants max to be a whole number of steps
// from min, so a capacity that is not itself a MiB multiple (any ratio that
// does not divide the device size) would make the published policy invalid.
func memoryCapacityBytes(total uint64, ratio uint) int64 {
	scaled := float64(total) * (float64(ratio) / float64(util.HundredCore))
	if scaled <= 0 {
		return 0
	}
	return int64(scaled) / int64(units.MiB) * int64(units.MiB)
}

// memoryRequestPolicy is the consumption policy published with the memory
// capacity. A device with no capacity at all is the unified-memory case:
// NVML cannot report a size (GB10 and other integrated parts) and no
// --device-memory-override was configured. The policy still has to be
// internally consistent or the API server rejects the whole ResourceSlice:
// min may not exceed the capacity, and neither may min+step -- so a
// capacity with no room for a MiB step publishes neither a step nor a
// non-zero minimum.
func memoryRequestPolicy(totalBytes int64) *resourceapi.CapacityRequestPolicy {
	if totalBytes < 0 {
		totalBytes = 0
	}
	policy := &resourceapi.CapacityRequestPolicy{
		Default: resource.NewQuantity(totalBytes, resource.BinarySI),
		ValidRange: &resourceapi.CapacityRequestPolicyRange{
			Min: resource.NewQuantity(0, resource.BinarySI),
			Max: resource.NewQuantity(totalBytes, resource.BinarySI),
		},
	}
	if totalBytes >= 2*int64(units.MiB) {
		policy.ValidRange.Min = resource.NewQuantity(int64(units.MiB), resource.BinarySI)
		policy.ValidRange.Step = resource.NewQuantity(int64(units.MiB), resource.BinarySI)
	}
	return policy
}

func (d *VGpuDeviceInfo) GetDevice() resourceapi.Device {
	attributes := d.GpuDeviceInfo.Attributes()
	attributes["type"] = resourceapi.DeviceAttribute{
		StringValue: ptr.To(VGpuDeviceType),
	}

	totalMemory := memoryCapacityBytes(d.Memory.Total, d.deviceMemoryRatio)

	attributes["coreRatio"] = resourceapi.DeviceAttribute{
		IntValue: ptr.To[int64](int64(d.deviceCoresRatio)),
	}
	attributes["memoryRatio"] = resourceapi.DeviceAttribute{
		IntValue: ptr.To[int64](int64(d.deviceMemoryRatio)),
	}

	maxCores := min(d.deviceCoresRatio, util.HundredCore)
	device := resourceapi.Device{
		Name:       d.CanonicalName(),
		Attributes: attributes,
		Capacity: map[resourceapi.QualifiedName]resourceapi.DeviceCapacity{
			CoresResourceName: {
				Value: *resource.NewQuantity(int64(d.deviceCoresRatio), resource.DecimalSI),
				RequestPolicy: &resourceapi.CapacityRequestPolicy{
					Default: resource.NewQuantity(int64(maxCores), resource.DecimalSI),
					ValidRange: &resourceapi.CapacityRequestPolicyRange{
						Min:  resource.NewQuantity(int64(0), resource.DecimalSI),
						Max:  resource.NewQuantity(int64(maxCores), resource.DecimalSI),
						Step: resource.NewQuantity(int64(1), resource.DecimalSI),
					},
				},
			},
			MemoryResourceName: {
				Value:         *resource.NewQuantity(totalMemory, resource.BinarySI),
				RequestPolicy: memoryRequestPolicy(totalMemory),
			},
		},
		AllowMultipleAllocations: pointer.Bool(true),
	}
	return device
}

// For sharing.go
type VGPUManager struct {
	hostManagerPath   string
	contManagerPath   string
	nvdevlib          *deviceLib
	clientSets        pkgflags.ClientSets
	deviceCoresRatio  uint
	deviceMemoryRatio uint
}

func NewVGPUManager(deviceLib *deviceLib, config *Config) *VGPUManager {
	return &VGPUManager{
		nvdevlib:          deviceLib,
		contManagerPath:   config.Flags.ContainerManagerDir,
		hostManagerPath:   config.Flags.HostManagerDir,
		clientSets:        config.ClientSets,
		deviceCoresRatio:  config.DeviceCoresRatio,
		deviceMemoryRatio: config.DeviceMemoryRatio,
	}
}

var (
	CoresResourceName  = resourceapi.QualifiedName("cores")
	MemoryResourceName = resourceapi.QualifiedName("memory")
)

func (m *VGPUManager) ensureClaimDirectories(claimUID string) (string, string) {
	baseContPath := filepath.Join(m.contManagerPath, util.Claims, claimUID)
	baseHostPath := filepath.Join(m.hostManagerPath, util.Claims, claimUID)
	if err := os.RemoveAll(baseContPath); err != nil {
		klog.Warningf("Failed to remove claim container path %s: %s", baseContPath, err)
	}
	if err := util.EnsureDir(baseContPath, 0o777); err != nil {
		klog.Warningf("Failed to ensure directory %s: %s", baseContPath, err)
	}
	return baseContPath, baseHostPath
}

func (m *VGPUManager) ensurePartitionDirectories(claimUID, partitionKey string) (string, string, error) {
	baseContPath := filepath.Join(m.contManagerPath, util.Claims, claimUID, partitionKey)
	baseHostPath := filepath.Join(m.hostManagerPath, util.Claims, claimUID, partitionKey)
	configContPath := filepath.Join(baseContPath, util.Config)
	preparedDirs := []string{
		baseContPath, configContPath,
		filepath.Join(baseContPath, vgpu.VGPULockDirName),
		filepath.Join(baseContPath, util.VMemNode),
		filepath.Join(baseContPath, util.SMNode),
	}
	for _, dirPath := range preparedDirs {
		if err := util.EnsureDir(dirPath, 0o777); err != nil {
			return "", "", fmt.Errorf("failed to ensure directory %s: %v", dirPath, err)
		}
	}
	// pids.config is bind-mounted into the container as a file, so it has to
	// exist before the runtime performs the mount — a missing source aborts
	// container creation with an error that says nothing about vGPU. Failing
	// here instead gives the caller (Prepare / NRI CreateContainer) something
	// it can report, and both fail closed: a container that comes up without
	// its PID list would run unaccounted.
	if err := registry.ResetPidsFile(configContPath); err != nil {
		return baseContPath, baseHostPath, err
	}
	return baseContPath, baseHostPath, nil
}

func (m *VGPUManager) GetClaimCommonContainerEdits(claim *resourceapi.ResourceClaim) *cdiapi.ContainerEdits {
	_, _ = m.ensureClaimDirectories(string(claim.UID))

	compMode := util.HostMode
	switch {
	case featuregates.Enabled(featuregates.DevicePluginClientMode):
		compMode |= util.ClientRegMode
	case cgroups.IsCgroup2UnifiedMode():
		compMode |= util.CGroupv2Mode
	default:
		compMode |= util.CGroupv1Mode
	}
	compMode |= util.OpenKernelMode
	containerDriverFile := m.containerLibraryPath()

	oversold := "FALSE"
	ratio := float64(m.deviceMemoryRatio) / float64(util.HundredCore)
	if ratio > 1 {
		oversold = "TRUE"
	}
	ratioVal := fmt.Sprintf("%.2f", ratio)

	envs := []string{
		fmt.Sprintf("%s=%s", util.LdPreloadEnv, containerDriverFile),
		fmt.Sprintf("%s=%v", util.ManagerCompatibilityMode, compMode),
		// TODO Overcover possible environmental variable interference that may already exist in the container.
		fmt.Sprintf("%s=", util.ManagerVisibleDevices),
		fmt.Sprintf("%s=%v", util.CudaMemoryRatioEnv, ratioVal),
		fmt.Sprintf("%s=", util.CudaCoreLimitEnv),
		fmt.Sprintf("%s=", util.CudaSoftCoreLimitEnv),
		fmt.Sprintf("%s=", util.CudaMemoryLimitEnv),
		fmt.Sprintf("%s=%s", util.CudaMemoryOversoldEnv, oversold),
		fmt.Sprintf("%s=TRUE", util.VMemoryNodeEnabled), // default Enabled
		fmt.Sprintf("%s=TRUE", util.CudaSMSharedBucket),
	}
	// In NRI mode the partition mounts + register wiring are applied per-container
	// by the NRI plugin at CreateContainer, not here. Carry the claim UID via CDI
	// env so the NRI hook can correlate the container to its claim (validated
	// against node prepared state; see §12.12.1 in dra_nri_integration_design.md).
	//
	// TODO(nri#282): this spec is also where we will declare the NRI plugin as
	// required for the container, closing the one gap strict enforcement cannot
	// reach on its own — a runtime restart between Prepare and CreateContainer
	// skips the hook while these CDI edits still apply, so the container starts
	// with the library but without its partition. The declaration would be a
	// containerEdits.annotations entry naming util.DRADriverName under
	// required-plugins.noderesource.dev, after which the runtime's default
	// validator aborts container creation with a CreateContainerError naming the
	// missing plugin. It cannot be written yet: CDI has no
	// ContainerEdits.Annotations field (specs-go v1.1.0), and the NRI default
	// validator reads required-plugins only from PodSandbox annotations as of
	// v0.12.3. See the package comment in pkg/kubeletplugin/nri for the details
	// and for what changes when the upstream work lands.
	if featuregates.Enabled(featuregates.NRISupport) {
		envs = append(envs, nri.NRIClaimEnv(claim))
	} else {
		envs = append(envs, nri.NRIClaimEnv(nil))
	}
	hostLibraryPath := filepath.Join(m.hostManagerPath, util.Driver, vgpu.VGPUControlFileName)
	hostLibraryPath = fmt.Sprintf("%s.%s", hostLibraryPath, version.Get().Version)
	mounts := []*cdispec.Mount{
		{
			ContainerPath: filepath.Join(m.contManagerPath, util.Registry),
			HostPath:      filepath.Join(m.hostManagerPath, util.Registry),
			Options:       []string{"ro", "nosuid", "nodev", "bind"},
		},
		{
			ContainerPath: containerDriverFile,
			HostPath:      hostLibraryPath,
			Options:       []string{"ro", "nosuid", "nodev", "bind"},
		},
		{
			ContainerPath: filepath.Join(vgpu.ContPreLoadFilePath),
			HostPath:      filepath.Join(m.hostManagerPath, vgpu.LdPreLoadFileName),
			Options:       []string{"ro", "nosuid", "nodev", "bind"},
		},
	}
	if !featuregates.Enabled(featuregates.DevicePluginClientMode) {
		mounts = append(mounts, &cdispec.Mount{
			ContainerPath: m.contManagerPath + "/.host_proc",
			HostPath:      vgpu.HostProcDirectoryPath,
			Options:       []string{"ro", "nosuid", "nodev", "bind"},
		})
	}
	smWatcherEnabled := "FALSE"
	if featuregates.Enabled(featuregates.SharedSMUtilizationWatcher) {
		smWatcherEnabled = "TRUE"
		mounts = append(mounts, &cdispec.Mount{
			ContainerPath: filepath.Join(m.contManagerPath, util.Watcher),
			HostPath:      filepath.Join(m.hostManagerPath, util.Watcher),
			Options:       []string{"ro", "nosuid", "nodev", "bind"},
		})
	}
	envs = append(envs, fmt.Sprintf("%s=%s", util.ExternalSmWatcherEnabled, smWatcherEnabled))
	// Vulkan layer manifest + env: the layer is the library LD_PRELOAD loads.
	vulkanMounts, vulkanEnvs := m.vulkanLayerContainerEdits()
	mounts = append(mounts, vulkanMounts...)
	envs = append(envs, vulkanEnvs...)
	return &cdiapi.ContainerEdits{
		ContainerEdits: &cdispec.ContainerEdits{
			Env:    envs,
			Mounts: mounts,
		},
	}
}

func (m *VGPUManager) GetAllocationEnvContainerEdits(claim *resourceapi.ResourceClaim, result *resourceapi.DeviceRequestAllocationResult, device *AllocatableDevice) *cdiapi.ContainerEdits {
	if result == nil || device == nil || device.Type() != VGpuDeviceType {
		return nil
	}
	idx := device.VGpu.Index
	deviceMemoryRatio := device.VGpu.deviceMemoryRatio
	if deviceMemoryRatio == 0 {
		deviceMemoryRatio = m.deviceMemoryRatio
	}
	totalMemory := memoryCapacityBytes(device.VGpu.Memory.Total, deviceMemoryRatio)
	totalMemoryMB := uint64(totalMemory) / units.MiB

	oversold := "FALSE"
	ratio := float64(deviceMemoryRatio) / float64(util.HundredCore)
	if ratio > 1 {
		oversold = "TRUE"
	}
	ratioVal := fmt.Sprintf("%.2f", ratio)

	envs := []string{
		fmt.Sprintf("%s_%d=%s", util.CudaMemoryRatioEnv, idx, ratioVal),
		fmt.Sprintf("%s_%d=%s", util.CudaMemoryOversoldEnv, idx, oversold),
		fmt.Sprintf("%s_%d=%s", util.ManagerVisibleDevice, idx, device.VGpu.UUID),
	}

	computePolicy := vgpu2.GetDefaultComputePolicy(claim, nil)
	if quantity, ok := result.ConsumedCapacity[CoresResourceName]; ok {
		if hardVal, ok := quantity.AsInt64(); ok {
			softVal := hardVal
			if computePolicy == util.BalanceComputePolicy {
				softVal = util.HundredCore
			} else if computePolicy == util.NoneComputePolicy {
				hardVal = util.HundredCore
			}
			if hardVal > 0 && hardVal < util.HundredCore {
				envs = append(envs, fmt.Sprintf("%s_%d=%v", util.CudaCoreLimitEnv, idx, hardVal))
				envs = append(envs, fmt.Sprintf("%s_%d=%v", util.CudaSoftCoreLimitEnv, idx, softVal))
			} else {
				// unlimited
				envs = append(envs, fmt.Sprintf("%s_%d=", util.CudaCoreLimitEnv, idx))
				envs = append(envs, fmt.Sprintf("%s_%d=", util.CudaSoftCoreLimitEnv, idx))
			}
		}
	}

	if quantity, ok := result.ConsumedCapacity[MemoryResourceName]; ok {
		if val, ok := quantity.AsInt64(); ok {
			requestMB := uint64(val / units.MiB)
			// 0 would reach the library as CUDA_MEM_LIMIT=0m, which it reads as a
			// zero-byte quota (every allocation fails), not as "no quota". A
			// zero-capacity device is exactly the request that lands here.
			if requestMB == 0 || requestMB >= totalMemoryMB {
				// unlimited
				envs = append(envs, fmt.Sprintf("%s_%d=", util.CudaMemoryLimitEnv, idx))
			} else {
				envs = append(envs, fmt.Sprintf("%s_%d=%vm", util.CudaMemoryLimitEnv, idx, requestMB))
			}
		}
	}

	return &cdiapi.ContainerEdits{
		ContainerEdits: &cdispec.ContainerEdits{
			Env: envs,
		},
	}
}

func (m *VGPUManager) GetPartitionMountContainerEdits(claim *resourceapi.ResourceClaim, partitionKey string) (*cdiapi.ContainerEdits, error) {
	if partitionKey == "" {
		// TODO It's unlikely to run up to this point
		partitionKey = "default"
	}
	_, partitionHostPath, err := m.ensurePartitionDirectories(string(claim.UID), partitionKey)
	if err != nil {
		return nil, err
	}

	var envs []string
	if featuregates.Enabled(featuregates.DevicePluginClientMode) {
		partitionUuid := uuid.NewString()
		envs = append(envs, fmt.Sprintf("%s=%s", util.ManagerClientRegisterUuid, partitionUuid))
		metadata := client.PatchMetadata{Annotations: map[string]*string{
			fmt.Sprintf("%s/%s", util.DRADriverName, partitionUuid): &partitionKey,
		}}
		data, err := metadata.JSONBytes()
		if err != nil {
			return nil, err
		}
		_, err = m.clientSets.Core.ResourceV1().ResourceClaims(claim.Namespace).
			Patch(context.Background(), claim.Name, metadata.PatchType(), data, metav1.PatchOptions{})
		if err != nil {
			return nil, err
		}
	}

	return &cdiapi.ContainerEdits{
		ContainerEdits: &cdispec.ContainerEdits{
			Env: envs,
			Mounts: []*cdispec.Mount{
				{
					ContainerPath: filepath.Join(m.contManagerPath, util.Config),
					HostPath:      filepath.Join(partitionHostPath, util.Config),
					Options:       []string{"rw", "nosuid", "nodev", "bind"},
				},
				{
					ContainerPath: filepath.Join(vgpu.ContVGPULockPath),
					HostPath:      filepath.Join(partitionHostPath, vgpu.VGPULockDirName),
					Options:       []string{"rw", "nosuid", "nodev", "bind"},
				},
				{
					ContainerPath: filepath.Join(vgpu.ContVMemoryNodePath),
					HostPath:      filepath.Join(partitionHostPath, util.VMemNode),
					Options:       []string{"rw", "nosuid", "nodev", "bind"},
				},
				{
					ContainerPath: filepath.Join(vgpu.ContSMNodePath),
					HostPath:      filepath.Join(partitionHostPath, util.SMNode),
					Options:       []string{"rw", "nosuid", "nodev", "bind"},
				},
				// pids.config, read-only, nested inside the writable config mount
				// above rather than making that whole directory read-only.
				//
				// The directory has to stay writable: the DRA path has no
				// PreStartContainer hook, so the in-container library materialises
				// vgpu.config from its environment on first use, and the host-side
				// metrics lister reads that file back. pids.config is different in
				// kind — it is the manager's kernel-derived answer to "which host
				// PIDs belong to this container", and the memory accounting is
				// built on it. A container that can rewrite it can drop its own
				// PIDs (reporting no usage) or claim a neighbour's.
				//
				// Mounting the single file read-only pins it: a mountpoint cannot
				// be unlinked or renamed over from inside the container (EBUSY) and
				// its contents cannot be written (EROFS), even though the enclosing
				// directory is writable and even for a container running as root.
				// The manager writes it from the host side, where it is an ordinary
				// file.
				//
				// Ordering is not ours to get right, and does not depend on this
				// entry coming last: both plumbing paths sort the OCI mount list by
				// destination depth before handing it to the runtime — CDI in
				// container-edits.go (sortMounts), NRI in runtime-tools/generate
				// (AdjustMounts) — so the parent directory is always mounted first.
				//
				// This does not make the DRA config surface read-only: vgpu.config
				// stays container-writable, so the limits it carries are still
				// forgeable there. Separate gap.
				{
					ContainerPath: filepath.Join(m.contManagerPath, util.Config, registry.PidsConfig),
					HostPath:      filepath.Join(partitionHostPath, util.Config, registry.PidsConfig),
					Options:       []string{"ro", "nosuid", "nodev", "bind"},
				},
			},
		},
	}, nil
}

// GetNRIPartitionInjection ensures the per-container partition directories for a
// vGPU container in NRI mode and returns the mounts + register env for the NRI
// CreateContainer hook to inject. partitionKey is the per-container scope
// "<podUID>_<containerName>", matching the register server's pod-uid path
// (util.GetPodContainerManagerPath under claims/<claimUID>/). Unlike the
// Prepare-time GetPartitionMountContainerEdits, this mints no register UUID and
// patches no claim annotation: in NRI mode the library registers via the pod-uid
// path using the VGPU_POD_UID / VGPU_CONTAINER_NAME env injected here.
// The ctx carries the NRI request budget; it is accepted for signature
// symmetry with the other hook callbacks and for future blocking work here.
// Today this only touches the local filesystem.
func (m *VGPUManager) GetNRIPartitionInjection(_ context.Context, claimUID, podName, podNamespace, podUID, containerName string) (*nri.Injection, error) {
	partitionKey := remote.NRIPartitionKey(podUID, containerName)
	contBase, hostBase, err := m.ensurePartitionDirectories(claimUID, partitionKey)
	if err != nil {
		return nil, err
	}

	return &nri.Injection{
		ConfigDir: filepath.Join(contBase, util.Config),
		Env: []string{
			fmt.Sprintf("%s=%s", util.PodNameEnv, podName),
			fmt.Sprintf("%s=%s", util.PodNamespaceEnv, podNamespace),
			fmt.Sprintf("%s=%s", util.PodUIDEnv, podUID),
			fmt.Sprintf("%s=%s", util.ContNameEnv, containerName),
			fmt.Sprintf("%s=", util.ManagerClientRegisterUuid),
		},
		Mounts: []nri.Mount{
			{
				ContainerPath: filepath.Join(m.contManagerPath, util.Config),
				HostPath:      filepath.Join(hostBase, util.Config),
				Options:       []string{"rw", "nosuid", "nodev", "bind"},
			},
			{
				ContainerPath: vgpu.ContVGPULockPath,
				HostPath:      filepath.Join(hostBase, vgpu.VGPULockDirName),
				Options:       []string{"rw", "nosuid", "nodev", "bind"},
			},
			{
				ContainerPath: vgpu.ContVMemoryNodePath,
				HostPath:      filepath.Join(hostBase, util.VMemNode),
				Options:       []string{"rw", "nosuid", "nodev", "bind"},
			},
			{
				ContainerPath: vgpu.ContSMNodePath,
				HostPath:      filepath.Join(hostBase, util.SMNode),
				Options:       []string{"rw", "nosuid", "nodev", "bind"},
			},
			// pids.config, read-only, nested inside the writable config mount
			// above. Same reasoning (and the same ordering guarantee) as the
			// matching entry in GetPartitionMountContainerEdits.
			{
				ContainerPath: filepath.Join(m.contManagerPath, util.Config, registry.PidsConfig),
				HostPath:      filepath.Join(hostBase, util.Config, registry.PidsConfig),
				Options:       []string{"ro", "nosuid", "nodev", "bind"},
			},
		},
	}, nil
}

func (m *VGPUManager) Unprepare(claimRef kubeletplugin.NamespacedObject, _ PreparedDeviceList) error {
	_ = os.RemoveAll(filepath.Join(m.hostManagerPath, util.Claims, string(claimRef.UID)))

	if !featuregates.Enabled(featuregates.DevicePluginClientMode) {
		return nil
	}

	claim, err := m.clientSets.Resource.ResourceClaims(claimRef.Namespace).
		Get(context.Background(), claimRef.Name, metav1.GetOptions{})
	if err != nil {
		return client2.IgnoreNotFound(err)
	}
	// claim marked for deletion, fast return
	if !claim.DeletionTimestamp.IsZero() {
		return nil
	}
	if claim.UID != claimRef.UID {
		klog.V(4).Infof("Cleaning vGPU registry failed, claim UID mismatch (%s != %s)", claimRef.UID, claim.UID)
		return nil
	}
	metadata := client.PatchMetadata{Annotations: map[string]*string{}}
	for key := range claim.GetAnnotations() {
		if strings.HasPrefix(key, util.DRADriverName+"/") {
			metadata.Annotations[key] = nil
		}
	}
	if len(metadata.Annotations) > 0 {
		data, err := metadata.JSONBytes()
		if err != nil {
			return err
		}
		_, err = m.clientSets.Core.ResourceV1().ResourceClaims(claim.Namespace).
			Patch(context.Background(), claim.Name, metadata.PatchType(), data, metav1.PatchOptions{})
		if err != nil {
			return client2.IgnoreNotFound(err)
		}
	}
	return nil
}
