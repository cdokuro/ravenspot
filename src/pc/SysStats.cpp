#include "SysStats.hpp"

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <algorithm>

namespace ravenspot::pc {

MemUsage readMemUsage(const QString &path) {
    MemUsage m;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return m;
    // /proc dosyaları boyutu 0 bildirir: atEnd() baştan true döner, bu yüzden
    // satır satır atEnd döngüsü yerine tümünü okuyup böl.
    unsigned long long total = 0, avail = 0;
    const QList<QByteArray> lines = f.readAll().split('\n');
    for (const QByteArray &line : lines) {
        if (line.startsWith("MemTotal:")) total = line.simplified().split(' ').value(1).toULongLong();
        else if (line.startsWith("MemAvailable:")) avail = line.simplified().split(' ').value(1).toULongLong();
    }
    if (total == 0) return m;
    m.totalKb = total;
    m.usedKb = total > avail ? total - avail : 0;
    m.percent = static_cast<int>(m.usedKb * 100 / total);
    return m;
}

int readGpuBusyPercent(const QString &drmRoot) {
    // Kart numarası sabit değil (card0 olmayabilir); cardN girdilerini sırayla dene,
    // "card1-DP-1" gibi bağlayıcı girdilerini atla.
    static const QRegularExpression cardRe(QStringLiteral("^card\\d+$"));
    const QStringList cards = QDir(drmRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &c : cards) {
        if (!cardRe.match(c).hasMatch()) continue;
        QFile f(drmRoot + QLatin1Char('/') + c + QStringLiteral("/device/gpu_busy_percent"));
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
        bool ok = false;
        const int v = f.readAll().trimmed().toInt(&ok);
        if (ok) return std::clamp(v, 0, 100);
    }
    return -1;
}

} // namespace ravenspot::pc
