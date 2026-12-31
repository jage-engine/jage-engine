from __future__ import annotations

import unittest
from typing import Any

import numpy as np

import jage
from jage.types import ContentHash, DeterminismBody, DeterminismLink


def generated_classes() -> list[Any]:
    return [getattr(jage.types, n) for n in dir(jage.types) if not n.startswith("_") and hasattr(getattr(jage.types, n), "schema_hash")]


class Types(unittest.TestCase):
    def test_every_registry_type_round_trips_through_its_class(self) -> None:
        classes = generated_classes()
        self.assertGreater(len(classes), 20)
        for cls in classes:
            self.assertEqual(cls.__name__, cls.schema_name)
            value = cls()
            self.assertEqual(cls.from_dict(value.to_dict()), value)

    def test_a_u64_above_int64_max_is_unsigned_in_to_dict_and_both_forms_read_back(self) -> None:
        value = ContentHash(high=2**64 - 1, low=2**63)
        self.assertEqual(value.to_dict(), {"high": 2**64 - 1, "low": 2**63})
        self.assertEqual(ContentHash.from_dict({"high": 2**64 - 1, "low": 2**63}), value)
        self.assertEqual(ContentHash.from_dict({"high": -1, "low": -(2**63)}), value)

    def test_dtype_matches_the_registry_layout(self) -> None:
        body = DeterminismBody.dtype
        assert body.fields is not None
        self.assertEqual((body.itemsize, body.fields["position"][1], body.fields["velocity"][1]), (24, 0, 12))
        link = DeterminismLink.dtype
        assert link.fields is not None
        self.assertEqual(link.itemsize, 16)
        self.assertEqual(link.fields["target"][0], np.dtype("<u8"))


if __name__ == "__main__":
    unittest.main()
