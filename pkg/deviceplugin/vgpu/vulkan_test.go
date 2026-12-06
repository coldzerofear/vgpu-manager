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

package vgpu

import (
	"encoding/json"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"testing"

	vgpuconfig "github.com/coldzerofear/vgpu-manager/pkg/config/vgpu"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/coldzerofear/vgpu-manager/pkg/util/vulkanlayer"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/component-base/featuregate"
	pluginapi "k8s.io/kubelet/pkg/apis/deviceplugin/v1beta1"
)

// vulkanGates is a device-plugin gate set with the two Vulkan gates in it,
// each set as asked. They are independent of one another.
func vulkanGates(t *testing.T, memory, core bool) featuregate.FeatureGate {
	t.Helper()
	gate := featuregate.NewFeatureGate()
	require.NoError(t, gate.Add(map[featuregate.Feature]featuregate.FeatureSpec{
		util.VulkanMemoryLimit: {Default: false, PreRelease: featuregate.Alpha},
		util.VulkanCoreLimit:   {Default: false, PreRelease: featuregate.Alpha},
	}))
	if memory {
		require.NoError(t, gate.Set(util.VulkanMemoryLimit+"=true"))
	}
	if core {
		require.NoError(t, gate.Set(util.VulkanCoreLimit+"=true"))
	}
	return gate
}

func vulkanTestPod(env ...corev1.EnvVar) *corev1.Pod {
	return &corev1.Pod{
		ObjectMeta: metav1.ObjectMeta{Name: "p", Namespace: "ns", UID: "uid"},
		Spec:       corev1.PodSpec{Containers: []corev1.Container{{Name: "app", Env: env}}},
	}
}

// vulkanItems collects everything Vulkan-related a response carries.
func vulkanItems(response *pluginapi.ContainerAllocateResponse) (mounts []*pluginapi.Mount, envs map[string]string) {
	envs = map[string]string{}
	for _, m := range response.Mounts {
		if strings.Contains(strings.ToLower(m.ContainerPath+m.HostPath), "vulkan") {
			mounts = append(mounts, m)
		}
	}
	for k, v := range response.Envs {
		if strings.Contains(k, "VULKAN") || strings.HasPrefix(k, "VK_") {
			envs[k] = v
		}
	}
	return mounts, envs
}

// gateCombos are the four ways the two independent gates can be set, with
// what a vGPU container gets for each: the manifest mount always; the two
// switches (the fallback for vgpu.config's fields) as 1 or 0; and the two
// variables that make the loader load the layer only when some gate is on.
// VGPU_VULKAN_DISABLE is never injected: it is the user's own opt-out.
var gateCombos = []struct {
	name         string
	memory, core bool
	wantEnvs     map[string]string
}{
	{name: "both gates off", wantEnvs: map[string]string{
		"VGPU_VULKAN_MEMORY_LIMIT": "0", "VGPU_VULKAN_CORE_LIMIT": "0",
	}},
	{name: "memory gate only", memory: true, wantEnvs: map[string]string{
		"VGPU_VULKAN_MEMORY_LIMIT": "1", "VGPU_VULKAN_CORE_LIMIT": "0",
		"VGPU_VULKAN_ENABLE": "1", "VK_LOADER_LAYERS_ENABLE": "VK_LAYER_VGPU_MANAGER_vgpu",
	}},
	{name: "core gate only", core: true, wantEnvs: map[string]string{
		"VGPU_VULKAN_MEMORY_LIMIT": "0", "VGPU_VULKAN_CORE_LIMIT": "1",
		"VGPU_VULKAN_ENABLE": "1", "VK_LOADER_LAYERS_ENABLE": "VK_LAYER_VGPU_MANAGER_vgpu",
	}},
	{name: "both gates on", memory: true, core: true, wantEnvs: map[string]string{
		"VGPU_VULKAN_MEMORY_LIMIT": "1", "VGPU_VULKAN_CORE_LIMIT": "1",
		"VGPU_VULKAN_ENABLE": "1", "VK_LOADER_LAYERS_ENABLE": "VK_LAYER_VGPU_MANAGER_vgpu",
	}},
}

func wantManifestMount() *pluginapi.Mount {
	return &pluginapi.Mount{
		ContainerPath: "/etc/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json",
		HostPath:      filepath.Join(HostManagerDirectoryPath, "vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json"),
		ReadOnly:      true,
	}
}

func TestUpdateResponseForVulkanLayer(t *testing.T) {
	for _, tc := range gateCombos {
		t.Run(tc.name, func(t *testing.T) {
			response := &pluginapi.ContainerAllocateResponse{Envs: map[string]string{}}

			updateResponseForVulkanLayer(response, vulkanGates(t, tc.memory, tc.core), vulkanTestPod(), "app")

			// One single-file, read-only mount: the image's own layer
			// manifests in that directory stay visible.
			require.Len(t, response.Mounts, 1)
			assert.Equal(t, wantManifestMount(), response.Mounts[0])
			assert.NotEqual(t, "/etc/vulkan/implicit_layer.d", filepath.Clean(response.Mounts[0].ContainerPath))
			assert.Equal(t, tc.wantEnvs, response.Envs)
			assert.NotContains(t, response.Envs, "VGPU_VULKAN_DISABLE")
		})
	}

	t.Run("no gate set", func(t *testing.T) {
		response := &pluginapi.ContainerAllocateResponse{Envs: map[string]string{}}
		updateResponseForVulkanLayer(response, nil, vulkanTestPod(), "app")
		assert.Equal(t, map[string]string{
			"VGPU_VULKAN_MEMORY_LIMIT": "0", "VGPU_VULKAN_CORE_LIMIT": "0",
		}, response.Envs)
		assert.Len(t, response.Mounts, 1)
	})

	// A container that opted out of vGPU control does not preload the library,
	// so it gets none of it, whatever the gates.
	for _, value := range []string{"true", "1"} {
		t.Run("vGPU control disabled with "+value, func(t *testing.T) {
			response := &pluginapi.ContainerAllocateResponse{Envs: map[string]string{}}
			pod := vulkanTestPod(corev1.EnvVar{Name: util.DisableVGPUEnv, Value: value})
			updateResponseForVulkanLayer(response, vulkanGates(t, true, true), pod, "app")
			assert.Empty(t, response.Mounts)
			assert.Empty(t, response.Envs)
		})
	}
	t.Run("vGPU control explicitly kept", func(t *testing.T) {
		response := &pluginapi.ContainerAllocateResponse{Envs: map[string]string{}}
		pod := vulkanTestPod(corev1.EnvVar{Name: util.DisableVGPUEnv, Value: "false"})
		updateResponseForVulkanLayer(response, vulkanGates(t, true, false), pod, "app")
		assert.Len(t, response.Mounts, 1)
		assert.Equal(t, "1", response.Envs["VGPU_VULKAN_ENABLE"])
	})
}

// The Vulkan items do not depend on how devices reach the container: every
// device-list strategy, CDI ones included, carries the same mount and envs
// out of Allocate, for each combination of the two gates.
func TestVulkanLayerWithEveryDeviceListStrategy(t *testing.T) {
	for _, strategy := range []string{
		util.DeviceListStrategyEnvvar,
		util.DeviceListStrategyVolumeMounts,
		util.DeviceListStrategyCDIAnnotations,
		util.DeviceListStrategyCDICRI,
	} {
		for _, tc := range gateCombos {
			t.Run(strategy+"/"+tc.name, func(t *testing.T) {
				plugin := newAllocateTestPlugin(t, allocateTestGates(t, tc.memory, tc.core), []string{strategy}, allocatingLocalPod(t))

				response := allocateOneContainer(t, plugin)

				mounts, envs := vulkanItems(response)
				require.Len(t, mounts, 1)
				assert.Equal(t, vulkanlayer.ContainerManifestPath, mounts[0].ContainerPath)
				assert.Equal(t, HostVulkanManifestPath, mounts[0].HostPath)
				assert.True(t, mounts[0].ReadOnly)
				assert.Equal(t, tc.wantEnvs, envs)
				assert.NotContains(t, response.Envs, "VGPU_VULKAN_DISABLE")
			})
		}
	}
}

// Allocate is what puts the Vulkan items into the container response, and the
// two switches into the vgpu.config it writes (the file the library prefers
// over the environment): for every gate combination the mount, the envs and
// the two fields agree. The rest of the response is built either way (control:
// the preload mount follows the same opt-out as the Vulkan items).
func TestAllocateInjectsVulkanLayer(t *testing.T) {
	preloadMounted := func(response *pluginapi.ContainerAllocateResponse) bool {
		for _, m := range response.Mounts {
			if m.ContainerPath == ContPreLoadFilePath {
				return true
			}
		}
		return false
	}
	asField := func(on bool) int32 {
		if on {
			return 1
		}
		return 0
	}
	for _, tc := range gateCombos {
		t.Run(tc.name, func(t *testing.T) {
			plugin := newAllocateTestPlugin(t, allocateTestGates(t, tc.memory, tc.core),
				[]string{util.DeviceListStrategyEnvvar}, allocatingLocalPod(t))

			response := allocateOneContainer(t, plugin)

			assert.Equal(t, allocateTestGPU, response.Envs["NVIDIA_VISIBLE_DEVICES"], "control: Allocate built the response")
			assert.True(t, preloadMounted(response), "control: preload mount")
			mounts, envs := vulkanItems(response)
			require.Len(t, mounts, 1)
			assert.Equal(t, wantManifestMount(), mounts[0])
			assert.Equal(t, tc.wantEnvs, envs)

			configPath := filepath.Join(pluginManagerDirectoryPath, "pod-uid_app", "config", VGPUConfigFileName)
			data, err := vgpuconfig.NewMmapResourceData(configPath)
			require.NoError(t, err, "control: the vgpu.config was written")
			t.Cleanup(func() { _ = data.Close() })
			resource := data.GetResource()
			require.NotNil(t, resource)
			assert.Equal(t, asField(tc.memory), resource.VulkanMemoryLimit, "vulkan_memory_limit in vgpu.config")
			assert.Equal(t, asField(tc.core), resource.VulkanCoreLimit, "vulkan_core_limit in vgpu.config")
		})
	}

	t.Run("vGPU control disabled for the container", func(t *testing.T) {
		plugin := newAllocateTestPlugin(t, allocateTestGates(t, true, true), []string{util.DeviceListStrategyEnvvar},
			allocatingLocalPod(t, corev1.EnvVar{Name: util.DisableVGPUEnv, Value: "true"}))

		response := allocateOneContainer(t, plugin)

		assert.Equal(t, allocateTestGPU, response.Envs["NVIDIA_VISIBLE_DEVICES"], "control: Allocate built the response")
		assert.False(t, preloadMounted(response), "control: no preload mount for the opt-out")
		mounts, envs := vulkanItems(response)
		assert.Empty(t, mounts, "no Vulkan mount")
		assert.Empty(t, envs, "no Vulkan env")
	})
}

func readLibraryPath(t *testing.T, path string) string {
	t.Helper()
	data, err := os.ReadFile(path)
	require.NoError(t, err)
	var manifest struct {
		Layer struct {
			LibraryPath string `json:"library_path"`
		} `json:"layer"`
	}
	require.NoError(t, json.Unmarshal(data, &manifest))
	return manifest.Layer.LibraryPath
}

// The manifest is written whatever the gates say: every vGPU container
// mounts it.
func TestEnsureVulkanLayerManifest(t *testing.T) {
	t.Run("writes the manifest", func(t *testing.T) {
		managerDir := t.TempDir()
		require.NoError(t, EnsureVulkanLayerManifest(managerDir))
		path := filepath.Join(managerDir, "vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json")
		libraryPath := readLibraryPath(t, path)
		// Byte-identical to the path mounted for, and listed in, the preload
		// (the image writes ld.so.preload with this literal; see Dockerfile).
		assert.Equal(t, ContVGPUControlFilePath, libraryPath)
		assert.Equal(t, "/etc/vgpu-manager/driver/libvgpu-control.so", libraryPath)
		// The one file written under the plugin's own view of the manager dir
		// sits where Allocate's mount source sits under the host manager dir.
		var written []string
		require.NoError(t, filepath.WalkDir(managerDir, func(p string, d fs.DirEntry, err error) error {
			if err == nil && !d.IsDir() {
				written = append(written, p)
			}
			return err
		}))
		require.Len(t, written, 1)
		writtenRel, err := filepath.Rel(managerDir, written[0])
		require.NoError(t, err)
		mountedRel, err := filepath.Rel(HostManagerDirectoryPath, HostVulkanManifestPath)
		require.NoError(t, err)
		assert.Equal(t, mountedRel, writtenRel)
	})

	t.Run("unwritable target fails", func(t *testing.T) {
		notADir := filepath.Join(t.TempDir(), "file")
		require.NoError(t, os.WriteFile(notADir, nil, 0o644))
		assert.Error(t, EnsureVulkanLayerManifest(notADir))
	})
}
