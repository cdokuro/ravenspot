import os
import sys
import unittest
from threading import Event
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


    def test_rapid_choices_serialize_and_only_latest_is_reported(self):
        entered, release, done = Event(), Event(), Event()
        calls, updates = [], []
        def switch(kind, device):
            calls.append(device)
            if len(calls) == 1:
                entered.set()
                release.wait(2)
            return True

        def notify(kind, ok):
            updates.append((kind, ok))
            done.set()

        a, b = "{0.0.0.a}", "{0.0.0.b}"
        with patch.object(self.c, "_enum_active", side_effect=lambda k: _devs(calls[-1] if calls else a)), \
                patch.object(self.c, "set_default_device", side_effect=switch):
            self.c.list_devices()
            self.c.queue_devices("output", notify, b)
            self.assertTrue(entered.wait(2))
            self.c.queue_devices("output", notify, a)
            self.c.queue_devices("output", notify)
            self.assertEqual(self.c.cached_devices()[0]["id"], a)
            release.set()
            self.assertTrue(done.wait(2))
            self.assertEqual(calls, [b, a])
            self.assertEqual(updates, [("output", True)])
            self.assertEqual(self.c.cached_devices()[0]["id"], a)

    def test_failed_switch_restores_confirmed_default(self):
        done = Event()
        updates = []
        a, b = "{0.0.0.a}", "{0.0.0.b}"
        with patch.object(self.c, "_enum_active", side_effect=[_devs(a), OSError()]), \
                patch.object(self.c, "set_default_device", return_value=False):
            self.c.list_devices("input")
            self.c.queue_devices("input", lambda k, ok: (updates.append(ok), done.set()), b)
            self.assertTrue(done.wait(2))
            self.assertEqual(updates, [False])
            self.assertEqual(self.c.cached_devices("input")[0]["id"], a)

    def test_background_scan_never_holds_snapshot_lock(self):
        entered, release, done = Event(), Event(), Event()
        def scan(kind):
            entered.set()
            release.wait(2)
            return _devs("{0.0.0.a}")
        with patch.object(self.c, "_enum_active", side_effect=scan):
            self.c.queue_devices("input", lambda k, ok: done.set())
            self.assertTrue(entered.wait(2))
            self.assertEqual(self.c.cached_devices("input"), [])
            release.set()
            self.assertTrue(done.wait(2))
            self.assertEqual(len(self.c.cached_devices("input")), 2)


if __name__ == "__main__":
    unittest.main()
