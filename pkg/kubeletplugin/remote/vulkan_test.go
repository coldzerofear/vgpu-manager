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

package remote

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/coldzerofear/vgpu-manager/pkg/kubeletplugin/featuregates"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	resourceapi "k8s.io/api/resource/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/client-go/kubernetes/fake"
	"k8s.io/client-go/tools/cache"
	"k8s.io/component-base/featuregate"
	draclient "k8s.io/dynamic-resource-allocation/client"
	pkgflags "sigs.k8s.io/dra-driver-nvidia-gpu/pkg/flags"
	"sigs.k8s.io/yaml"
	cdispec "tags.cncf.io/container-device-interface/specs-go"
)

func setInjectGate(t *testing.T, gate string, enabled bool) {
	t.Helper()
	if _, ok := featuregates.FeatureGates().GetAll()[featuregate.Feature(gate)]; !ok {
		t.Fatalf("feature gate %s is not registered", gate)
	}
	previous := featuregates.FeatureGates().Enabled(featuregate.Feature(gate))
	t.Cleanup(func() {
		require.NoError(t, featuregates.FeatureGates().SetFromMap(map[string]bool{gate: previous}))
	})
	require.NoError(t, featuregates.FeatureGates().SetFromMap(map[string]bool{gate: enabled}))
}

// A remote consumer container has no libvgpu-control.so, so a layer
// manifest would point the Vulkan loader at a missing file (invariant L-8):
// with VulkanMemoryLimit on, the inject driver's CDI spec still carries
// nothing Vulkan, in CDI and in NRI mode.
func TestPrepareClaimInjectsNoVulkanLayer(t *testing.T) {
	for _, nriMode := range []bool{false, true} {
		name := "cdi mode"
		if nriMode {
			name = "nri mode"
		}
		t.Run(name, func(t *testing.T) {
			setInjectGate(t, string(featuregates.VulkanMemoryLimit), true)
			setInjectGate(t, string(featuregates.VulkanCoreLimit), true)
			setInjectGate(t, string(featuregates.NRISupport), nriMode)
			require.True(t, featuregates.Enabled(featuregates.VulkanMemoryLimit), "control: the gate is on")

			_, agentURL := startSessionAgent(t, true, "http://10.0.0.1:14833")
			indexer := cache.NewIndexer(cache.MetaNamespaceKeyFunc, cache.Indexers{
				resourceapi.ResourceSliceSelectorPoolName: func(obj interface{}) ([]string, error) {
					return []string{obj.(*resourceapi.ResourceSlice).Spec.Pool.Name}, nil
				},
			})
			require.NoError(t, indexer.Add(&resourceapi.ResourceSlice{
				ObjectMeta: metav1.ObjectMeta{Name: "slice-0"},
				Spec: resourceapi.ResourceSliceSpec{
					Pool:    resourceapi.ResourcePool{Name: "gpu-a"},
					Devices: []resourceapi.Device{*remoteDevice("vgpu-0", "GPU-a0", agentURL, "13.3.0")},
				},
			}))

			artifactsDir := t.TempDir()
			versionDir := filepath.Join(artifactsDir, "12.9")
			require.NoError(t, os.MkdirAll(versionDir, 0o755))
			for _, lib := range []string{"libcuda.so.1", "libnvidia-ml.so.1"} {
				require.NoError(t, os.WriteFile(filepath.Join(versionDir, lib), []byte("so"), 0o644))
			}

			claim := &resourceapi.ResourceClaim{
				ObjectMeta: metav1.ObjectMeta{Name: "c", Namespace: "ns", UID: "uid-vk", ResourceVersion: "1"},
				Spec: resourceapi.ResourceClaimSpec{Devices: resourceapi.DeviceClaim{Requests: []resourceapi.DeviceRequest{
					{Name: "r1", Exactly: &resourceapi.ExactDeviceRequest{}},
				}}},
				Status: resourceapi.ResourceClaimStatus{Allocation: &resourceapi.AllocationResult{
					Devices: resourceapi.DeviceAllocationResult{Results: []resourceapi.DeviceRequestAllocationResult{
						{Request: "r1", Driver: "manager.nvidia.com", Pool: "gpu-a", Device: "vgpu-0"},
					}},
				}},
			}
			cs := fake.NewSimpleClientset(claim.DeepCopy())
			cdiRoot := t.TempDir()
			d := &InjectDriver{
				config: InjectConfig{
					PluginDataDirectoryPath: t.TempDir(),
					ArtifactsDir:            artifactsDir,
					HostArtifactsDir:        "/host/artifacts",
				},
				clients:      pkgflags.ClientSets{Core: cs, Resource: draclient.New(cs)},
				cdi:          newCDIWriter(cdiRoot),
				sliceIndexer: indexer,
				prepared:     map[string]*preparedClaim{},
			}

			result := d.prepareClaim(context.Background(), claim)
			require.NoError(t, result.Err)
			require.NotEmpty(t, result.Devices, "control: the claim was prepared")

			specFiles, err := filepath.Glob(filepath.Join(cdiRoot, "*.yaml"))
			require.NoError(t, err)
			require.Len(t, specFiles, 1)
			data, err := os.ReadFile(specFiles[0])
			require.NoError(t, err)
			var spec cdispec.Spec
			require.NoError(t, yaml.Unmarshal(data, &spec))
			require.NotEmpty(t, spec.Devices)

			edits := []cdispec.ContainerEdits{spec.ContainerEdits}
			for _, dev := range spec.Devices {
				edits = append(edits, dev.ContainerEdits)
			}
			sawPreload := false
			for _, e := range edits {
				for _, env := range e.Env {
					key, _, _ := strings.Cut(env, "=")
					assert.False(t, strings.Contains(key, "VULKAN") || strings.HasPrefix(key, "VK_"),
						"no Vulkan env on a remote consumer, got %s", env)
				}
				for _, m := range e.Mounts {
					assert.NotContains(t, strings.ToLower(m.ContainerPath+"/"+m.HostPath+"/"), "/vulkan/",
						"no Vulkan mount on a remote consumer")
					if m.ContainerPath == "/etc/ld.so.preload" {
						sawPreload = true
					}
				}
			}
			assert.True(t, sawPreload, "control: the remote shim preload is mounted")
		})
	}
}
