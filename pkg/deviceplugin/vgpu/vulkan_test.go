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

	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/coldzerofear/vgpu-manager/pkg/util/vulkanlayer"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/component-base/featuregate"
	pluginapi "k8s.io/kubelet/pkg/apis/deviceplugin/v1beta1"
)

// vulkanGate is a device-plugin gate set with only VulkanMemoryLimit in it.
func vulkanGate(t *testing.T, enabled bool) featuregate.FeatureGate {
	t.Helper()
	gate := featuregate.NewFeatureGate()
	require.NoError(t, gate.Add(map[featuregate.Feature]featuregate.FeatureSpec{
		util.VulkanMemoryLimit: {Default: false, PreRelease: featuregate.Alpha},
	}))
	if enabled {
		require.NoError(t, gate.Set(util.VulkanMemoryLimit+"=true"))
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

func TestUpdateResponseForVulkanLayer(t *testing.T) {
	wantMount := &pluginapi.Mount{
		ContainerPath: "/etc/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json",
		HostPath:      filepath.Join(HostManagerDirectoryPath, "vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json"),
		ReadOnly:      true,
	}
	wantEnvs := map[string]string{
		"VGPU_VULKAN_ENABLE":      "1",
		"VK_LOADER_LAYERS_ENABLE": "VK_LAYER_VGPU_MANAGER_vgpu",
	}
	for _, tc := range []struct {
		name   string
		gate   featuregate.FeatureGate
		pod    *corev1.Pod
		inject bool
	}{
		{name: "no gate set", gate: nil, pod: vulkanTestPod()},
		{name: "gate off", gate: vulkanGate(t, false), pod: vulkanTestPod()},
		{name: "gate on", gate: vulkanGate(t, true), pod: vulkanTestPod(), inject: true},
		{
			name: "gate on, vGPU control disabled", gate: vulkanGate(t, true),
			pod: vulkanTestPod(corev1.EnvVar{Name: util.DisableVGPUEnv, Value: "true"}),
		},
		{
			name: "gate on, vGPU control disabled with 1", gate: vulkanGate(t, true),
			pod: vulkanTestPod(corev1.EnvVar{Name: util.DisableVGPUEnv, Value: "1"}),
		},
		{
			name: "gate on, vGPU control explicitly kept", gate: vulkanGate(t, true),
			pod:    vulkanTestPod(corev1.EnvVar{Name: util.DisableVGPUEnv, Value: "false"}),
			inject: true,
		},
	} {
		t.Run(tc.name, func(t *testing.T) {
			response := &pluginapi.ContainerAllocateResponse{Envs: map[string]string{}}

			updateResponseForVulkanLayer(response, tc.gate, tc.pod, "app")

			mounts, envs := vulkanItems(response)
			if !tc.inject {
				assert.Empty(t, mounts, "no Vulkan mount")
				assert.Empty(t, envs, "no Vulkan env")
				assert.Empty(t, response.Mounts)
				assert.Empty(t, response.Envs)
				return
			}
			// One single-file, read-only mount: the image's own layer
			// manifests in that directory stay visible.
			require.Len(t, response.Mounts, 1)
			assert.Equal(t, wantMount, response.Mounts[0])
			assert.NotEqual(t, "/etc/vulkan/implicit_layer.d", filepath.Clean(response.Mounts[0].ContainerPath))
			assert.Equal(t, wantEnvs, response.Envs)
		})
	}
}

// The Vulkan items do not depend on how devices reach the container: every
// device-list strategy, CDI ones included, carries the same mount and envs
// out of Allocate.
func TestVulkanLayerWithEveryDeviceListStrategy(t *testing.T) {
	for _, strategy := range []string{
		util.DeviceListStrategyEnvvar,
		util.DeviceListStrategyVolumeMounts,
		util.DeviceListStrategyCDIAnnotations,
		util.DeviceListStrategyCDICRI,
	} {
		t.Run(strategy, func(t *testing.T) {
			plugin := newAllocateTestPlugin(t, allocateTestGate(t, true), []string{strategy}, allocatingLocalPod(t))

			response := allocateOneContainer(t, plugin)

			mounts, envs := vulkanItems(response)
			require.Len(t, mounts, 1)
			assert.Equal(t, vulkanlayer.ContainerManifestPath, mounts[0].ContainerPath)
			assert.Equal(t, HostVulkanManifestPath, mounts[0].HostPath)
			assert.True(t, mounts[0].ReadOnly)
			assert.Equal(t, "1", envs["VGPU_VULKAN_ENABLE"])
			assert.Equal(t, "VK_LAYER_VGPU_MANAGER_vgpu", envs["VK_LOADER_LAYERS_ENABLE"])
		})
	}
}

// Allocate is what puts the Vulkan items into the container response: with
// the gate on they are there, with it off or with vGPU control disabled for
// the container they are not, and the rest of the response is built either
// way (control: the preload mount follows the same opt-out).
func TestAllocateInjectsVulkanLayer(t *testing.T) {
	preloadMounted := func(response *pluginapi.ContainerAllocateResponse) bool {
		for _, m := range response.Mounts {
			if m.ContainerPath == ContPreLoadFilePath {
				return true
			}
		}
		return false
	}
	for _, tc := range []struct {
		name    string
		gate    bool
		env     []corev1.EnvVar
		inject  bool
		preload bool
	}{
		{name: "gate on", gate: true, inject: true, preload: true},
		{name: "gate off", preload: true},
		{
			name: "gate on, vGPU control disabled", gate: true,
			env: []corev1.EnvVar{{Name: util.DisableVGPUEnv, Value: "true"}},
		},
	} {
		t.Run(tc.name, func(t *testing.T) {
			plugin := newAllocateTestPlugin(t, allocateTestGate(t, tc.gate),
				[]string{util.DeviceListStrategyEnvvar}, allocatingLocalPod(t, tc.env...))

			response := allocateOneContainer(t, plugin)

			assert.Equal(t, allocateTestGPU, response.Envs["NVIDIA_VISIBLE_DEVICES"], "control: Allocate built the response")
			assert.Equal(t, tc.preload, preloadMounted(response), "control: preload mount")
			mounts, envs := vulkanItems(response)
			if !tc.inject {
				assert.Empty(t, mounts, "no Vulkan mount")
				assert.Empty(t, envs, "no Vulkan env")
				return
			}
			require.Len(t, mounts, 1)
			assert.Equal(t, &pluginapi.Mount{
				ContainerPath: vulkanlayer.ContainerManifestPath,
				HostPath:      HostVulkanManifestPath,
				ReadOnly:      true,
			}, mounts[0])
			assert.Equal(t, map[string]string{
				"VGPU_VULKAN_ENABLE":      "1",
				"VK_LOADER_LAYERS_ENABLE": "VK_LAYER_VGPU_MANAGER_vgpu",
			}, envs)
		})
	}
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

func TestEnsureVulkanLayerManifest(t *testing.T) {
	t.Run("gate off writes nothing", func(t *testing.T) {
		managerDir := t.TempDir()
		require.NoError(t, EnsureVulkanLayerManifest(vulkanGate(t, false), managerDir))
		_, err := os.Stat(filepath.Join(managerDir, "vulkan"))
		assert.True(t, os.IsNotExist(err), "no manifest without the gate, got %v", err)
	})

	t.Run("gate on writes the manifest", func(t *testing.T) {
		managerDir := t.TempDir()
		require.NoError(t, EnsureVulkanLayerManifest(vulkanGate(t, true), managerDir))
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

	t.Run("gate on, unwritable target fails", func(t *testing.T) {
		notADir := filepath.Join(t.TempDir(), "file")
		require.NoError(t, os.WriteFile(notADir, nil, 0o644))
		assert.Error(t, EnsureVulkanLayerManifest(vulkanGate(t, true), notADir))
	})

	t.Run("gate off, unwritable target is not touched", func(t *testing.T) {
		notADir := filepath.Join(t.TempDir(), "file")
		require.NoError(t, os.WriteFile(notADir, nil, 0o644))
		assert.NoError(t, EnsureVulkanLayerManifest(vulkanGate(t, false), notADir))
	})
}
