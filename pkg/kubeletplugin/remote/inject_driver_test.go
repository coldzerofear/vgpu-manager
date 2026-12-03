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
	"strings"
	"testing"

	resourceapi "k8s.io/api/resource/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/client-go/kubernetes/fake"
	"k8s.io/client-go/tools/cache"
	draclient "k8s.io/dynamic-resource-allocation/client"
	pkgflags "sigs.k8s.io/dra-driver-nvidia-gpu/pkg/flags"
)

// A node without a matching client artifact must fail the prepare before any
// agent is asked to create a session: a session ensured for a claim that can
// never start would only be retried and swept for nothing.
func TestPrepareClaimStagesArtifactBeforeSessions(t *testing.T) {
	agent, agentURL := startSessionAgent(t, true, "http://10.0.0.1:14833")

	indexer := cache.NewIndexer(cache.MetaNamespaceKeyFunc, cache.Indexers{
		resourceapi.ResourceSliceSelectorPoolName: func(obj interface{}) ([]string, error) {
			return []string{obj.(*resourceapi.ResourceSlice).Spec.Pool.Name}, nil
		},
	})
	slice := &resourceapi.ResourceSlice{
		ObjectMeta: metav1.ObjectMeta{Name: "slice-0"},
		Spec: resourceapi.ResourceSliceSpec{
			Pool:    resourceapi.ResourcePool{Name: "gpu-a"},
			Devices: []resourceapi.Device{*remoteDevice("vgpu-0", "GPU-a0", agentURL, "13.3.0")},
		},
	}
	if err := indexer.Add(slice); err != nil {
		t.Fatal(err)
	}

	claim := &resourceapi.ResourceClaim{
		ObjectMeta: metav1.ObjectMeta{Name: "c", Namespace: "ns", UID: "uid-1", ResourceVersion: "1"},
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

	d := &InjectDriver{
		config: InjectConfig{
			PluginDataDirectoryPath: t.TempDir(),
			ArtifactsDir:            t.TempDir(), // no version dir: nothing to stage
			HostArtifactsDir:        "/host/artifacts",
		},
		clients:      pkgflags.ClientSets{Core: cs, Resource: draclient.New(cs)},
		sliceIndexer: indexer,
		prepared:     map[string]*preparedClaim{},
	}

	result := d.prepareClaim(context.Background(), claim)
	if result.Err == nil || !strings.Contains(result.Err.Error(), "no client artifact version") {
		t.Fatalf("expected the missing artifact to fail the prepare, got %v", result.Err)
	}
	agent.mu.Lock()
	defer agent.mu.Unlock()
	if len(agent.requests) != 0 {
		t.Fatalf("no session may be ensured without an artifact, agent got %d EnsureSession call(s)", len(agent.requests))
	}
}
