/*
Copyright The Kubernetes Authors.
Copyright 2026 coldzerofear

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

package main

import (
	"testing"

	"github.com/coldzerofear/vgpu-manager/pkg/kubeletplugin"
	"github.com/coldzerofear/vgpu-manager/pkg/kubeletplugin/featuregates"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/stretchr/testify/require"
	"k8s.io/component-base/featuregate"
)

func TestValidateCLIFlagsConsumableShares(t *testing.T) {
	tests := []struct {
		name                 string
		featureGate          bool
		consumableSharesFlag string
		expectErr            bool
	}{
		{
			name:                 "flag unlimited with feature gate enabled succeeds",
			featureGate:          true,
			consumableSharesFlag: "unlimited",
			expectErr:            false,
		},
		{
			name:                 "flag memory with feature gate enabled succeeds",
			featureGate:          true,
			consumableSharesFlag: "memory",
			expectErr:            false,
		},
		{
			name:                 "flag integer 4 with feature gate enabled succeeds",
			featureGate:          true,
			consumableSharesFlag: "4",
			expectErr:            false,
		},
		{
			name:                 "flag integer 0 with feature gate enabled fails",
			featureGate:          true,
			consumableSharesFlag: "0",
			expectErr:            true,
		},
		{
			name:                 "flag integer negative with feature gate enabled fails",
			featureGate:          true,
			consumableSharesFlag: "-2",
			expectErr:            true,
		},
		{
			name:                 "flag unlimited with feature gate disabled fails",
			featureGate:          false,
			consumableSharesFlag: "unlimited",
			expectErr:            true,
		},
		{
			name:                 "flag disabled with feature gate disabled succeeds",
			featureGate:          false,
			consumableSharesFlag: "disabled",
			expectErr:            false,
		},
		{
			name:                 "invalid flag value fails",
			featureGate:          true,
			consumableSharesFlag: "invalid",
			expectErr:            true,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			require.NoError(t, featuregates.FeatureGates().SetFromMap(map[string]bool{
				string(featuregates.ConsumableShares): tc.featureGate,
				string(featuregates.VGPUSupport):      false,
			}))

			flags := &kubeletplugin.Flags{
				ConsumableShares: tc.consumableSharesFlag,
			}

			err := validateCLIFlags(flags)
			if tc.expectErr {
				require.Error(t, err)
			} else {
				require.NoError(t, err)
			}
		})
	}
}

// The memory override is only used for a GPU that shares its memory with the
// host, so there is nothing to oversell: the flags are refused outright rather
// than handing out memory the host also needs.
func TestValidateCLIFlagsMemoryOverrideRefusesOversold(t *testing.T) {
	tests := map[string]struct {
		override  uint
		ratio     uint
		expectErr bool
	}{
		"override without oversold":    {override: 65536, ratio: 100},
		"oversold without an override": {override: 0, ratio: 200},
		"override with oversold":       {override: 65536, ratio: 200, expectErr: true},
		"override with undersold":      {override: 65536, ratio: 50},
		"neither set":                  {override: 0, ratio: 100},
	}

	for name, tc := range tests {
		t.Run(name, func(t *testing.T) {
			require.NoError(t, featuregates.FeatureGates().SetFromMap(map[string]bool{
				string(featuregates.VGPUSupport):      true,
				string(featuregates.ConsumableShares): false,
			}))
			t.Cleanup(func() {
				require.NoError(t, featuregates.FeatureGates().SetFromMap(map[string]bool{
					string(featuregates.VGPUSupport): false,
				}))
			})

			flags := &kubeletplugin.Flags{
				Domain:               util.NvidiaDomain,
				ConsumableShares:     "disabled",
				HostManagerDir:       "/etc/vgpu-manager",
				ContainerManagerDir:  "/etc/vgpu-manager",
				DeviceCoresRatio:     100,
				DeviceMemoryRatio:    tc.ratio,
				DeviceMemoryOverride: tc.override,
			}

			err := validateCLIFlags(flags)
			if tc.expectErr {
				require.Error(t, err)
				require.Contains(t, err.Error(), "--device-memory-ratio must be 100")
				return
			}
			require.NoError(t, err)
		})
	}
}

// The core limit gate is refused in inject mode for the same reason as
// VulkanMemoryLimit, and the two are independent of one another.
func TestValidateCLIFlagsVulkanCoreLimit(t *testing.T) {
	for name, tc := range map[string]struct {
		mode      string
		remote    bool
		memory    bool
		core      bool
		expectErr bool
	}{
		"inject mode with the core gate":     {mode: kubeletplugin.ModeInject, remote: true, core: true, expectErr: true},
		"server mode with the core gate":     {mode: kubeletplugin.ModeServer, core: true},
		"inject mode with both Vulkan gates": {mode: kubeletplugin.ModeInject, remote: true, memory: true, core: true, expectErr: true},
		"server mode with both Vulkan gates": {mode: kubeletplugin.ModeServer, memory: true, core: true},
		"server mode with the memory gate":   {mode: kubeletplugin.ModeServer, memory: true},
	} {
		t.Run(name, func(t *testing.T) {
			gates := map[string]bool{
				string(featuregates.VGPUSupport):                true,
				string(featuregates.RemoteGPUSupport):           tc.remote,
				string(featuregates.VulkanMemoryLimit):          tc.memory,
				string(featuregates.VulkanCoreLimit):            tc.core,
				string(featuregates.NVMLDeviceHealthCheck):      false,
				string(featuregates.SharedSMUtilizationWatcher): false,
				string(featuregates.TopologyDeviceAttributes):   false,
				string(featuregates.ConsumableShares):           false,
				string(featuregates.NRISupport):                 false,
			}
			previous := map[string]bool{}
			for gate := range gates {
				previous[gate] = featuregates.Enabled(featuregate.Feature(gate))
			}
			t.Cleanup(func() { require.NoError(t, featuregates.FeatureGates().SetFromMap(previous)) })
			require.NoError(t, featuregates.FeatureGates().SetFromMap(gates))

			err := validateCLIFlags(&kubeletplugin.Flags{
				PluginMode:          tc.mode,
				Domain:              util.NvidiaDomain,
				ConsumableShares:    "disabled",
				HostManagerDir:      "/etc/vgpu-manager",
				ContainerManagerDir: "/etc/vgpu-manager",
				DeviceCoresRatio:    100,
				DeviceMemoryRatio:   100,
			})
			if tc.expectErr {
				require.Error(t, err)
				require.Contains(t, err.Error(), "to be disabled")
				if !tc.memory {
					require.Contains(t, err.Error(), string(featuregates.VulkanCoreLimit))
				}
				return
			}
			require.NoError(t, err)
		})
	}
}

// An inject-mode (consumer) container has no libvgpu-control.so, so the
// Vulkan layer manifest would point the loader at a missing library: the
// VulkanMemoryLimit gate is refused in inject mode, like the other gates that
// need a local GPU.
func TestValidateCLIFlagsVulkanMemoryLimit(t *testing.T) {
	tests := map[string]struct {
		mode      string
		remote    bool
		vulkan    bool
		expectErr bool
	}{
		"inject mode with the gate":    {mode: kubeletplugin.ModeInject, remote: true, vulkan: true, expectErr: true},
		"inject mode without the gate": {mode: kubeletplugin.ModeInject, remote: true},
		"server mode with the gate":    {mode: kubeletplugin.ModeServer, vulkan: true},
	}

	gates := []string{
		string(featuregates.VGPUSupport),
		string(featuregates.RemoteGPUSupport),
		string(featuregates.VulkanMemoryLimit),
		string(featuregates.NVMLDeviceHealthCheck),
		string(featuregates.SharedSMUtilizationWatcher),
		string(featuregates.TopologyDeviceAttributes),
		string(featuregates.ConsumableShares),
		string(featuregates.NRISupport),
	}
	previous := map[string]bool{}
	for _, gate := range gates {
		previous[gate] = featuregates.Enabled(featuregate.Feature(gate))
	}
	t.Cleanup(func() {
		require.NoError(t, featuregates.FeatureGates().SetFromMap(previous))
	})

	for name, tc := range tests {
		t.Run(name, func(t *testing.T) {
			require.NoError(t, featuregates.FeatureGates().SetFromMap(map[string]bool{
				string(featuregates.VGPUSupport):                true,
				string(featuregates.RemoteGPUSupport):           tc.remote,
				string(featuregates.VulkanMemoryLimit):          tc.vulkan,
				string(featuregates.NVMLDeviceHealthCheck):      false,
				string(featuregates.SharedSMUtilizationWatcher): false,
				string(featuregates.TopologyDeviceAttributes):   false,
				string(featuregates.ConsumableShares):           false,
				string(featuregates.NRISupport):                 false,
			}))

			flags := &kubeletplugin.Flags{
				PluginMode:          tc.mode,
				Domain:              util.NvidiaDomain,
				ConsumableShares:    "disabled",
				HostManagerDir:      "/etc/vgpu-manager",
				ContainerManagerDir: "/etc/vgpu-manager",
				DeviceCoresRatio:    100,
				DeviceMemoryRatio:   100,
			}

			err := validateCLIFlags(flags)
			if tc.expectErr {
				require.Error(t, err)
				require.Contains(t, err.Error(), "--plugin-mode=inject requires feature gate VulkanMemoryLimit to be disabled")
				return
			}
			require.NoError(t, err)
		})
	}
}
