#!/usr/bin/env python3
# Writes fixtures/exr_piz_openexr.exr with OpenEXR's own PIZ encoder (pip install OpenEXR==3.5.5 numpy) for
# assets.textures.hdr_exr; its pixels follow piz_reference in test_textures.cpp. Run: python3 exr_piz_openexr_fixture.py
import os

import numpy as np
import OpenEXR

W, H = 260, 34


def perm(k):
    return (k * 40503) & 0xFFFF


def main():
    n = W * H
    r = np.zeros((H, W), dtype=np.uint32)
    a = np.zeros((H, W), dtype=np.uint32)
    g = np.zeros((H, W), dtype=np.float16)
    b = np.zeros((H, W), dtype=np.float16)
    for y in range(H):
        for x in range(W):
            i = y * W + x
            r[y, x] = 0x3F800000 | (((i * 7) & 0x7F) << 16) | perm(i)
            a[y, x] = 0x40000000 | (((i * 5) & 0x7F) << 16) | perm(i + n)
            g[y, x] = x / 16.0
            b[y, x] = y * 0.25 - 3.0
    channels = {"R": r.view(np.float32), "G": g, "B": b, "A": a.view(np.float32)}
    header = {"compression": OpenEXR.PIZ_COMPRESSION, "type": OpenEXR.scanlineimage}
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "exr_piz_openexr.exr")
    with OpenEXR.File(header, channels) as f:
        f.write(path)
    print(path, os.path.getsize(path))


if __name__ == "__main__":
    main()
