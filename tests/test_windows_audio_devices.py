import os
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))

import win_platform as wp


def _devs(default_id):
    lst = [{"id": i, "name": n, "isDefault": i == default_id}
           for i, n in (("{0.0.0.a}", "Speakers"), ("{0.0.0.b}", "Headset"))]
    lst.sort(key=lambda x: (0 if x["isDefault"] else 1, x["name"]))
    return lst


class TestAudioDeviceCache(unittest.TestCase):
    def setUp(self):
        self.c = wp.WinAudioController()
        self.c._pycaw_ok = True
        self.c._with_com = lambda fn: fn()

    def test_fresh_call_enumerates_and_fills_cache(self):
        with patch.object(self.c, "_enum_active", return_value=_devs("{0.0.0.a}")) as en:
            out = self.c.list_devices("output")
        en.assert_called_once_with("output")
        self.assertEqual(out[0]["id"], "{0.0.0.a}")
        self.assertEqual(self.c.cached_devices("output"), out)

    def test_max_age_uses_cache_without_com(self):
        with patch.object(self.c, "_enum_active", return_value=_devs("{0.0.0.a}")) as en:
            self.c.list_devices("output")
            self.c.list_devices("output", max_age=60)
        self.assertEqual(en.call_count, 1)

    def test_enumeration_error_falls_back_to_cache(self):
        with patch.object(self.c, "_enum_active", return_value=_devs("{0.0.0.a}")):
            first = self.c.list_devices("output")
        with patch.object(self.c, "_enum_active", side_effect=OSError("audiosrv busy")):
            self.assertEqual(self.c.list_devices("output"), first)
            self.assertEqual(self.c.list_devices("input"), [])

    def test_mark_default_moves_choice_to_top(self):
        with patch.object(self.c, "_enum_active", return_value=_devs("{0.0.0.a}")):
            self.c.list_devices("output")
        self.c.mark_default_cached("output", "{0.0.0.b}")
        cached = self.c.cached_devices("output")
        self.assertEqual(cached[0]["id"], "{0.0.0.b}")
        self.assertTrue(cached[0]["isDefault"])
        self.assertFalse(cached[1]["isDefault"])

    def test_callers_cannot_mutate_cache(self):
        with patch.object(self.c, "_enum_active", return_value=_devs("{0.0.0.a}")):
            out = self.c.list_devices("output")
        out[0]["name"] = "changed"
        self.assertNotEqual(self.c.cached_devices("output")[0]["name"], "changed")


if __name__ == "__main__":
    unittest.main()
