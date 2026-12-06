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
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/coldzerofear/vgpu-manager/pkg/kubeletplugin/featuregates"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	resourceapi "k8s.io/api/resource/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/types"
	"k8s.io/component-base/featuregate"
	cdispec "tags.cncf.io/container-device-interface/specs-go"
)

// setDRAGate saves and restores one process-wide kubelet-plugin gate; not
// parallel-safe.
func setDRAGate(t *testing.T, gate featuregate.Feature, enabled bool) {
	t.Helper()
	if _, ok := featuregates.FeatureGates().GetAll()[gate]; !ok {
		t.Fatalf("feature gate %s is not registered", gate)
	}
	previous := featuregates.Enabled(gate)
	t.Cleanup(func() {
		require.NoError(t, featuregates.FeatureGates().SetFromMap(map[string]bool{string(gate): previous}))
	})
	require.NoError(t, featuregates.FeatureGates().SetFromMap(map[string]bool{string(gate): enabled}))
}

// envValue returns the value of key in a KEY=VALUE list, and whether it is there.
func envValue(envs []string, key string) (string, bool) {
	for _, env := range envs {
		if k, v, ok := strings.Cut(env, "="); ok && k == key {
			return v, true
		}
	}
	return "", false
}

// vulkanMounts picks the mounts that touch a Vulkan directory. It matches
// path components, not substrings: the test's own temp dir is named after
// the test and so contains "Vulkan".
func vulkanMounts(mounts []*cdispec.Mount) []*cdispec.Mount {
	var out []*cdispec.Mount
	for _, m := range mounts {
		if strings.Contains(m.ContainerPath+"/", "/vulkan/") || strings.Contains(m.HostPath+"/", "/vulkan/") {
			out = append(out, m)
		}
	}
	return out
}

func vulkanEnvs(envs []string) []string {
	var out []string
	for _, env := range envs {
		key, _, _ := strings.Cut(env, "=")
		if strings.Contains(key, "VULKAN") || strings.HasPrefix(key, "VK_") {
			out = append(out, env)
		}
	}
	return out
}

func manifestLibraryPath(t *testing.T, path string) string {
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

// gate combinations of the two independent Vulkan gates: what a claim's
// common container edits carry for each. The manifest mount is always there;
// the two switches (the fallback for vgpu.config, which the DRA path does not
// mount) are 1 or 0; the loader variables only when some gate is on. The
// plugin never injects VGPU_VULKAN_DISABLE: it is the user's own opt-out.
var vulkanGateCombos = []struct {
	name         string
	memory, core bool
	wantEnvs     []string
}{
	{name: "both gates off", wantEnvs: []string{"VGPU_VULKAN_MEMORY_LIMIT=0", "VGPU_VULKAN_CORE_LIMIT=0"}},
	{name: "memory gate only", memory: true, wantEnvs: []string{
		"VGPU_VULKAN_MEMORY_LIMIT=1", "VGPU_VULKAN_CORE_LIMIT=0",
		"VGPU_VULKAN_ENABLE=1", "VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu",
	}},
	{name: "core gate only", core: true, wantEnvs: []string{
		"VGPU_VULKAN_MEMORY_LIMIT=0", "VGPU_VULKAN_CORE_LIMIT=1",
		"VGPU_VULKAN_ENABLE=1", "VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu",
	}},
	{name: "both gates on", memory: true, core: true, wantEnvs: []string{
		"VGPU_VULKAN_MEMORY_LIMIT=1", "VGPU_VULKAN_CORE_LIMIT=1",
		"VGPU_VULKAN_ENABLE=1", "VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu",
	}},
}

func TestClaimCommonContainerEditsVulkanLayer(t *testing.T) {
	for _, nri := range []bool{false, true} {
		for _, tc := range vulkanGateCombos {
			name := tc.name
			if nri {
				name += ", NRI mode"
			}
			t.Run(name, func(t *testing.T) {
				setDRAGate(t, featuregates.VulkanMemoryLimit, tc.memory)
				setDRAGate(t, featuregates.VulkanCoreLimit, tc.core)
				setDRAGate(t, featuregates.NRISupport, nri)
				hostRoot := "/var/lib/vgpu-manager-host"
				manager := &VGPUManager{hostManagerPath: hostRoot, contManagerPath: t.TempDir(), deviceMemoryRatio: 100}
				claim := &resourceapi.ResourceClaim{ObjectMeta: metav1.ObjectMeta{UID: types.UID("claim-vk")}}

				edits := manager.GetClaimCommonContainerEdits(claim).ContainerEdits

				mounts := vulkanMounts(edits.Mounts)
				require.Len(t, mounts, 1)
				assert.Equal(t, &cdispec.Mount{
					ContainerPath: "/etc/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json",
					HostPath:      filepath.Join(hostRoot, "vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json"),
					Options:       []string{"ro", "nosuid", "nodev", "bind"},
				}, mounts[0], "one read-only single-file bind; the directory itself is never covered")
				assert.ElementsMatch(t, tc.wantEnvs, vulkanEnvs(edits.Env))
				_, disabled := envValue(edits.Env, "VGPU_VULKAN_DISABLE")
				assert.False(t, disabled, "VGPU_VULKAN_DISABLE is the user's, never injected")
			})
		}
	}
}

// The manifest names the library by exactly the string LD_PRELOAD carries,
// also with a custom --container-manager-dir, so the loader's dlopen finds
// the preloaded copy instead of mapping the library a second time.
func TestVulkanManifestLibraryPathMatchesPreload(t *testing.T) {
	setDRAGate(t, featuregates.VulkanMemoryLimit, true)
	for _, tc := range []struct {
		name    string
		subPath string
	}{
		{name: "default layout", subPath: "etc/vgpu-manager"},
		{name: "custom --container-manager-dir", subPath: "opt/custom-manager"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			contRoot := filepath.Join(t.TempDir(), tc.subPath)
			require.NoError(t, os.MkdirAll(contRoot, 0o755))
			manager := &VGPUManager{hostManagerPath: "/host/manager", contManagerPath: contRoot, deviceMemoryRatio: 100}

			require.NoError(t, manager.EnsureVulkanLayerManifest())

			edits := manager.GetClaimCommonContainerEdits(
				&resourceapi.ResourceClaim{ObjectMeta: metav1.ObjectMeta{UID: types.UID("claim-vk")}}).ContainerEdits
			preload, ok := envValue(edits.Env, util.LdPreloadEnv)
			require.True(t, ok, "LD_PRELOAD must be injected")
			libraryPath := manifestLibraryPath(t,
				filepath.Join(contRoot, "vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json"))
			assert.Equal(t, preload, libraryPath)
			assert.Equal(t, filepath.Join(contRoot, "driver", "libvgpu-control.so"), libraryPath)
		})
	}
}

// The manifest is written whatever the gates say: every vGPU claim mounts it.
func TestVGPUManagerEnsureVulkanLayerManifest(t *testing.T) {
	for _, tc := range vulkanGateCombos {
		t.Run("writes with "+tc.name, func(t *testing.T) {
			setDRAGate(t, featuregates.VulkanMemoryLimit, tc.memory)
			setDRAGate(t, featuregates.VulkanCoreLimit, tc.core)
			contRoot := t.TempDir()
			manager := &VGPUManager{hostManagerPath: "/host/manager", contManagerPath: contRoot}
			require.NoError(t, manager.EnsureVulkanLayerManifest())
			path := filepath.Join(contRoot, "vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json")
			assert.Equal(t, filepath.Join(contRoot, "driver", "libvgpu-control.so"), manifestLibraryPath(t, path))
		})
	}

	t.Run("unwritable target fails", func(t *testing.T) {
		setDRAGate(t, featuregates.VulkanMemoryLimit, false)
		notADir := filepath.Join(t.TempDir(), "file")
		require.NoError(t, os.WriteFile(notADir, nil, 0o644))
		manager := &VGPUManager{hostManagerPath: "/host/manager", contManagerPath: notADir}
		assert.Error(t, manager.EnsureVulkanLayerManifest())
	})
}

// The vGPU manager NewDeviceState starts with exists only once the Vulkan
// layer manifest is on disk, at the file its claim edits mount; a manifest
// that cannot be written fails the startup instead of yielding a manager.
func TestNewStartupVGPUManagerWritesVulkanLayerManifest(t *testing.T) {
	newConfig := func(contRoot string) *Config {
		return &Config{Flags: &Flags{
			HostManagerDir:      "/host/manager",
			ContainerManagerDir: contRoot,
			DeviceCoresRatio:    100,
			DeviceMemoryRatio:   100,
		}}
	}

	for _, tc := range vulkanGateCombos {
		t.Run("writes the mounted manifest with "+tc.name, func(t *testing.T) {
			setDRAGate(t, featuregates.VulkanMemoryLimit, tc.memory)
			setDRAGate(t, featuregates.VulkanCoreLimit, tc.core)
			contRoot := t.TempDir()

			manager, err := newStartupVGPUManager(nil, newConfig(contRoot))
			require.NoError(t, err)
			require.NotNil(t, manager, "control: the manager was built")

			written := filepath.Join(contRoot, "vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json")
			assert.Equal(t, filepath.Join(contRoot, "driver", "libvgpu-control.so"), manifestLibraryPath(t, written))
			// The claim edits mount the host side of that same file.
			edits := manager.GetClaimCommonContainerEdits(
				&resourceapi.ResourceClaim{ObjectMeta: metav1.ObjectMeta{UID: types.UID("claim-vk")}}).ContainerEdits
			mounts := vulkanMounts(edits.Mounts)
			require.Len(t, mounts, 1)
			assert.Equal(t, "/host/manager/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json", mounts[0].HostPath)
		})
	}

	t.Run("unwritable target fails the startup", func(t *testing.T) {
		setDRAGate(t, featuregates.VulkanMemoryLimit, false)
		notADir := filepath.Join(t.TempDir(), "file")
		require.NoError(t, os.WriteFile(notADir, nil, 0o644))
		manager, err := newStartupVGPUManager(nil, newConfig(notADir))
		require.Error(t, err)
		assert.Contains(t, err.Error(), "unable to write vulkan layer manifest")
		assert.Nil(t, manager)
	})
}
