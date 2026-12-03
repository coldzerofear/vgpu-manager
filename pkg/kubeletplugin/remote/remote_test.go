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
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/Masterminds/semver"

	corev1 "k8s.io/api/core/v1"
	resourceapi "k8s.io/api/resource/v1"
	"k8s.io/apimachinery/pkg/api/resource"
	"k8s.io/apimachinery/pkg/types"
	"k8s.io/apimachinery/pkg/util/sets"
	"k8s.io/client-go/tools/cache"
)

func strPtr(s string) *string { return &s }

func remoteDevice(name, uuid, endpoint, cudaVersion string) *resourceapi.Device {
	dev := &resourceapi.Device{
		Name: name,
		Attributes: map[resourceapi.QualifiedName]resourceapi.DeviceAttribute{
			AttrAccessMode:     {StringValue: strPtr(AccessModeRemote)},
			AttrUUID:           {StringValue: strPtr(uuid)},
			AttrServerEndpoint: {StringValue: strPtr(endpoint)},
			// Tests use the same value for both endpoints; production stamps
			// the agent's own URL here.
			AttrAgentEndpoint: {StringValue: strPtr(endpoint)},
		},
	}
	if endpoint == "" {
		delete(dev.Attributes, AttrAgentEndpoint)
	}
	if cudaVersion != "" {
		dev.Attributes[AttrCUDADriverVersion] = resourceapi.DeviceAttribute{VersionValue: strPtr(cudaVersion)}
	}
	return dev
}

func TestParseDevice(t *testing.T) {
	t.Run("local-only device is not remote", func(t *testing.T) {
		dev := &resourceapi.Device{
			Name: "vgpu-0",
			Attributes: map[resourceapi.QualifiedName]resourceapi.DeviceAttribute{
				"type":         {StringValue: strPtr("vgpu")},
				AttrAccessMode: {StringValue: strPtr(AccessModeLocal)},
			},
		}
		_, isRemote, err := ParseDevice(dev)
		if err != nil || isRemote {
			t.Fatalf("expected (not remote, nil), got isRemote=%v err=%v", isRemote, err)
		}
	})

	t.Run("device without accessMode is not remote", func(t *testing.T) {
		_, isRemote, err := ParseDevice(&resourceapi.Device{Name: "gpu-0"})
		if err != nil || isRemote {
			t.Fatalf("expected (not remote, nil), got isRemote=%v err=%v", isRemote, err)
		}
	})

	t.Run("well-formed remote device", func(t *testing.T) {
		info, isRemote, err := ParseDevice(remoteDevice("vgpu-0", "GPU-abc", "10.0.0.1:14833", "12.9.0"))
		if err != nil || !isRemote {
			t.Fatalf("expected remote, got isRemote=%v err=%v", isRemote, err)
		}
		if info.UUID != "GPU-abc" || info.Endpoint != "10.0.0.1:14833" || info.CUDAVersion.String() != "12.9.0" {
			t.Fatalf("unexpected info: %+v", info)
		}
	})

	t.Run("remote device missing endpoint is accepted (EnsureSession supplies it)", func(t *testing.T) {
		dev := remoteDevice("vgpu-0", "GPU-abc", "10.0.0.1:14833", "12.9.0")
		delete(dev.Attributes, AttrServerEndpoint)
		info, isRemote, err := ParseDevice(dev)
		if !isRemote || err != nil || info.Endpoint != "" || info.AgentEndpoint == "" {
			t.Fatalf("expected (remote, ok, empty endpoint), got isRemote=%v err=%v info=%+v", isRemote, err, info)
		}
	})

	t.Run("remote device missing agentEndpoint fails", func(t *testing.T) {
		dev := remoteDevice("vgpu-0", "GPU-abc", "10.0.0.1:14833", "12.9.0")
		delete(dev.Attributes, AttrAgentEndpoint)
		_, isRemote, err := ParseDevice(dev)
		if !isRemote || err == nil {
			t.Fatalf("expected (remote, error), got isRemote=%v err=%v", isRemote, err)
		}
	})

	t.Run("remote device missing cudaDriverVersion fails", func(t *testing.T) {
		_, isRemote, err := ParseDevice(remoteDevice("vgpu-0", "GPU-abc", "10.0.0.1:14833", ""))
		if !isRemote || err == nil {
			t.Fatalf("expected (remote, error), got isRemote=%v err=%v", isRemote, err)
		}
	})

	t.Run("serverCudaVersion lowers the effective ceiling", func(t *testing.T) {
		dev := remoteDevice("vgpu-0", "GPU-abc", "10.0.0.1:14833", "12.9.0")
		dev.Attributes[AttrServerCUDAVersion] = resourceapi.DeviceAttribute{VersionValue: strPtr("12.4.0")}
		info, _, err := ParseDevice(dev)
		if err != nil {
			t.Fatal(err)
		}
		if info.ServerCUDAVersion.String() != "12.4.0" || info.CUDAVersion.String() != "12.4.0" {
			t.Fatalf("expected ceiling 12.4.0, got server=%s effective=%s", info.ServerCUDAVersion, info.CUDAVersion)
		}
	})
}

func TestDecorateAndSelector(t *testing.T) {
	newDevices := func() []resourceapi.Device {
		return []resourceapi.Device{
			{Name: "vgpu-0", Attributes: map[resourceapi.QualifiedName]resourceapi.DeviceAttribute{
				"type":                {StringValue: strPtr("vgpu")},
				AttrUUID:              {StringValue: strPtr("GPU-a")},
				AttrCUDADriverVersion: {VersionValue: strPtr("12.9.0")},
			}},
			{Name: "gpu-1"}, // nil attribute map must be tolerated
		}
	}

	t.Run("local-only stamps accessMode=local and nothing else", func(t *testing.T) {
		devices := newDevices()
		Decorate(devices, nil)
		for _, d := range devices {
			if got := *d.Attributes[AttrAccessMode].StringValue; got != AccessModeLocal {
				t.Fatalf("%s: accessMode=%q", d.Name, got)
			}
			if _, ok := d.Attributes[AttrServerEndpoint]; ok {
				t.Fatalf("%s: local device must not carry an endpoint", d.Name)
			}
		}
	})

	t.Run("remote decorated device round-trips through ParseDevice", func(t *testing.T) {
		devices := newDevices()
		Decorate(devices, &PublishSpec{
			Endpoint:          "http://10.0.0.7:14833",
			AgentEndpoint:     "http://10.0.0.7:14834",
			ServerCUDAVersion: semver.MustParse("12.4.0"),
		})
		info, isRemote, err := ParseDevice(&devices[0])
		if err != nil || !isRemote {
			t.Fatalf("expected remote, got isRemote=%v err=%v", isRemote, err)
		}
		if info.Endpoint != "http://10.0.0.7:14833" || info.UUID != "GPU-a" {
			t.Fatalf("unexpected info: %+v", info)
		}
		// The agent endpoint must be the agent's URL, not the server's.
		if info.AgentEndpoint != "http://10.0.0.7:14834" {
			t.Fatalf("agent endpoint = %q, want the published agent URL", info.AgentEndpoint)
		}
		// Effective ceiling = min(driver 12.9.0, server 12.4.0).
		if info.ServerCUDAVersion.String() != "12.4.0" || info.CUDAVersion.String() != "12.4.0" {
			t.Fatalf("unexpected versions: %+v", info)
		}
		if *devices[0].Attributes["type"].StringValue != "vgpu" {
			t.Fatal("pre-existing type attribute was clobbered")
		}
	})

	t.Run("decorate without server version leaves the attribute out", func(t *testing.T) {
		devices := newDevices()
		Decorate(devices, &PublishSpec{Endpoint: "e:1", AgentEndpoint: "e:2"})
		if _, ok := devices[0].Attributes[AttrServerCUDAVersion]; ok {
			t.Fatal("serverCudaVersion must be absent until the server answered")
		}
	})

	t.Run("pool selector is exactly the operator predicate (one term, ANDed)", func(t *testing.T) {
		reqs, err := ParseNodeSelector("topology.kubernetes.io/zone=az1,gpu-fabric in (a,b),!isolated,tier!=edge")
		if err != nil {
			t.Fatal(err)
		}
		sel := PoolNodeSelector(reqs)
		if len(sel.NodeSelectorTerms) != 1 {
			t.Fatalf("expected exactly 1 term, got %d", len(sel.NodeSelectorTerms))
		}
		got := map[string]corev1.NodeSelectorRequirement{}
		for _, r := range sel.NodeSelectorTerms[0].MatchExpressions {
			got[r.Key] = r
		}
		if len(got) != 4 {
			t.Fatalf("expected 4 ANDed requirements, got %+v", got)
		}
		if r := got["topology.kubernetes.io/zone"]; r.Operator != corev1.NodeSelectorOpIn || r.Values[0] != "az1" {
			t.Fatalf("zone: %+v", r)
		}
		if r := got["gpu-fabric"]; r.Operator != corev1.NodeSelectorOpIn || len(r.Values) != 2 {
			t.Fatalf("fabric: %+v", r)
		}
		if r := got["isolated"]; r.Operator != corev1.NodeSelectorOpDoesNotExist {
			t.Fatalf("isolated: %+v", r)
		}
		if r := got["tier"]; r.Operator != corev1.NodeSelectorOpNotIn || r.Values[0] != "edge" {
			t.Fatalf("tier: %+v", r)
		}
	})

	// Numeric comparisons map to the node-affinity Gt/Lt operators, which the
	// API server accepts only with a single integer value.
	t.Run("numeric comparisons are supported", func(t *testing.T) {
		reqs, err := ParseNodeSelector("gpu-count>2,rack<10")
		if err != nil {
			t.Fatal(err)
		}
		got := map[string]corev1.NodeSelectorRequirement{}
		for _, r := range reqs {
			got[r.Key] = r
		}
		if r := got["gpu-count"]; r.Operator != corev1.NodeSelectorOpGt || len(r.Values) != 1 || r.Values[0] != "2" {
			t.Fatalf("gpu-count: %+v", r)
		}
		if r := got["rack"]; r.Operator != corev1.NodeSelectorOpLt || len(r.Values) != 1 || r.Values[0] != "10" {
			t.Fatalf("rack: %+v", r)
		}
	})

	t.Run("empty or invalid selector is rejected", func(t *testing.T) {
		for _, bad := range []string{"", "   ", "=x", "a=b=c", "zone>abc"} {
			if _, err := ParseNodeSelector(bad); err == nil {
				t.Errorf("%q should be rejected", bad)
			}
		}
	})
}

func TestResolveRemoteDevicesAndPartitions(t *testing.T) {
	slice := func(pool string, devs ...*resourceapi.Device) *resourceapi.ResourceSlice {
		s := &resourceapi.ResourceSlice{Spec: resourceapi.ResourceSliceSpec{Pool: resourceapi.ResourcePool{Name: pool}}}
		for _, d := range devs {
			s.Spec.Devices = append(s.Spec.Devices, *d)
		}
		return s
	}
	indexer := cache.NewIndexer(cache.MetaNamespaceKeyFunc, cache.Indexers{
		resourceapi.ResourceSliceSelectorPoolName: func(obj interface{}) ([]string, error) {
			return []string{obj.(*resourceapi.ResourceSlice).Spec.Pool.Name}, nil
		},
	})
	for i, s := range []*resourceapi.ResourceSlice{
		slice("node-a", remoteDevice("vgpu-0", "GPU-a0", "server-a:14833", "12.9.0"), remoteDevice("vgpu-1", "GPU-a1", "server-a:14833", "12.9.0")),
		slice("node-b", remoteDevice("vgpu-0", "GPU-b0", "server-b:14833", "12.4.0")),
		slice("node-c", &resourceapi.Device{Name: "vgpu-0", Attributes: map[resourceapi.QualifiedName]resourceapi.DeviceAttribute{
			AttrAccessMode: {StringValue: strPtr(AccessModeLocal)},
		}}),
	} {
		s.Name = fmt.Sprintf("slice-%d", i)
		if err := indexer.Add(s); err != nil {
			t.Fatal(err)
		}
	}
	d := &InjectDriver{sliceIndexer: indexer}

	claim := func(results ...resourceapi.DeviceRequestAllocationResult) *resourceapi.ResourceClaim {
		return &resourceapi.ResourceClaim{
			Spec: resourceapi.ResourceClaimSpec{Devices: resourceapi.DeviceClaim{Requests: []resourceapi.DeviceRequest{
				{Name: "ctr0", Exactly: &resourceapi.ExactDeviceRequest{}},
				{Name: "ctr1", Exactly: &resourceapi.ExactDeviceRequest{}},
				{Name: "fa", FirstAvailable: []resourceapi.DeviceSubRequest{{Name: "big"}, {Name: "small"}}},
			}}},
			Status: resourceapi.ResourceClaimStatus{Allocation: &resourceapi.AllocationResult{
				Devices: resourceapi.DeviceAllocationResult{Results: results},
			}},
		}
	}
	result := func(request, pool, device string) resourceapi.DeviceRequestAllocationResult {
		return resourceapi.DeviceRequestAllocationResult{Request: request, Driver: "manager.nvidia.com", Pool: pool, Device: device}
	}

	t.Run("resolves devices, folds subrequests, partitions by resolver key", func(t *testing.T) {
		c := claim(
			result("ctr0", "node-b", "vgpu-0"),
			result("ctr1", "node-a", "vgpu-0"),
			result("fa/small", "node-a", "vgpu-1"),
			resourceapi.DeviceRequestAllocationResult{Request: "x", Driver: "other.driver", Pool: "p", Device: "d"}, // ignored
		)
		devices, err := d.resolveRemoteDevices(c)
		if err != nil {
			t.Fatal(err)
		}
		if len(devices) != 3 || devices[2].mainRequest != "fa" || devices[2].index != 2 {
			t.Fatalf("unexpected devices: %+v", devices)
		}
		if cudaFloor(devices).String() != "12.4.0" {
			t.Fatalf("expected CUDA floor 12.4.0, got %s", cudaFloor(devices))
		}

		// ctr1 and fa share one container -> one partition; ctr0 is alone.
		parts := buildPartitions(devices, map[string]string{"ctr1": "pod-abc-c1", "fa": "pod-abc-c1"})
		if len(parts) != 2 {
			t.Fatalf("expected 2 partitions, got %d", len(parts))
		}
		want := endpointInfo{serverEndpoint: "server-b:14833", agentEndpoint: "server-b:14833"}
		if parts[0].key != "ctr0" || len(parts[0].results) != 1 || parts[0].endpoints[0] != want {
			t.Fatalf("fallback partition: %+v", parts[0])
		}
		if parts[1].key != "pod-abc-c1" || len(parts[1].results) != 2 || len(parts[1].endpoints) != 1 ||
			len(parts[1].requests) != 2 || parts[1].requests[0] != "ctr1" || parts[1].requests[1] != "fa" {
			t.Fatalf("resolved partition: %+v", parts[1])
		}
	})

	t.Run("unknown pool/device and local-only devices fail", func(t *testing.T) {
		for _, c := range []*resourceapi.ResourceClaim{
			claim(result("ctr0", "node-x", "vgpu-0")),
			claim(result("ctr0", "node-a", "vgpu-9")),
			claim(result("ctr0", "node-c", "vgpu-0")),
			claim(result("nope", "node-a", "vgpu-0")), // request not in spec
		} {
			if _, err := d.resolveRemoteDevices(c); err == nil {
				t.Fatalf("expected error for %+v", c.Status.Allocation.Devices.Results[0])
			}
		}
	})
}

func TestSessionHelpers(t *testing.T) {
	tok, err := NewSessionToken()
	if err != nil || len(tok) != 32 {
		t.Fatalf("token: %q %v", tok, err)
	}
	k1, k2 := SessionAnnotationKey("pod-abc-ctr0"), SessionAnnotationKey("pod-abc-ctr1")
	if k1 == k2 || len(k1) > 63+len("manager.nvidia.com/") || !strings.HasPrefix(k1, "manager.nvidia.com/session-") {
		t.Fatalf("annotation keys: %s %s", k1, k2)
	}
	if got := cdiDeviceID(resultDevice{result: resourceapi.DeviceRequestAllocationResult{Request: "fa/small", Device: "vgpu-1", ShareID: func() *types.UID { u := types.UID("s1"); return &u }()}}, 0); got != "fa-small-vgpu-1-share-s1" {
		t.Fatalf("cdi id: %s", got)
	}
	c := &resourceapi.ResourceClaim{Spec: resourceapi.ResourceClaimSpec{Devices: resourceapi.DeviceClaim{Requests: []resourceapi.DeviceRequest{
		{Name: "a", Exactly: &resourceapi.ExactDeviceRequest{}}, {Name: "b", Exactly: &resourceapi.ExactDeviceRequest{}},
	}}}}
	results := []resourceapi.DeviceRequestAllocationResult{{Request: "a"}, {Request: "b"}}
	if got := FilterResultsByRequests(c, results, []string{"b"}); len(got) != 1 || got[0].Request != "b" {
		t.Fatalf("filter: %+v", got)
	}
	if got := FilterResultsByRequests(c, results, nil); len(got) != 2 {
		t.Fatalf("empty filter must keep everything: %+v", got)
	}
}

func TestSessionEnv(t *testing.T) {
	// Old client shims read LUPINE_SESSION, lupine v2.2+ reads
	// LUPINE_WORKLOAD_ID; both must carry the same token.
	got := sessionEnv("0123456789abcdef0123456789abcdef")
	want := []string{
		"LUPINE_SESSION=0123456789abcdef0123456789abcdef",
		"LUPINE_WORKLOAD_ID=0123456789abcdef0123456789abcdef",
	}
	if strings.Join(got, "\n") != strings.Join(want, "\n") {
		t.Fatalf("sessionEnv = %q, want %q", got, want)
	}
}

func TestSelectArtifact(t *testing.T) {
	dir := t.TempDir()
	for _, v := range []string{"11.8", "12.4.1", "12.9.1", "13.1.0", "not-a-version"} {
		if err := os.Mkdir(filepath.Join(dir, v), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	// Only 12.9.1 carries nvidia-smi, like a mixed set of artifact images.
	if err := os.WriteFile(filepath.Join(dir, "12.9.1", "nvidia-smi"), []byte("elf"), 0o755); err != nil {
		t.Fatal(err)
	}
	// A control-library file next to the version dirs must be ignored.
	if err := os.WriteFile(filepath.Join(dir, "libvgpu-control.so.1.0.0"), nil, 0o644); err != nil {
		t.Fatal(err)
	}
	mustVer := func(s string) *DeviceInfo {
		info, _, err := ParseDevice(remoteDevice("d", "GPU-x", "e:1", s))
		if err != nil {
			t.Fatal(err)
		}
		return info
	}

	t.Run("picks highest version at or below server ceiling, host path for the mount", func(t *testing.T) {
		sel, err := selectArtifact(dir, "/host"+dir, mustVer("12.9.0").CUDAVersion)
		if err != nil {
			t.Fatal(err)
		}
		// 12.9.1 > 12.9.0, so 12.4.1 is the best admissible artifact.
		if sel.Name != "12.4.1" {
			t.Fatalf("expected 12.4.1, got %s", sel.Name)
		}
		if sel.HostDir != filepath.Join("/host"+dir, "12.4.1") {
			t.Fatalf("host dir must derive from the host artifacts dir: %s", sel.HostDir)
		}
		if sel.NvidiaSMIHost != "" {
			t.Fatalf("no nvidia-smi in 12.4.1, but NvidiaSMIHost=%q", sel.NvidiaSMIHost)
		}
		if sel.ContainerDir != "/etc/vgpu-manager/driver" {
			t.Fatalf("unexpected container paths: %+v", sel)
		}
	})

	t.Run("no admissible version errors", func(t *testing.T) {
		_, err := selectArtifact(dir, dir, mustVer("11.7.0").CUDAVersion)
		if err == nil {
			t.Fatal("expected error when every artifact is newer than the server")
		}
		// No legacy dir here, so the error must not send anyone looking for one.
		if strings.Contains(err.Error(), "legacy") {
			t.Fatalf("error mentions legacy dirs although there are none: %v", err)
		}
	})
}

func TestSelectArtifactSkipsLegacyBundleDir(t *testing.T) {
	server := semver.MustParse("13.3.73")
	mkdirs := func(t *testing.T, dir string, names ...string) {
		t.Helper()
		for _, n := range names {
			if err := os.Mkdir(filepath.Join(dir, n), 0o755); err != nil {
				t.Fatal(err)
			}
		}
	}
	// A bundle-installed dir: named after the server's full CUDA version and
	// marked with .etag.
	mkLegacy := func(t *testing.T, dir string) {
		t.Helper()
		mkdirs(t, dir, "13.3.73")
		if err := os.WriteFile(filepath.Join(dir, "13.3.73", ".etag"), []byte("\"abc\""), 0o644); err != nil {
			t.Fatal(err)
		}
	}

	t.Run("init-seeded dir wins over a higher legacy dir", func(t *testing.T) {
		dir := t.TempDir()
		mkLegacy(t, dir)
		mkdirs(t, dir, "13.3.1")
		for range 2 { // the second call hits the warn-once path
			sel, err := selectArtifact(dir, "/host"+dir, server)
			if err != nil {
				t.Fatal(err)
			}
			if sel.Name != "13.3.1" {
				t.Fatalf("expected 13.3.1, got %s", sel.Name)
			}
		}
	})

	t.Run("a dir whose .etag cannot be stat'ed is skipped", func(t *testing.T) {
		if os.Geteuid() == 0 {
			// root ignores the dir's mode bits, so the stat would succeed.
			t.Skip("needs a non-root user: root bypasses the 0000 dir permission")
		}
		dir := t.TempDir()
		mkdirs(t, dir, "13.3.73", "13.3.1")
		unknown := filepath.Join(dir, "13.3.73")
		if err := os.Chmod(unknown, 0o000); err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { _ = os.Chmod(unknown, 0o755) })
		if _, err := os.Lstat(filepath.Join(unknown, ".etag")); err == nil || errors.Is(err, fs.ErrNotExist) {
			t.Fatalf("test setup: stat of .etag must fail with something other than not-exist, got %v", err)
		}
		for range 2 { // the second call hits the warn-once path
			sel, err := selectArtifact(dir, "/host"+dir, server)
			if err != nil {
				t.Fatal(err)
			}
			if sel.Name != "13.3.1" {
				t.Fatalf("a dir of unknown origin must not be selected, got %s", sel.Name)
			}
		}
	})

	t.Run("only a legacy dir means no usable version", func(t *testing.T) {
		dir := t.TempDir()
		mkLegacy(t, dir)
		_, err := selectArtifact(dir, dir, server)
		if err == nil {
			t.Fatal("expected error when the only version dir is a legacy bundle dir")
		}
		if !strings.Contains(err.Error(), "no client artifact version") ||
			!strings.Contains(err.Error(), "skipped legacy bundle dirs: [13.3.73]") {
			t.Fatalf("unexpected error: %v", err)
		}
	})
}

func TestPreparedCheckpointRoundTrip(t *testing.T) {
	dir := t.TempDir()
	d := &InjectDriver{config: InjectConfig{PluginDataDirectoryPath: dir}, prepared: map[string]*preparedClaim{}}
	claim := &resourceapi.ResourceClaim{}
	claim.Name, claim.Namespace, claim.UID = "c", "ns", "uid-1"
	d.recordPrepared(claim, nil)
	if !d.isClaimPrepared(context.Background(), "uid-1") {
		t.Fatal("recorded claim must be prepared")
	}
	data, err := os.ReadFile(filepath.Join(dir, preparedCheckpointFile))
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(data), `"uid-1"`) || !strings.Contains(string(data), `"name":"c"`) {
		t.Fatalf("checkpoint content: %s", data)
	}
	d.forgetPrepared("uid-1")
	if d.isClaimPrepared(context.Background(), "uid-1") {
		t.Fatal("forgotten claim must not be prepared")
	}
	if data, _ := os.ReadFile(filepath.Join(dir, preparedCheckpointFile)); strings.Contains(string(data), "uid-1") {
		t.Fatalf("checkpoint must drop forgotten claims: %s", data)
	}
}

func TestParseDeviceServerCUDAVersion(t *testing.T) {
	withServer := func(serverVersion string) *resourceapi.Device {
		dev := remoteDevice("vgpu-0", "GPU-abc", "10.0.0.1:14833", "13.3.0")
		dev.Attributes[AttrServerCUDAVersion] = resourceapi.DeviceAttribute{VersionValue: strPtr(serverVersion)}
		return dev
	}

	t.Run("server built for an older CUDA lowers the ceiling", func(t *testing.T) {
		info, _, err := ParseDevice(withServer("12.9.1"))
		if err != nil {
			t.Fatal(err)
		}
		if info.CUDAVersion.String() != "12.9.1" || info.ServerCUDAVersion.String() != "12.9.1" {
			t.Fatalf("unexpected info: %+v", info)
		}
	})

	t.Run("server newer than the driver keeps the driver ceiling", func(t *testing.T) {
		info, _, err := ParseDevice(withServer("13.3.73"))
		if err != nil {
			t.Fatal(err)
		}
		if info.CUDAVersion.String() != "13.3.0" || info.ServerCUDAVersion.String() != "13.3.73" {
			t.Fatalf("unexpected info: %+v", info)
		}
	})

	t.Run("no serverCudaVersion yet keeps the driver ceiling and nil server", func(t *testing.T) {
		info, _, err := ParseDevice(remoteDevice("vgpu-0", "GPU-abc", "10.0.0.1:14833", "13.3.0"))
		if err != nil {
			t.Fatal(err)
		}
		if info.CUDAVersion.String() != "13.3.0" || info.ServerCUDAVersion != nil {
			t.Fatalf("unexpected info: %+v", info)
		}
	})

	t.Run("unparseable serverCudaVersion fails", func(t *testing.T) {
		if _, _, err := ParseDevice(withServer("cuda-13")); err == nil {
			t.Fatal("expected an error")
		}
	})

	t.Run("Decorate stamps serverCudaVersion only once known", func(t *testing.T) {
		devices := []resourceapi.Device{{Name: "vgpu-0", Attributes: map[resourceapi.QualifiedName]resourceapi.DeviceAttribute{
			AttrUUID:              {StringValue: strPtr("GPU-a")},
			AttrCUDADriverVersion: {VersionValue: strPtr("13.3.0")},
		}}}
		Decorate(devices, &PublishSpec{Endpoint: "10.0.0.7:14833", AgentEndpoint: "10.0.0.7:14834"})
		if _, ok := devices[0].Attributes[AttrServerCUDAVersion]; ok {
			t.Fatal("serverCudaVersion must be absent before the server answered")
		}
		Decorate(devices, &PublishSpec{Endpoint: "10.0.0.7:14833", AgentEndpoint: "10.0.0.7:14834", ServerCUDAVersion: semver.MustParse("12.9.1")})
		info, _, err := ParseDevice(&devices[0])
		if err != nil {
			t.Fatal(err)
		}
		if info.CUDAVersion.String() != "12.9.1" {
			t.Fatalf("expected the server version to win, got %s", info.CUDAVersion)
		}
	})
}

func TestSelectArtifactNvidiaSMI(t *testing.T) {
	dir := t.TempDir()
	if err := os.Mkdir(filepath.Join(dir, "12.9.1"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "12.9.1", "nvidia-smi"), []byte("elf"), 0o755); err != nil {
		t.Fatal(err)
	}
	sel, err := selectArtifact(dir, "/host"+dir, semver.MustParse("13.0.0"))
	if err != nil {
		t.Fatal(err)
	}
	// The mount source must be the host-visible path of the picked version.
	if sel.NvidiaSMIHost != filepath.Join("/host"+dir, "12.9.1", "nvidia-smi") {
		t.Fatalf("unexpected NvidiaSMIHost: %q", sel.NvidiaSMIHost)
	}
}

func TestEnsureLdPreloadFile(t *testing.T) {
	artifacts := t.TempDir()
	verDir := filepath.Join(artifacts, "12.9.1")
	if err := os.MkdirAll(verDir, 0o755); err != nil {
		t.Fatal(err)
	}
	sel := &artifactSelection{
		Name:         "12.9.1",
		HostDir:      "/host/etc/vgpu-manager/driver/12.9.1",
		ContainerDir: "/etc/vgpu-manager/driver",
	}

	t.Run("missing libcuda fails the prepare", func(t *testing.T) {
		if _, err := ensureLdPreloadFile(artifacts, sel); err == nil {
			t.Fatal("expected error without libcuda.so.1")
		}
	})

	writeShim := func(name string) {
		if err := os.WriteFile(filepath.Join(verDir, name), []byte("x"), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	readPreload := func() string {
		b, err := os.ReadFile(filepath.Join(verDir, RemoteLdPreload))
		if err != nil {
			t.Fatal(err)
		}
		return string(b)
	}

	t.Run("libcuda alone is not enough (both shims are mandatory)", func(t *testing.T) {
		writeShim("libcuda.so.1")
		_, err := ensureLdPreloadFile(artifacts, sel)
		if err == nil {
			t.Fatal("expected error without libnvidia-ml.so.1")
		}
		// The message prepare reports is unchanged; refresh tells it apart.
		if err.Error() != "client artifact 12.9.1 has no libnvidia-ml.so*" || !errors.Is(err, ErrMissingRequiredShim) {
			t.Fatalf("unexpected error: %q (is ErrMissingRequiredShim: %v)", err, errors.Is(err, ErrMissingRequiredShim))
		}
	})

	t.Run("both shims present", func(t *testing.T) {
		writeShim("libnvidia-ml.so.1")
		host, err := ensureLdPreloadFile(artifacts, sel)
		if err != nil {
			t.Fatal(err)
		}
		if host != "/host/etc/vgpu-manager/driver/12.9.1/"+RemoteLdPreload {
			t.Fatalf("host path: %s", host)
		}
		want := "/etc/vgpu-manager/driver/libcuda.so.1\n/etc/vgpu-manager/driver/libnvidia-ml.so.1\n"
		if got := readPreload(); got != want {
			t.Fatalf("content: %q", got)
		}
		// Idempotent: unchanged content is left alone.
		before, _ := os.Stat(filepath.Join(verDir, RemoteLdPreload))
		if _, err := ensureLdPreloadFile(artifacts, sel); err != nil {
			t.Fatal(err)
		}
		after, _ := os.Stat(filepath.Join(verDir, RemoteLdPreload))
		if !after.ModTime().Equal(before.ModTime()) {
			t.Fatal("unchanged content must not be rewritten")
		}
	})
}

func TestRefreshLdPreloadFiles(t *testing.T) {
	artifacts := t.TempDir()
	mkVer := func(t *testing.T, name string, files ...string) {
		t.Helper()
		dir := filepath.Join(artifacts, name)
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		for _, f := range files {
			if err := os.WriteFile(filepath.Join(dir, f), []byte("x"), 0o755); err != nil {
				t.Fatal(err)
			}
		}
	}
	preloadOf := func(name string) string { return filepath.Join(artifacts, name, RemoteLdPreload) }
	readPreload := func(t *testing.T, name string) string {
		t.Helper()
		b, err := os.ReadFile(preloadOf(name))
		if err != nil {
			t.Fatal(err)
		}
		return string(b)
	}
	const (
		cuda   = "/etc/vgpu-manager/driver/libcuda.so.1\n"
		cublas = "/etc/vgpu-manager/driver/libcublas.so.12\n"
		nvml   = "/etc/vgpu-manager/driver/libnvidia-ml.so.1\n"
	)

	mkVer(t, "13.3.1", "libcuda.so.1", "libnvidia-ml.so.1", "libcublas.so.12")
	mkVer(t, "12.9.1", "libcuda.so.1", "libnvidia-ml.so.1")
	mkVer(t, "12.4.1", "libcuda.so.1") // no libnvidia-ml.so.1: unusable
	mkVer(t, "13.3.73", "libcuda.so.1", "libnvidia-ml.so.1", legacyBundleEtagFile)
	mkVer(t, "not-a-version", "libcuda.so.1", "libnvidia-ml.so.1")
	if err := os.WriteFile(filepath.Join(artifacts, "libvgpu-control.so"), nil, 0o644); err != nil {
		t.Fatal(err)
	}

	// 12.4.1 lacks a required shim: that only warns, the call still succeeds.
	if err := RefreshLdPreloadFiles(artifacts, "/host"+artifacts); err != nil {
		t.Fatal(err)
	}

	t.Run("every usable version dir gets its preload list", func(t *testing.T) {
		if got := readPreload(t, "13.3.1"); got != cublas+cuda+nvml {
			t.Fatalf("13.3.1 preload: %q", got)
		}
		if got := readPreload(t, "12.9.1"); got != cuda+nvml {
			t.Fatalf("12.9.1 preload: %q", got)
		}
	})

	t.Run("legacy, non-version and broken dirs are left without one", func(t *testing.T) {
		for _, name := range []string{"13.3.73", "not-a-version", "12.4.1"} {
			if _, err := os.Lstat(preloadOf(name)); !os.IsNotExist(err) {
				t.Fatalf("%s must not get a preload list (err=%v)", name, err)
			}
		}
	})

	t.Run("unchanged lists are not rewritten", func(t *testing.T) {
		before, err := os.Stat(preloadOf("12.9.1"))
		if err != nil {
			t.Fatal(err)
		}
		if err := RefreshLdPreloadFiles(artifacts, "/host"+artifacts); err != nil {
			t.Fatal(err)
		}
		after, err := os.Stat(preloadOf("12.9.1"))
		if err != nil {
			t.Fatal(err)
		}
		if !os.SameFile(before, after) || !after.ModTime().Equal(before.ModTime()) {
			t.Fatal("an unchanged preload list must keep its inode and mtime")
		}
	})

	t.Run("a dir replaced by the init container gets a list for its new content", func(t *testing.T) {
		stale := filepath.Join(artifacts, ".stale-13.3.1-1700000000")
		if err := os.Rename(filepath.Join(artifacts, "13.3.1"), stale); err != nil {
			t.Fatal(err)
		}
		mkVer(t, "13.3.1", "libcuda.so.1", "libnvidia-ml.so.1") // new release: no cublas shim, no preload
		if err := RefreshLdPreloadFiles(artifacts, "/host"+artifacts); err != nil {
			t.Fatal(err)
		}
		if got := readPreload(t, "13.3.1"); got != cuda+nvml {
			t.Fatalf("replaced 13.3.1 preload: %q", got)
		}
		b, err := os.ReadFile(filepath.Join(stale, RemoteLdPreload))
		if err != nil || string(b) != cublas+cuda+nvml {
			t.Fatalf("the moved-away dir keeps its old list for running pods: %q %v", b, err)
		}
	})

	t.Run("a missing artifacts dir is an error", func(t *testing.T) {
		err := RefreshLdPreloadFiles(filepath.Join(artifacts, "missing"), "/host/missing")
		if err == nil || !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("expected a not-exist error, got %v", err)
		}
	})

	t.Run("a preload list that cannot be written is an error", func(t *testing.T) {
		if os.Geteuid() == 0 {
			// root ignores the directory's mode bits, so the write would succeed.
			t.Skip("needs a non-root user: root bypasses the read-only dir permission")
		}
		mkVer(t, "12.8.1", "libcuda.so.1", "libnvidia-ml.so.1")
		readOnly := filepath.Join(artifacts, "12.8.1")
		if err := os.Chmod(readOnly, 0o500); err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { _ = os.Chmod(readOnly, 0o755) })
		err := RefreshLdPreloadFiles(artifacts, "/host"+artifacts)
		if err == nil || errors.Is(err, ErrMissingRequiredShim) || !errors.Is(err, os.ErrPermission) {
			t.Fatalf("expected a permission error, got %v", err)
		}
	})
}

func TestDecorateUnreachable(t *testing.T) {
	newDevices := func() []resourceapi.Device {
		return []resourceapi.Device{{Name: "vgpu-0", Attributes: map[resourceapi.QualifiedName]resourceapi.DeviceAttribute{
			AttrUUID:              {StringValue: strPtr("GPU-a")},
			AttrCUDADriverVersion: {VersionValue: strPtr("12.9.0")},
		}}}
	}
	// The agent has not reported endpoints yet: remote, tainted, no
	// endpoint or server-version attributes.
	devices := newDevices()
	Decorate(devices, &PublishSpec{ServerCUDAVersion: semver.MustParse("12.4.0")})
	dev := devices[0]
	if StringAttr(&dev, AttrAccessMode) != AccessModeRemote {
		t.Fatalf("accessMode = %q", StringAttr(&dev, AttrAccessMode))
	}
	for _, name := range []resourceapi.QualifiedName{AttrServerEndpoint, AttrAgentEndpoint, AttrServerCUDAVersion} {
		if _, ok := dev.Attributes[name]; ok {
			t.Errorf("%s must be absent while unreachable", name)
		}
	}
	if len(dev.Taints) != 1 || dev.Taints[0].Key != TaintKeyRemoteUnavailable || dev.Taints[0].Effect != resourceapi.DeviceTaintEffectNoSchedule {
		t.Fatalf("taints = %+v", dev.Taints)
	}
	// ParseDevice refuses it: without an agent endpoint nothing can be prepared.
	if _, isRemote, err := ParseDevice(&dev); !isRemote || err == nil {
		t.Fatalf("expected (remote, error), got isRemote=%v err=%v", isRemote, err)
	}

	// Only the agent endpoint known is still unreachable (no server to hand
	// out); both known clears the taint.
	devices = newDevices()
	Decorate(devices, &PublishSpec{AgentEndpoint: "grpc://10.0.0.7:14834"})
	if len(devices[0].Taints) != 1 {
		t.Fatalf("agent-only spec must stay tainted: %+v", devices[0].Taints)
	}
	devices = newDevices()
	Decorate(devices, &PublishSpec{Endpoint: "http://10.0.0.7:14833", AgentEndpoint: "grpc://10.0.0.7:14834"})
	if len(devices[0].Taints) != 0 {
		t.Fatalf("reachable spec must not taint: %+v", devices[0].Taints)
	}
}

func TestDecorateIdempotentOnOneDevice(t *testing.T) {
	// Health taints already on the device must survive, ours must not
	// accumulate, and it must be removed once the spec becomes reachable --
	// on the same Device value, without relying on the caller rebuilding it.
	health := resourceapi.DeviceTaint{Key: "example.com/xid", Value: "79", Effect: resourceapi.DeviceTaintEffectNoSchedule}
	devices := []resourceapi.Device{{Name: "vgpu-0", Taints: []resourceapi.DeviceTaint{health}}}
	unreachable := &PublishSpec{}
	reachable := &PublishSpec{Endpoint: "http://10.0.0.7:14833", AgentEndpoint: "grpc://10.0.0.7:14834", ServerCUDAVersion: semver.MustParse("12.4.0")}

	Decorate(devices, unreachable)
	Decorate(devices, unreachable)
	if got := devices[0].Taints; len(got) != 2 || got[0] != health || got[1].Key != TaintKeyRemoteUnavailable {
		t.Fatalf("after two unreachable passes: %+v", got)
	}

	Decorate(devices, reachable)
	if got := devices[0].Taints; len(got) != 1 || got[0] != health {
		t.Fatalf("reachable must clear our taint and keep the health taint: %+v", got)
	}
	if _, ok := devices[0].Attributes[AttrServerCUDAVersion]; !ok {
		t.Fatal("reachable must publish the version")
	}

	// Back to unreachable on the same value: attributes gone, taint back once.
	Decorate(devices, unreachable)
	for _, name := range []resourceapi.QualifiedName{AttrServerEndpoint, AttrAgentEndpoint, AttrServerCUDAVersion} {
		if _, ok := devices[0].Attributes[name]; ok {
			t.Errorf("%s must be removed when the spec loses its endpoints", name)
		}
	}
	if got := devices[0].Taints; len(got) != 2 {
		t.Fatalf("taint must be set exactly once: %+v", got)
	}

	// A device without any taint stays nil-tainted when reachable.
	plain := []resourceapi.Device{{Name: "vgpu-1"}}
	Decorate(plain, reachable)
	if plain[0].Taints != nil {
		t.Fatalf("untainted device must stay untainted: %+v", plain[0].Taints)
	}

	// The caller's backing array is never grown in place.
	shared := make([]resourceapi.DeviceTaint, 1, 4)
	shared[0] = health
	alias := shared[:1]
	dev := []resourceapi.Device{{Name: "vgpu-2", Taints: shared}}
	Decorate(dev, unreachable)
	if len(alias[:2]) == 2 && alias[:2][1].Key == TaintKeyRemoteUnavailable {
		t.Fatal("append wrote into the caller's spare capacity")
	}
}

func TestClaimSessionTokens(t *testing.T) {
	got := ClaimSessionTokens(map[string]string{
		SessionAnnotationKey("a"): "tok-a",
		SessionAnnotationKey("b"): "tok-b",
		SessionAnnotationKey("c"): "", // never issued
		"unrelated":               "x",
	})
	if !got.Equal(sets.New("tok-a", "tok-b")) {
		t.Fatalf("ClaimSessionTokens = %v", got)
	}
	if ClaimSessionTokens(nil).Len() != 0 {
		t.Fatal("nil annotations must yield an empty set")
	}
}

func TestAllocationIDAndClaimSessions(t *testing.T) {
	res := func(req, dev string, cores string) resourceapi.DeviceRequestAllocationResult {
		r := resourceapi.DeviceRequestAllocationResult{Request: req, Driver: "d", Pool: "p", Device: dev}
		if cores != "" {
			r.ConsumedCapacity = map[resourceapi.QualifiedName]resource.Quantity{CapacityCores: resource.MustParse(cores)}
		}
		return r
	}
	claim := func(results ...resourceapi.DeviceRequestAllocationResult) *resourceapi.ResourceClaim {
		c := &resourceapi.ResourceClaim{}
		if results != nil {
			c.Status.Allocation = &resourceapi.AllocationResult{Devices: resourceapi.DeviceAllocationResult{Results: results}}
		}
		return c
	}
	a := claim(res("r1", "gpu-0", "30"), res("r2", "gpu-1", ""))
	same := claim(res("r2", "gpu-1", ""), res("r1", "gpu-0", "30")) // order must not matter
	other := claim(res("r1", "gpu-0", "40"), res("r2", "gpu-1", ""))
	if AllocationID(a) == "" || AllocationID(a) != AllocationID(same) || AllocationID(a) == AllocationID(other) {
		t.Fatalf("ids: a=%s same=%s other=%s", AllocationID(a), AllocationID(same), AllocationID(other))
	}
	if AllocationID(nil) != "" || AllocationID(claim()) != "" {
		t.Fatal("no allocation, no id")
	}

	a.Annotations = map[string]string{SessionAnnotationKey("x"): "tok-x", AllocationAnnotation: AllocationID(a)}
	if !ClaimSessions(a).Equal(sets.New("tok-x")) {
		t.Fatalf("matching allocation: %v", ClaimSessions(a))
	}
	other.Annotations = a.Annotations // same tokens, issued for a's allocation
	if ClaimSessions(other).Len() != 0 {
		t.Fatal("tokens of another allocation are not sessions of this one")
	}
	unalloc := claim()
	unalloc.Annotations = a.Annotations
	if ClaimSessions(unalloc).Len() != 0 || ClaimSessions(nil).Len() != 0 {
		t.Fatal("unallocated or nil claims have no sessions")
	}
}
