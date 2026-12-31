from __future__ import annotations

import importlib.util
import os
import unittest
from typing import Any

import jage
from jage.types import DeterminismBody

HAVE_TORCH = importlib.util.find_spec("torch") is not None
REQUIRE_TORCH = os.environ.get("JAGE_REQUIRE_TORCH") == "1"


@unittest.skipUnless(HAVE_TORCH or REQUIRE_TORCH, "PyTorch is not installed")
class Torch(unittest.TestCase):
    def test_only_copies_leave_through_dlpack(self) -> None:
        from torch.utils.dlpack import from_dlpack

        w = jage.World()
        w.create([DeterminismBody], count=100)
        written = w.view(DeterminismBody, write=DeterminismBody).field(DeterminismBody, "position")
        with self.assertRaises(BufferError):
            from_dlpack(written)
        read = w.view(DeterminismBody).field(DeterminismBody, "position")
        with self.assertRaises(BufferError):
            from_dlpack(read)
        exporter: Any = read
        t = from_dlpack(exporter.__dlpack__(copy=True))
        self.assertEqual(tuple(t.shape), read.shape)
        self.assertNotEqual(t.data_ptr(), int(read.__array_interface__["data"][0]))


if __name__ == "__main__":
    unittest.main()
