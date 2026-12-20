"""Load the bundled icons with the same Qt decoder used by RavenSpot."""
import os
from pathlib import Path
import unittest

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
from PySide6.QtGui import QIcon
from PySide6.QtWidgets import QApplication, QSystemTrayIcon


class IconTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.app = QApplication.instance() or QApplication([])
        cls.assets = Path(__file__).resolve().parents[1] / "assets"

    def test_desktop(self):
        icon = QIcon(str(self.assets / "ravenspot.png"))
        self.app.setWindowIcon(icon)
        self.assertFalse(self.app.windowIcon().pixmap(512).isNull())

    def test_windows_tray(self):
        icon = QIcon(str(self.assets / "ravenspot.ico"))
        tray = QSystemTrayIcon(icon)
        sizes = {s.width() for s in tray.icon().availableSizes()}
        for n in (16, 20, 24, 32, 40, 48, 64, 96, 128, 256):
            with self.subTest(size=n):
                self.assertIn(n, sizes)
                image = tray.icon().pixmap(n).toImage()
                self.assertEqual(image.width(), n)
                self.assertLess(image.pixelColor(0, 0).alpha(), 32)
                self.assertGreater(image.pixelColor(n // 2, n // 2).alpha(), 200)


if __name__ == "__main__":
    unittest.main()
