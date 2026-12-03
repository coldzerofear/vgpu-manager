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
	"errors"
	"fmt"
	"io/fs"
	"maps"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"

	"github.com/Masterminds/semver"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"k8s.io/klog/v2"
)

// TODO: remove legacyBundleEtagFile, legacyBundleDirWarned, isLegacyBundleDir
// and its use in versionDirs (which both selectArtifact and
// RefreshLdPreloadFiles filter through), plus the "skipped legacy bundle
// dirs" part of selectArtifact's error, once no node carries a
// bundle-installed version dir any more. They exist only for upgrades from
// lupine <= v2.1, where the server shipped a client bundle that the plugin
// unpacked into a version dir named
// after the server's full CUDA version (e.g. 13.3.73) and marked with this
// file. Such a dir outranks the init-seeded one (e.g. 13.3.1) and would mount
// an old, protocol-incompatible client.
const legacyBundleEtagFile = ".etag"

// artifactContainerDir is where the selected version dir is mounted in the
// container.
var artifactContainerDir = filepath.Join(util.ManagerRootPath, util.Driver)

// legacyBundleDirWarned records the legacy dirs already warned about, so a
// leftover dir logs once per process instead of on every prepare.
var legacyBundleDirWarned sync.Map

// artifactSelection is the outcome of picking a client artifact version for a
// claim: which host directory to bind-mount and which container path to put
// on the dynamic linker search path.
type artifactSelection struct {
	// Version directory name as found on disk (e.g. "12.9" or "12.9.1").
	Name string
	// HostDir is <hostArtifactsDir>/<Name>, the CDI mount source.
	HostDir string
	// ContainerDir is the fixed in-container mount target: the selected
	// version is always presented at <manager-root>/driver, mirroring where
	// the local path mounts libvgpu-control.so. The shims sit flat in it
	// (libcuda.so.1 / libnvidia-ml.so.1) and are made loadable through the
	// generated ld.so.preload file (see ensureLdPreloadFile).
	ContainerDir string
	// NvidiaSMIHost is the host path of the nvidia-smi binary shipped next
	// to the shims in newer artifact images, or "" when this artifact
	// version does not carry one.
	NvidiaSMIHost string
}

// selectArtifact picks the highest artifact version that is <= serverCeiling
// (design §4.3: client must not be newer than the server). Directory entries
// that do not parse as versions are ignored (so the control library files
// living in the same driver dir are harmless), and so are version dirs left
// by the removed bundle download (see legacyBundleEtagFile). A miss is an
// error: the init containers have finished before the plugin starts, so the
// set of version dirs only changes when the DaemonSet's init containers do.
//
// artifactsDir is the directory as visible to this process (for listing);
// hostArtifactsDir is the same directory as visible to the runtime (for the
// CDI mount source).
func selectArtifact(artifactsDir, hostArtifactsDir string, serverCeiling *semver.Version) (*artifactSelection, error) {
	entries, err := os.ReadDir(artifactsDir)
	if err != nil {
		return nil, fmt.Errorf("failed to read client artifacts dir %q: %w", artifactsDir, err)
	}

	var bestName string
	var bestVer *semver.Version
	dirs, legacyDirs := versionDirs(entries, artifactsDir, hostArtifactsDir)
	for _, d := range dirs {
		if d.version.Compare(serverCeiling) > 0 {
			continue
		}
		if bestVer == nil || d.version.Compare(bestVer) > 0 {
			bestVer = d.version
			bestName = d.name
		}
	}
	if bestVer == nil {
		skipped := ""
		if len(legacyDirs) > 0 {
			skipped = fmt.Sprintf("; skipped legacy bundle dirs: %v", legacyDirs)
		}
		return nil, fmt.Errorf("no client artifact version <= server CUDA %s found under %q (present: %s%s)",
			serverCeiling, artifactsDir, dirNames(entries), skipped)
	}

	selection := &artifactSelection{
		Name:         bestName,
		HostDir:      filepath.Join(hostArtifactsDir, bestName),
		ContainerDir: artifactContainerDir,
	}
	// Newer artifact images ship nvidia-smi next to the shims. Optional:
	// older artifacts simply do not have it and nothing extra is mounted.
	if st, err := os.Stat(filepath.Join(artifactsDir, bestName, "nvidia-smi")); err == nil && st.Mode().IsRegular() {
		selection.NvidiaSMIHost = filepath.Join(hostArtifactsDir, bestName, "nvidia-smi")
	}
	//if selection.NvidiaSMIHost == "" {
	//	selection.NvidiaSMIHost, _ = nvidia.RootPath("/").GetNvidiaSMIPath()
	//}
	return selection, nil
}

// versionDir is a client artifact dir that may be selected.
type versionDir struct {
	name    string
	version *semver.Version
}

// versionDirs filters the entries of artifactsDir down to the dirs artifact
// selection considers: directories whose name parses as a version, minus the
// ones left by the removed bundle download (returned separately by name).
func versionDirs(entries []os.DirEntry, artifactsDir, hostArtifactsDir string) (dirs []versionDir, legacy []string) {
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		v, err := semver.NewVersion(e.Name())
		if err != nil {
			continue
		}
		if isLegacyBundleDir(filepath.Join(artifactsDir, e.Name()), filepath.Join(hostArtifactsDir, e.Name())) {
			legacy = append(legacy, e.Name())
			continue
		}
		dirs = append(dirs, versionDir{name: e.Name(), version: v})
	}
	return dirs, legacy
}

// isLegacyBundleDir reports whether dir was installed by the removed client
// bundle download, warning the first time a given dir is seen. dir is the
// path as seen by this process, hostDir the same dir on the node.
//
// Only a definite "no .etag" (fs.ErrNotExist) clears a dir. Any other stat
// error leaves its origin unknown, and the dir is skipped like a legacy one:
// better to select nothing than to mount a client of unknown origin.
// TODO: remove together with legacyBundleEtagFile.
func isLegacyBundleDir(dir, hostDir string) bool {
	_, err := os.Lstat(filepath.Join(dir, legacyBundleEtagFile))
	if errors.Is(err, fs.ErrNotExist) {
		return false
	}
	if _, warned := legacyBundleDirWarned.LoadOrStore(dir, struct{}{}); !warned {
		if err != nil {
			klog.Warningf("Skipping client artifact dir %s (node path %s): cannot stat %s: %v; skipping to be safe, "+
				"since it may have been installed by the removed lupine <= v2.1 client bundle download, "+
				"see docs/lupine_env_reference.md section 6.2", dir, hostDir, legacyBundleEtagFile, err)
		} else {
			klog.Warningf("Skipping client artifact dir %s (node path %s): it was installed by the removed "+
				"lupine <= v2.1 client bundle download and must be deleted by hand, "+
				"see docs/lupine_env_reference.md section 6.2", dir, hostDir)
		}
	}
	return true
}

func dirNames(entries []os.DirEntry) string {
	names := ""
	for _, e := range entries {
		if names != "" {
			names += ","
		}
		names += e.Name()
	}
	if names == "" {
		return "<empty>"
	}
	return names
}

// The driver shims a client artifact ships.
const (
	shimLibCudaPrefix       = "libcuda.so*"
	shimLibNvmlPrefix       = "libnvidia-ml.so*"
	shimLibCudartPrefix     = "libcudart.so*"
	shimLibCublasPrefix     = "libcublas.so*"
	shimLibCublasLtPrefix   = "libcublasLt.so*"
	shimLibCufftPrefix      = "libcufft.so*"
	shimLibCudnnPrefix      = "libcudnn.so*"
	shimLibCurandPrefix     = "libcurand.so*"
	shimLibCusparsePrefix   = "libcusparse.so*"
	shimLibCusparseLtPrefix = "libcusparseLt.so*"
	shimLibCusolverPrefix   = "libcusolver.so*"
	shimLibCusolverMgPrefix = "libcusolverMg.so*"
	shimLibNvrtcPrefix      = "libnvrtc.so*"
	shimLibNvJitLinkPrefix  = "libnvJitLink.so*"
	shimLibNvjpegPrefix     = "libnvjpeg.so*"
	shimLibNcclPrefix       = "libnccl.so*"
	shimLibNppcPrefix       = "libnppc.so*"
	shimLibNppialPrefix     = "libnppial.so*"
	shimLibNppiccPrefix     = "libnppicc.so*"
	shimLibNppideiPrefix    = "libnppidei.so*"
	shimLibNppifPrefix      = "libnppif.so*"
	shimLibNppigPrefix      = "libnppig.so*"
	shimLibNppimPrefix      = "libnppim.so*"
	shimLibNppistPrefix     = "libnppist.so*"
	shimLibNppisuPrefix     = "libnppisu.so*"
	shimLibNppitcPrefix     = "libnppitc.so*"
	shimLibNppsPrefix       = "libnpps.so*"
	shimLibCufilePrefix     = "libcufile.so*"
	shimLibCuptiPrefix      = "libcupti.so*"
	shimLibNvshmemPrefix    = "libnvshmem_host.so*"
)

var shimLibRequired = map[string]bool{
	shimLibCudaPrefix:       true,
	shimLibNvmlPrefix:       true,
	shimLibCudartPrefix:     false,
	shimLibCublasPrefix:     false,
	shimLibCublasLtPrefix:   false,
	shimLibCufftPrefix:      false,
	shimLibCudnnPrefix:      false,
	shimLibCusparsePrefix:   false,
	shimLibCurandPrefix:     false,
	shimLibCusparseLtPrefix: false,
	shimLibCusolverPrefix:   false,
	shimLibCusolverMgPrefix: false,
	shimLibNvrtcPrefix:      false,
	shimLibNvJitLinkPrefix:  false,
	shimLibNvjpegPrefix:     false,
	shimLibNcclPrefix:       false,
	shimLibNppcPrefix:       false,
	shimLibNppialPrefix:     false,
	shimLibNppiccPrefix:     false,
	shimLibNppideiPrefix:    false,
	shimLibNppifPrefix:      false,
	shimLibNppigPrefix:      false,
	shimLibNppimPrefix:      false,
	shimLibNppistPrefix:     false,
	shimLibNppisuPrefix:     false,
	shimLibNppitcPrefix:     false,
	shimLibNppsPrefix:       false,
	shimLibCufilePrefix:     false,
	shimLibCuptiPrefix:      false,
	shimLibNvshmemPrefix:    false,
}

// ErrMissingRequiredShim marks an artifact that lacks a required shim: a
// fixed property of that artifact, unlike a failure to read or write it.
var ErrMissingRequiredShim = errors.New("client artifact lacks a required shim")

// missingShimError keeps the message prepare has always reported and
// matches ErrMissingRequiredShim under errors.Is.
type missingShimError struct {
	artifact, shim string
}

func (e *missingShimError) Error() string {
	return fmt.Sprintf("client artifact %s has no %s", e.artifact, e.shim)
}

func (e *missingShimError) Is(target error) bool { return target == ErrMissingRequiredShim }

// ensureLdPreloadFile writes <artifactsDir>/<ver>/RemoteLdPreload listing the
// artifact's shims by their in-container paths, one per line, and returns the
// host path of that file for the CDI mount. Idempotent; the content is
// refreshed (write + rename, so concurrent readers never see a torn file)
// when the shim set changes on an artifact update.
func ensureLdPreloadFile(artifactsDir string, sel *artifactSelection) (string, error) {
	var lines []string
	// Fixed order: the file is compared byte-for-byte on the next prepare,
	// so map iteration order must not make an unchanged shim set look new.
	for _, libPrefix := range slices.Sorted(maps.Keys(shimLibRequired)) {
		pattern := filepath.Join(artifactsDir, sel.Name, libPrefix)
		if matches, err := filepath.Glob(pattern); err != nil {
			return "", fmt.Errorf("glob %s: %w", pattern, err)
		} else if len(matches) > 0 {
			slices.Sort(matches)
			for _, match := range matches {
				lines = append(lines, filepath.Join(sel.ContainerDir, filepath.Base(match)))
			}
		} else if shimLibRequired[libPrefix] {
			// Without the client shim the artifact is unusable; fail. This
			// is a fixed property of the artifact: the init container
			// renames a dir into place only once it is complete.
			return "", &missingShimError{artifact: sel.Name, shim: libPrefix}
		}
	}
	content := strings.Join(lines, "\n") + "\n"

	path := filepath.Join(artifactsDir, sel.Name, RemoteLdPreload)
	if existing, err := os.ReadFile(path); err == nil && string(existing) == content {
		return filepath.Join(sel.HostDir, RemoteLdPreload), nil
	}
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, []byte(content), 0o644); err != nil {
		return "", fmt.Errorf("write %s: %w", tmp, err)
	}
	if err := os.Rename(tmp, path); err != nil {
		return "", fmt.Errorf("rename %s: %w", tmp, err)
	}
	return filepath.Join(sel.HostDir, RemoteLdPreload), nil
}

// RefreshLdPreloadFiles rewrites the preload list of every selectable
// version dir under artifactsDir (same filter as selectArtifact), keeping the
// files whose content is already right. Call it once at startup, before the
// plugin serves any prepare or Allocate.
//
// Why: when a client-shim init container replaces a version dir (new client
// release), the new dir has no RemoteLdPreload. Yet the CDI specs of claims
// prepared earlier, and the Allocate responses the kubelet caches, still
// bind-mount that file by path, so a restarting container of such a pod
// would fail with CreateContainerError until its pod is recreated. The init
// containers run before this plugin starts, so regenerating here covers
// every replacement.
//
// A dir missing a required shim (ErrMissingRequiredShim) only warns: that is
// a fixed property of the artifact, and prepare reports it when the dir is
// actually selected. Anything else is an environment fault and is returned
// so the component fails to start and the kubelet retries it with backoff:
// artifactsDir that cannot be read -- including one that does not exist,
// since the init containers always create it first -- or a preload list
// that cannot be written or renamed into place.
func RefreshLdPreloadFiles(artifactsDir, hostArtifactsDir string) error {
	entries, err := os.ReadDir(artifactsDir)
	if err != nil {
		return fmt.Errorf("refresh client artifact preload lists: read %q: %w", artifactsDir, err)
	}
	dirs, _ := versionDirs(entries, artifactsDir, hostArtifactsDir)
	refreshed := 0
	for _, d := range dirs {
		sel := &artifactSelection{
			Name:         d.name,
			HostDir:      filepath.Join(hostArtifactsDir, d.name),
			ContainerDir: artifactContainerDir,
		}
		if _, err := ensureLdPreloadFile(artifactsDir, sel); err != nil {
			if !errors.Is(err, ErrMissingRequiredShim) {
				return fmt.Errorf("refresh the preload list of client artifact %s: %w", filepath.Join(artifactsDir, d.name), err)
			}
			klog.Warningf("Cannot refresh the preload list of client artifact %s: %v", filepath.Join(artifactsDir, d.name), err)
			continue
		}
		refreshed++
	}
	klog.V(2).Infof("Refreshed preload lists of %d/%d client artifact dir(s) under %s", refreshed, len(dirs), artifactsDir)
	return nil
}

// ClientArtifact is a client shim directory staged for one server, ready to be
// bind-mounted into a container.
type ClientArtifact struct {
	// Name is the version directory as found on disk.
	Name string
	// HostDir and ContainerDir are the mount source and target of the shims.
	HostDir      string
	ContainerDir string
	// LdPreloadHost is the host path of the preload list that makes them load.
	LdPreloadHost string
	// NvidiaSMIHost is the nvidia-smi shipped with the shims, "" when absent.
	NvidiaSMIHost string
}

// StageClientArtifact picks the newest client shim that is not newer than the
// server (a client must never be ahead of it) and writes its preload list.
// The artifacts must already be on the node -- the init container seeds them
// and nothing fetches a missing one -- so this only selects and prepares. A
// miss is an error: DRA NodePrepare is retried by the kubelet, a classic
// Allocate fails the pod's admission.
func StageClientArtifact(artifactsDir, hostArtifactsDir string, serverCUDAVersion *semver.Version) (*ClientArtifact, error) {
	selection, err := selectArtifact(artifactsDir, hostArtifactsDir, serverCUDAVersion)
	if err != nil {
		return nil, err
	}
	ldPreloadHost, err := ensureLdPreloadFile(artifactsDir, selection)
	if err != nil {
		return nil, err
	}
	return &ClientArtifact{
		Name:          selection.Name,
		HostDir:       selection.HostDir,
		ContainerDir:  selection.ContainerDir,
		LdPreloadHost: ldPreloadHost,
		NvidiaSMIHost: selection.NvidiaSMIHost,
	}, nil
}
