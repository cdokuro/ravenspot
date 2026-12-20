"""Compile the RavenSpot vector mark to a desktop PNG and multi-resolution Windows icon."""
from pathlib import Path
from struct import pack
from PySide6.QtCore import QBuffer, QIODevice, Qt
from PySide6.QtGui import QImage, QPainter
from PySide6.QtSvg import QSvgRenderer

assets = Path(__file__).resolve().parents[1] / 'assets'
source = QSvgRenderer(str(assets / 'ravenspot.svg'))
if not source.isValid():
    raise ValueError('Invalid RavenSpot SVG')


def raster(size):
    image = QImage(size, size, QImage.Format_ARGB32_Premultiplied)
    image.fill(Qt.transparent)
    painter = QPainter(image)
    source.render(painter)
    painter.end()
    buffer = QBuffer()
    buffer.open(QIODevice.WriteOnly)
    if not image.save(buffer, 'PNG'):
        raise RuntimeError('PNG encoding failed')
    return bytes(buffer.data())


sizes = (16, 20, 24, 32, 40, 48, 64, 96, 128, 256)
header = bytearray(pack('<HHH', 0, 1, len(sizes)))
data = bytearray()
for size in sizes:
    png = raster(size)
    offset = 6 + 16 * len(sizes) + len(data)
    header.extend(pack('<BBBBHHII', size % 256, size % 256, 0, 0, 1, 32, len(png), offset))
    data.extend(png)
(assets / 'ravenspot.ico').write_bytes(header + data)
(assets / 'ravenspot.png').write_bytes(raster(512))
