#pragma once

#include <QString>

namespace ravenspot::pc {

struct MemUsage {
    unsigned long long totalKb{0};
    unsigned long long usedKb{0};
    int percent{0};
};

// /proc/meminfo biçimindeki dosyadan kullanılan bellek (MemTotal - MemAvailable).
[[nodiscard]] MemUsage readMemUsage(const QString &meminfoPath);

// drmRoot altındaki cardN/device/gpu_busy_percent'ten ilk okunabilen değer; yoksa -1.
[[nodiscard]] int readGpuBusyPercent(const QString &drmRoot = QStringLiteral("/sys/class/drm"));

} // namespace ravenspot::pc
