#!/usr/bin/env python3
# Copyright 2026 The vgpu-manager Authors.
# SPDX-License-Identifier: Apache-2.0
import argparse


def main():
    parser = argparse.ArgumentParser(description="Run a GPU checksum on one visible CUDA device")
    parser.add_argument("framework", choices=("torch", "cupy", "tensorflow", "mxnet"))
    args = parser.parse_args()
    if not __debug__:
        parser.error("GPU acceptance requires Python assertions to be enabled")
    count = 4096
    if args.framework == "torch":
        import torch

        print("torch", torch.__version__, flush=True)
        assert torch.cuda.is_available() and torch.cuda.device_count() == 1
        result = (torch.arange(count, dtype=torch.int32, device="cuda:0") * 2 + 1).sum()
        torch.cuda.synchronize()
        assert result.device.type == "cuda" and result.device.index == 0
        value = result.item()
    elif args.framework == "cupy":
        import cupy as cp

        print("cupy", cp.__version__, flush=True)
        assert cp.cuda.runtime.getDeviceCount() == 1
        result = (cp.arange(count, dtype=cp.int32) * 2 + 1).sum()
        cp.cuda.Device(0).synchronize()
        assert result.device.id == 0
        value = result.item()
    elif args.framework == "tensorflow":
        import tensorflow as tf

        print("tensorflow", tf.__version__, flush=True)
        gpus = tf.config.list_physical_devices("GPU")
        assert len(gpus) == 1
        tf.config.experimental.set_memory_growth(gpus[0], True)
        tf.config.set_soft_device_placement(False)
        with tf.device("/GPU:0"):
            result = tf.reduce_sum(tf.range(count, dtype=tf.int32) * 2 + 1)
        assert "GPU:0" in result.device
        value = int(result.numpy())
    else:
        import mxnet as mx

        print("mxnet", mx.__version__, flush=True)
        assert mx.context.num_gpus() == 1
        result = (mx.nd.arange(count, ctx=mx.gpu(0)) * 2 + 1).sum()
        assert result.context == mx.gpu(0)
        value = result.asscalar()

    assert value == count**2, value
    print(f"GPU checksum PASS: {int(value)}")


if __name__ == "__main__":
    main()
