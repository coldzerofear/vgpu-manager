/* Observe committed bytes for narrow CUDA arrays on the current driver. */
#include <cuda.h>
#include <stdio.h>
#include <string.h>

#include "test_utils.h"

static CUresult create_array(CUarray *array, const CUDA_ARRAY_DESCRIPTOR *desc, int use_3d) {
  if (!use_3d) return cuArrayCreate(array, desc);
  const CUDA_ARRAY3D_DESCRIPTOR desc3 = {
    .Width = desc->Width, .Height = desc->Height, .Format = desc->Format,
    .NumChannels = desc->NumChannels,
  };
  return cuArray3DCreate(array, &desc3);
}

static CUresult create_mipmap(CUmipmappedArray *array, const CUDA_ARRAY_DESCRIPTOR *desc) {
  const CUDA_ARRAY3D_DESCRIPTOR desc3 = {
    .Width = desc->Width, .Height = desc->Height, .Format = desc->Format,
    .NumChannels = desc->NumChannels,
  };
  return cuMipmappedArrayCreate(array, &desc3, 8);
}

static int check_quota(size_t committed, int use_3d, int mipmap) {
  CUDA_ARRAY_DESCRIPTOR desc = {
    .Width = 129, .Height = 16384, .Format = CU_AD_FORMAT_FLOAT, .NumChannels = 1,
  };
  size_t available = 0, total = 0;
  CHECK_DRV_API(cuMemGetInfo(&available, &total));
  const size_t leave = (size_t)11 << 20;
  if (available <= leave) return 1;
  CUdeviceptr filler;
  CHECK_DRV_API(cuMemAlloc(&filler, available - leave));
  CHECK_DRV_API(cuMemGetInfo(&available, &total));
  if (available < desc.Width * desc.Height * sizeof(float) || available >= committed) {
    printf("SKIP (quota %zu is outside the layout-to-residency boundary)\n", available);
    CHECK_DRV_API(cuMemFree(filler));
    return VGPU_TEST_RC_SKIP;
  }
  CUarray array = NULL;
  CUmipmappedArray chain = NULL;
  CUresult ret = mipmap ? create_mipmap(&chain, &desc) : create_array(&array, &desc, use_3d);
  size_t after = 0;
  CHECK_DRV_API(cuMemGetInfo(&after, &total));
  printf("quota test: room=%zu ret=%d room_after=%zu\n", available, ret, after);
  if (ret == CUDA_SUCCESS) {
    CHECK_DRV_API(mipmap ? cuMipmappedArrayDestroy(chain) : cuArrayDestroy(array));
  }
  CHECK_DRV_API(cuMemFree(filler));
  if (ret != CUDA_ERROR_OUT_OF_MEMORY || array != NULL || chain != NULL || after < available) return 1;
  CHECK_DRV_API(mipmap ? create_mipmap(&chain, &desc) : create_array(&array, &desc, use_3d));
  CHECK_DRV_API(mipmap ? cuMipmappedArrayDestroy(chain) : cuArrayDestroy(array));
  return 0;
}

int main(int argc, char **argv) {
  int quota = 0, use_3d = 0, mipmap = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "quota") == 0 && !quota) {
      quota = 1;
    } else if (strcmp(argv[i], "3d-api") == 0 && !use_3d) {
      use_3d = 1;
    } else if (strcmp(argv[i], "mipmap") == 0 && !mipmap) {
      mipmap = 1;
    } else {
      fprintf(stderr, "usage: %s [quota] [3d-api|mipmap]\n", argv[0]);
      return 1;
    }
  }
  if (use_3d && mipmap) {
    fprintf(stderr, "choose one array API\n");
    return 1;
  }
  if (quota) {
    VGPU_REQUIRE_PRELOAD();
  }
  CHECK_DRV_API(cuInit(0));
  CUdevice dev;
  CUcontext ctx;
  CHECK_DRV_API(cuDeviceGet(&dev, TEST_DEVICE_ID));
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));

  int max_height = 0;
  CHECK_DRV_API(cuDeviceGetAttribute(&max_height, CU_DEVICE_ATTRIBUTE_MAXIMUM_TEXTURE2D_HEIGHT, dev));
  const size_t widths[] = {1, 3, 16, 127, 128, 129};
  const size_t heights[] = {1024, 4096, 16384};
  size_t boundary_committed = 0;
  for (size_t i = 0; i < sizeof(heights) / sizeof(*heights); i++) {
    if (heights[i] > (size_t)max_height) continue;
    for (size_t j = 0; j < sizeof(widths) / sizeof(*widths); j++) {
      CUDA_ARRAY_DESCRIPTOR desc = {
        .Width = widths[j],
        .Height = heights[i],
        .Format = CU_AD_FORMAT_FLOAT,
        .NumChannels = 1,
      };
      size_t before = 0, after = 0, released = 0, total = 0;
      CUarray array;
      CUmipmappedArray chain;
      CHECK_DRV_API(cuMemGetInfo(&before, &total));
      CHECK_DRV_API(mipmap ? create_mipmap(&chain, &desc) : create_array(&array, &desc, use_3d));
      CHECK_DRV_API(cuMemGetInfo(&after, &total));
      CHECK_DRV_API(mipmap ? cuMipmappedArrayDestroy(chain) : cuArrayDestroy(array));
      CHECK_DRV_API(cuMemGetInfo(&released, &total));
      size_t committed = before >= after ? before - after : 0;
      if (desc.Width == 129 && desc.Height == 16384) boundary_committed = committed;
      printf("%zux%zu payload=%zu observed=%zu free_before=%zu free_after_destroy=%zu\n",
             desc.Width, desc.Height, desc.Width * desc.Height * sizeof(float),
             committed, before, released);
    }
  }
  int result = quota ? check_quota(boundary_committed, use_3d, mipmap) : 0;
  CHECK_DRV_API(cuCtxDestroy(ctx));
  return result;
}
