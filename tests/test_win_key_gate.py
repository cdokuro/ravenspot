import os
import sys
import unittest

os.environ["RAVENSPOT_TESTING"] = "1"

from PySide6.QtGui import QGuiApplication
app = QGuiApplication.instance() or QGuiApplication(sys.argv)

from bridge import WinKeyGate

LWIN, RWIN, E, SHIFT, S, RIGHT, CTRL = 0x5B, 0x5C, 0x45, 0xA0, 0x53, 0x27, 0xA2
G = WinKeyGate


class TestWinKeyGate(unittest.TestCase):
    def test_solo_tap_is_fully_swallowed(self):
        g = WinKeyGate()
        self.assertEqual(g.on_key(LWIN, True, False), G.SWALLOW)
        self.assertEqual(g.on_key(LWIN, True, False), G.SWALLOW)  # auto-repeat
        self.assertEqual(g.on_key(LWIN, False, False), G.SOLO_TAP)
        self.assertEqual(g.held_vk, 0)

    def test_chord_replays_once_then_passes(self):
        g = WinKeyGate()
        g.on_key(LWIN, True, False)
        self.assertEqual(g.on_key(E, True, False), G.CHORD)
        self.assertEqual(g.on_key(E, False, False), G.PASS)
        self.assertEqual(g.on_key(LWIN, True, False), G.PASS)  # repeat after replay
        self.assertEqual(g.on_key(LWIN, False, False), G.PASS)
        self.assertEqual(g.held_vk, 0)

    def test_three_key_chord(self):
        g = WinKeyGate()
        g.on_key(LWIN, True, False)
        self.assertEqual(g.on_key(SHIFT, True, False), G.CHORD)
        self.assertEqual(g.on_key(S, True, False), G.PASS)
        self.assertEqual(g.on_key(LWIN, False, False), G.PASS)

    def test_modifier_pressed_before_win(self):
        g = WinKeyGate()
        self.assertEqual(g.on_key(CTRL, True, False), G.PASS)
        g.on_key(LWIN, True, False)
        self.assertEqual(g.on_key(RIGHT, True, False), G.CHORD)
        self.assertEqual(g.on_key(LWIN, False, False), G.PASS)

    def test_key_up_of_earlier_key_is_not_a_chord(self):
        g = WinKeyGate()
        g.on_key(LWIN, True, False)
        self.assertEqual(g.on_key(E, False, False), G.PASS)
        self.assertEqual(g.on_key(LWIN, False, False), G.SOLO_TAP)

    def test_injected_events_pass_and_do_not_change_state(self):
        g = WinKeyGate()
        self.assertEqual(g.on_key(LWIN, True, True), G.PASS)
        self.assertEqual(g.held_vk, 0)
        g.on_key(LWIN, True, False)
        self.assertEqual(g.on_key(E, True, True), G.PASS)
        self.assertEqual(g.on_key(LWIN, False, False), G.SOLO_TAP)

    def test_right_win(self):
        g = WinKeyGate()
        self.assertEqual(g.on_key(RWIN, True, False), G.SWALLOW)
        self.assertEqual(g.on_key(LWIN, False, False), G.PASS)
        self.assertEqual(g.on_key(RWIN, False, False), G.SOLO_TAP)


if __name__ == "__main__":
    unittest.main()
