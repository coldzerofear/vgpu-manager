/*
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

package lister

import (
	"path/filepath"
	"strings"
	"testing"

	"github.com/coldzerofear/vgpu-manager/pkg/util/vulkanlayer"
)

// The Vulkan layer manifest lives under the manager dir next to the per-container
// directories. The garbage collector must leave it alone by name, as it does the
// other shared directories, rather than only because the name happens not to
// parse as a container key.
func TestExcludedFoldersKeepVulkanManifestDir(t *testing.T) {
	top := strings.Split(filepath.ToSlash(vulkanlayer.ManifestDir), "/")[0]
	if !excludedFolders[top] {
		t.Fatalf("excludedFolders does not list %q, the top directory of the Vulkan layer manifest", top)
	}
}
