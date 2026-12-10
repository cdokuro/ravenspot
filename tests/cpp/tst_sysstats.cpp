#include <QtTest>
#include <QTemporaryDir>
#include "pc/SysStats.hpp"

using namespace ravenspot::pc;

// RAM: /proc dosyaları boyutu 0 bildirir; okuma atEnd()'e güvenmemeli.
// GPU: ekran kartı card0 olmak zorunda değil (bu sistemde card1).
class TestSysStats : public QObject {
    Q_OBJECT
private slots:
    void readsRealProcMeminfo() {
        const MemUsage m = readMemUsage(QStringLiteral("/proc/meminfo"));
        QVERIFY(m.totalKb > 0);
        QVERIFY(m.usedKb > 0);
        QVERIFY(m.percent > 0 && m.percent <= 100);
    }
    void computesFromFile() {
        QTemporaryDir dir;
        QFile f(dir.filePath("meminfo"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("MemTotal:       1000 kB\nMemFree:  100 kB\nMemAvailable:    250 kB\n");
        f.close();
        const MemUsage m = readMemUsage(f.fileName());
        QCOMPARE(m.totalKb, 1000ull);
        QCOMPARE(m.usedKb, 750ull);
        QCOMPARE(m.percent, 75);
    }
    void missingMeminfoIsZero() {
        QCOMPARE(readMemUsage(QStringLiteral("/nonexistent/meminfo")).percent, 0);
    }
    void gpuBusyFindsNonZeroCard() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("card1/device"));
        QVERIFY(QDir(dir.path()).mkpath("card1-DP-1"));   // bağlayıcı girdileri atlanır
        QFile f(dir.filePath("card1/device/gpu_busy_percent"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("42\n");
        f.close();
        QCOMPARE(readGpuBusyPercent(dir.path()), 42);
    }
    void gpuBusyMissingIsMinusOne() {
        QTemporaryDir dir;
        QCOMPARE(readGpuBusyPercent(dir.path()), -1);
    }
};

QObject *makeTestSysStats() { return new TestSysStats; }
#include "tst_sysstats.moc"
