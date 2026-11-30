#include "ShellBridge.hpp"
#include "ThemeManager.hpp"
#include "../audio/AudioEngine.hpp"
#include "../core/LayerShellWindow.hpp"
#include "../search/AppIndexer.hpp"
#include "../run/CommandAnalyzer.hpp"
#include "../run/CommandRunner.hpp"
#include "../run/CommandHistory.hpp"
#include "pc/ClipboardHistory.hpp"
#include "pc/ProcessList.hpp"
#include "pc/RecentFiles.hpp"

#include <QGuiApplication>
#include <QMimeData>
#include <QClipboard>
#include <QProcess>
#include <QDesktopServices>
#include <QUrl>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QStandardPaths>
#include <QDBusMessage>
#include <QDBusConnection>
#include <QDBusReply>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QRegularExpression>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QDebug>
#include <sys/statvfs.h>
#include <unistd.h>
#include <malloc.h>
#include <algorithm>
#include "pc/AudioDevices.hpp"
#include "pc/ColorPick.hpp"
#include <QDBusArgument>
#include <QRandomGenerator>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>

namespace ravenspot {

ShellBridge::ShellBridge(bool startHidden, QObject *parent)
    : QObject(parent)
    , m_startHidden(startHidden)
{
    m_telemetryTimer.setInterval(1000);
    connect(&m_telemetryTimer, &QTimer::timeout, this, &ShellBridge::updateTelemetry);

    m_commandRunner = new CommandRunner(this);
    m_commandHistory = new CommandHistory(CommandHistory::defaultPath(), this);
    // Pano geçmişi: orkun-clipboard-daemon olaylarına abone (yalnızca bellek; daemon yoksa sessizce bekler)
    m_clipHistory = new ClipboardHistory(this);
    m_clipHistory->connectTo(ClipboardHistory::defaultSocketPath());
    connect(m_commandRunner, &CommandRunner::finished, this, [this](int code, bool crashed) {
        // Menü kapalıyken biten satır içi komutu bildir (argv; kabuk yok).
        if (m_layerShellWindow && m_layerShellWindow->isVisible()) return;
        const QString title = crashed ? QStringLiteral("Command stopped") : QStringLiteral("Command finished");
        QProcess::startDetached(QStringLiteral("notify-send"), {
            QStringLiteral("-a"), QStringLiteral("RavenSpot"),
            QStringLiteral("-i"), QStringLiteral("utilities-terminal"),
            title, cmd::firstLine(m_commandRunner->command()) + QStringLiteral(" — exit ") + QString::number(code)});
    });

    // Sync sleep inhibition state with KDE / FreeDesktop PowerManagement
    QDBusConnection::sessionBus().connect(
        QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
        QStringLiteral("/org/freedesktop/PowerManagement/Inhibit"),
        QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
        QStringLiteral("HasInhibitChanged"),
        this,
        SIGNAL(sleepInhibitedChanged(bool))
    );

    connect(this, &ShellBridge::sleepInhibitedChanged, this, [this](bool inhibited) {
        m_sleepInhibited = inhibited;
    });

    // Query initial power profile & sleep inhibit state once at startup (0ms overhead during open)
    QTimer::singleShot(0, this, [this]() {
        auto msg = QDBusMessage::createMethodCall(
            QStringLiteral("net.hadess.PowerProfiles"),
            QStringLiteral("/net/hadess/PowerProfiles"),
            QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("Get")
        );
        msg << QStringLiteral("net.hadess.PowerProfiles") << QStringLiteral("ActiveProfile");
        QDBusReply<QDBusVariant> reply = QDBusConnection::systemBus().call(msg);
        if (reply.isValid()) {
            m_powerProfile = reply.value().variant().toString();
        }

        auto inMsg = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
            QStringLiteral("/org/freedesktop/PowerManagement/Inhibit"),
            QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
            QStringLiteral("HasInhibit")
        );
        QDBusReply<bool> inReply = QDBusConnection::sessionBus().call(inMsg);
        if (inReply.isValid()) {
            m_sleepInhibited = inReply.value();
        }
    });
}

ShellBridge::~ShellBridge() {
    if (m_sleepInhibitCookie != 0) {
        setSleepInhibited(false);
    }
}

void ShellBridge::setAppIndexer(AppIndexer *indexer) {
    if (m_appIndexer) disconnect(m_appIndexer, nullptr, this, nullptr);
    m_appIndexer = indexer;
    if (m_appIndexer) {
        // Kur/kaldır sonrası AppIndexer (inotify + debounce) yeniden tarar -> QML yalnızca uygulamaları tazeler
        connect(m_appIndexer, &AppIndexer::indexUpdated, this, &ShellBridge::appsChanged);
    }
}

void ShellBridge::setLayerShellWindow(LayerShellWindow *window) {
    m_layerShellWindow = window;
    if (m_layerShellWindow) {
        connect(m_layerShellWindow.data(), &LayerShellWindow::visibilityChanged, this, [this](bool visible) {
            onMenuVisibilityChanged(visible);
        });
    }
}

void ShellBridge::setThemeManager(ThemeManager *themeMgr) {
    m_themeManager = themeMgr;
    if (m_themeManager) {
        connect(m_themeManager, &ThemeManager::themeChanged, this, [this](const QString &) {
            emit themeChanged();
        });
    }
}

void ShellBridge::setAudioEngine(AudioEngine *audioEngine) {
    m_audioEngine = audioEngine;
    if (m_audioEngine) {
        connect(m_audioEngine, &AudioEngine::audioConfigChanged, this, [this](int vol, bool muted) {
            emit audioConfigChanged(vol, muted);
            emit appAudioChanged(vol, muted);
        });
    }
}

#ifndef RAVENSPOT_VERSION
#define RAVENSPOT_VERSION "0.0.0"
#endif

QString ShellBridge::version() const {
    return QStringLiteral(RAVENSPOT_VERSION);
}

namespace {
// "v1.2.3" / "1.2.3-beta" -> (1,2,3); geçersizse boş
QList<int> parseSemver(const QString &s) {
    static const QRegularExpression re(QStringLiteral("(\\d+)\\.(\\d+)\\.(\\d+)"));
    const auto m = re.match(s);
    if (!m.hasMatch()) return {};
    return {m.captured(1).toInt(), m.captured(2).toInt(), m.captured(3).toInt()};
}
bool semverNewer(const QString &a, const QString &b) { // a > b ?
    const auto ta = parseSemver(a), tb = parseSemver(b);
    if (ta.isEmpty()) return false;
    if (tb.isEmpty()) return true;
    return std::lexicographical_compare(tb.begin(), tb.end(), ta.begin(), ta.end());
}
} // namespace

void ShellBridge::startAppUpdateChecks() {
    if (qEnvironmentVariable("RAVENSPOT_TESTING") == QLatin1String("1")) return;
    QTimer::singleShot(8000, this, [this]() { checkAppUpdate(false); });
    m_updateCheckTimer.setInterval(2 * 60 * 60 * 1000);
    connect(&m_updateCheckTimer, &QTimer::timeout, this, [this]() { checkAppUpdate(false); });
    m_updateCheckTimer.start();
}

void ShellBridge::checkAppUpdate(bool manual) {
    // Windows (bridge.py) ile aynı kaynaklar: son GitHub Release etiketi + main'deki sürüm dosyaları; en büyüğü alınır
    if (m_updatePending > 0) { m_updateManual = m_updateManual || manual; return; }
    if (!m_net) m_net = new QNetworkAccessManager(this);
    m_updateManual = manual;
    m_updateRemoteVer.clear();
    m_updateRemoteUrl = QStringLiteral("https://github.com/cdokuro/ravenspot");

    const QByteArray ua = QByteArrayLiteral("RavenSpot/") + QByteArray(RAVENSPOT_VERSION);
    struct Src { QString url; int kind; }; // 0=release JSON, 1=bridge.py başı, 2=VERSION
    const Src sources[] = {
        {QStringLiteral("https://api.github.com/repos/cdokuro/ravenspot/releases/latest"), 0},
        {QStringLiteral("https://raw.githubusercontent.com/cdokuro/ravenspot/main/bridge.py"), 1},
        {QStringLiteral("https://raw.githubusercontent.com/cdokuro/ravenspot/main/VERSION"), 2},
    };
    m_updatePending = 3;
    for (const auto &src : sources) {
        QNetworkRequest req{QUrl(src.url)};
        req.setRawHeader("User-Agent", ua);
        if (src.kind == 0) req.setRawHeader("Accept", "application/vnd.github+json");
        if (src.kind == 1) req.setRawHeader("Range", "bytes=0-2047");
        req.setTransferTimeout(8000);
        QNetworkReply *reply = m_net->get(req);
        const int kind = src.kind;
        connect(reply, &QNetworkReply::finished, this, [this, reply, kind]() {
            reply->deleteLater();
            if (reply->error() == QNetworkReply::NoError) {
                const QByteArray body = reply->readAll();
                QString cand, url;
                if (kind == 0) {
                    const QJsonObject rel = QJsonDocument::fromJson(body).object();
                    cand = rel.value(QStringLiteral("tag_name")).toString();
                    while (cand.startsWith(QLatin1Char('v')) || cand.startsWith(QLatin1Char('V'))) cand.remove(0, 1);
                    url = rel.value(QStringLiteral("html_url")).toString();
                } else if (kind == 1) {
                    static const QRegularExpression re(QStringLiteral("^__version__\\s*=\\s*[\"']([^\"']+)[\"']"),
                                                       QRegularExpression::MultilineOption);
                    const auto m = re.match(QString::fromUtf8(body.left(2048)));
                    if (m.hasMatch()) cand = m.captured(1).trimmed();
                } else {
                    cand = QString::fromUtf8(body).trimmed();
                }
                if (!parseSemver(cand).isEmpty() && semverNewer(cand, m_updateRemoteVer)) {
                    m_updateRemoteVer = cand;
                    m_updateRemoteUrl = url.isEmpty() ? QStringLiteral("https://github.com/cdokuro/ravenspot") : url;
                }
            }
            if (--m_updatePending == 0) finishAppUpdateCheck(m_updateManual);
        });
    }
}

void ShellBridge::finishAppUpdateCheck(bool manual) {
    const QString cur = version();
    const bool newer = semverNewer(m_updateRemoteVer, cur);
    m_appUpdateAvailable = newer;
    m_appUpdateVersion = newer ? m_updateRemoteVer : QString();
    m_appUpdateUrl = m_updateRemoteUrl;
    if (newer && (manual || m_appUpdateNotified != m_updateRemoteVer)) {
        m_appUpdateNotified = m_updateRemoteVer;
        emit appUpdateAvailable(m_updateRemoteVer, m_updateRemoteUrl);
        QProcess::startDetached(QStringLiteral("notify-send"), {
            QStringLiteral("-a"), QStringLiteral("RavenSpot"),
            QStringLiteral("-i"), QStringLiteral("system-software-update"),
            QStringLiteral("RavenSpot v%1 Mevcut!").arg(m_updateRemoteVer),
            QStringLiteral("GitHub'da yeni sürüm yayınlandı (mevcut: v%1).").arg(cur)});
    } else if (manual && !newer) {
        QProcess::startDetached(QStringLiteral("notify-send"), {
            QStringLiteral("-a"), QStringLiteral("RavenSpot"),
            QStringLiteral("-i"), QStringLiteral("system-software-update"),
            QStringLiteral("RavenSpot Güncel"),
            QStringLiteral("Mevcut sürüm v%1 en güncel sürüm.").arg(cur)});
    }
}

// ── 1. Window & Lifecycle ──────────────────────────────────

void ShellBridge::centerWindowOnActiveScreen(QObject *qquickWindow) {
    Q_UNUSED(qquickWindow)
    if (m_layerShellWindow) {
        m_layerShellWindow->showOnActiveScreen();
    }
}

void ShellBridge::onMenuVisibilityChanged(bool visible) {
    if (!visible) {
        m_execCache.clear();
        // Open With listesi menü kapanınca yeniden taranır: sonradan kurulan uygulamalar görünsün
        m_desktopApps.clear();
        m_desktopAppsLoaded = false;
    }
    if (visible) {
        if (!m_telemetryTimer.isActive()) {
            m_telemetryTimer.start();
        }
        // Do not block initial frame rendering with synchronous sysfs/proc reads;
        // let telemetry update on next event loop tick or timer interval.
        QTimer::singleShot(50, this, &ShellBridge::updateTelemetry);
    } else {
        m_telemetryTimer.stop();
        ::malloc_trim(0);
    }
}

void ShellBridge::toggleMenu() {
    emit toggleRequested();
}

void ShellBridge::showMenu() {
    emit showRequested();
}

void ShellBridge::hideMenu() {
    emit hideRequested();
}

void ShellBridge::beginDrag(double initialDx, double initialDy) {
    if (m_layerShellWindow) {
        m_layerShellWindow->beginDrag(initialDx, initialDy);
    }
}

QPoint ShellBridge::dragBy(double deltaX, double deltaY) {
    if (m_layerShellWindow) {
        return m_layerShellWindow->dragBy(deltaX, deltaY);
    }
    return QPoint(0, 0);
}

void ShellBridge::updateDrag(double localX, double localY) {
    if (m_layerShellWindow) {
        m_layerShellWindow->updateDrag(localX, localY);
    }
}

bool ShellBridge::isSwitchingScreen() const {
    return m_layerShellWindow && m_layerShellWindow->isSwitchingScreen();
}

void ShellBridge::setCardHeight(int height) {
    if (m_layerShellWindow) {
        m_layerShellWindow->setCardHeight(height);
    }
}

void ShellBridge::endDrag() {
    if (m_layerShellWindow) {
        m_layerShellWindow->endDrag();
    }
}

// ── 2. Audio & Volume ──────────────────────────────────────

void ShellBridge::playThock() {
    if (m_audioEngine) {
        m_audioEngine->playThock();
    }
}

void ShellBridge::playCreamy() {
    if (m_audioEngine) {
        m_audioEngine->playCreamy();
    }
}

void ShellBridge::playSound(const QString &soundType) {
    if (m_audioEngine) {
        m_audioEngine->play(soundType);
    }
}

QString ShellBridge::listAudioDevices(const QString &kind) const {
    const bool input = kind == QStringLiteral("input");
    auto run = [](const QStringList &args) -> QByteArray {
        QProcess p;
        p.start(QStringLiteral("pactl"), args);
        if (!p.waitForFinished(1500)) { p.kill(); p.waitForFinished(200); return {}; }
        return p.readAllStandardOutput();
    };
    const QString def = QString::fromUtf8(run({input ? QStringLiteral("get-default-source")
                                                     : QStringLiteral("get-default-sink")})).trimmed();
    const QByteArray json = run({QStringLiteral("--format=json"), QStringLiteral("list"),
                                 input ? QStringLiteral("sources") : QStringLiteral("sinks")});
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(pc::parseAudioDevices(json, def)))
                                 .toJson(QJsonDocument::Compact));
}

void ShellBridge::setDefaultAudioDevice(const QString &kind, const QString &id) {
    if (id.isEmpty() || id.startsWith(QLatin1Char('-'))) return;
    const bool input = kind == QStringLiteral("input");
    QProcess::startDetached(QStringLiteral("pactl"),
        {input ? QStringLiteral("set-default-source") : QStringLiteral("set-default-sink"), id});
}

void ShellBridge::pickColor() {
    // Portal isteği: yanıt Request nesnesinin Response sinyaliyle gelir; yolu
    // tahmin edip sinyale çağrıdan ÖNCE abone olunur (portal belgesindeki yöntem).
    QDBusConnection bus = QDBusConnection::sessionBus();
    const QString token = QStringLiteral("ravenspot_color_%1").arg(QRandomGenerator::global()->generate());
    QString sender = bus.baseService();
    sender.remove(0, 1).replace(QLatin1Char('.'), QLatin1Char('_'));
    const QString requestPath = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token);
    bus.connect(QStringLiteral("org.freedesktop.portal.Desktop"), requestPath,
                QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"),
                this, SLOT(onColorPickResponse(uint,QVariantMap)));

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.portal.Desktop"), QStringLiteral("/org/freedesktop/portal/desktop"),
        QStringLiteral("org.freedesktop.portal.Screenshot"), QStringLiteral("PickColor"));
    QVariantMap options;
    options.insert(QStringLiteral("handle_token"), token);
    msg << QString() << options;
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [](QDBusPendingCallWatcher *w) {
        if (w->isError())
            QProcess::startDetached(QStringLiteral("notify-send"),
                {QStringLiteral("-a"), QStringLiteral("RavenSpot"), QStringLiteral("-i"), QStringLiteral("dialog-error"),
                 QStringLiteral("Color picker unavailable"), w->error().message()});
        w->deleteLater();
    });
}

void ShellBridge::onColorPickResponse(uint response, const QVariantMap &results) {
    if (response != 0) return; // iptal (Esc) ya da hata: sessizce çık
    const QVariant colorVar = results.value(QStringLiteral("color"));
    if (!colorVar.canConvert<QDBusArgument>()) return;
    double r = 0, g = 0, b = 0;
    const QDBusArgument arg = colorVar.value<QDBusArgument>();
    arg.beginStructure();
    arg >> r >> g >> b;
    arg.endStructure();
    const QString hex = pc::colorHex(r, g, b);
    const QString rgb = pc::colorRgb(r, g, b);

    // Menü kapalıyken (odak yok) Wayland panosuna Qt üzerinden yazılamayabilir:
    // wl-copy ayrı süreçte panoyu sahiplenir; yoksa Qt panosu.
    QProcess copy;
    copy.start(QStringLiteral("wl-copy"), {});
    if (copy.waitForStarted(500)) {
        copy.write(hex.toUtf8());
        copy.closeWriteChannel();
        copy.waitForFinished(1500);
    } else {
        copyToClipboard(hex);
    }
    QProcess::startDetached(QStringLiteral("notify-send"),
        {QStringLiteral("-a"), QStringLiteral("RavenSpot"), QStringLiteral("-i"), QStringLiteral("color-picker"),
         QStringLiteral("%1 copied").arg(hex), rgb});
}

void ShellBridge::setAppVolume(int vol) {
    if (m_audioEngine) {
        m_audioEngine->setVolume(vol);
    }
}

void ShellBridge::setAudioVolume(int vol) {
    setAppVolume(vol);
}

void ShellBridge::toggleAppMute() {
    if (m_audioEngine) {
        m_audioEngine->toggleMute();
    }
}

void ShellBridge::setAudioMuted(bool muted) {
    if (m_audioEngine) {
        m_audioEngine->setMuted(muted);
    }
}

QVariantMap ShellBridge::getAppAudioInfo() const {
    QVariantMap map;
    if (m_audioEngine) {
        map[QStringLiteral("volume")] = m_audioEngine->volume();
        map[QStringLiteral("muted")] = m_audioEngine->isMuted();
    } else {
        map[QStringLiteral("volume")] = 10;
        map[QStringLiteral("muted")] = false;
    }
    return map;
}

QVariantMap ShellBridge::getInitialAudioInfo() const {
    QVariantMap map;
    map[QStringLiteral("volume")] = 50;
    map[QStringLiteral("muted")] = false;
    return map;
}

void ShellBridge::setSystemVolume(int vol) {
    const int clamped = std::clamp(vol, 0, 100);
    const QString cmd = QStringLiteral("wpctl set-volume @DEFAULT_AUDIO_SINK@ %1%").arg(clamped);
    QProcess::startDetached(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), cmd});
}

void ShellBridge::toggleSystemMute() {
    QProcess::startDetached(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle")});
}

// ── 3. Themes Subsystem ────────────────────────────────────

QVariantMap ShellBridge::currentTheme() const {
    return m_themeManager ? m_themeManager->currentTheme() : QVariantMap();
}

QString ShellBridge::listRavenThemes() const {
    return m_themeManager ? m_themeManager->listRavenThemes() : QStringLiteral("[]");
}

void ShellBridge::applyRavenTheme(const QString &key) {
    if (m_themeManager) {
        m_themeManager->applyTheme(key);
    }
}

bool ShellBridge::applyTheme(const QString &key) {
    return m_themeManager ? m_themeManager->applyTheme(key) : false;
}

QString ShellBridge::listColorschemes() const {
    return QStringLiteral("[]");
}

void ShellBridge::applyColorscheme(const QString &name) {
    if (!name.isEmpty()) {
        QProcess::startDetached(QStringLiteral("plasma-apply-colorscheme"), {name});
    }
}

bool ShellBridge::toggleFavoriteTheme(const QString &name) {
    Q_UNUSED(name)
    return false;
}

// ── 4. File, Path & Config Operations ──────────────────────

QString ShellBridge::readFile(const QString &path) const {
    if (path.isEmpty()) return QString();
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return QString();
    }
    return QString::fromUtf8(file.readAll());
}

QString ShellBridge::menuPath() const {
    // Check cwd
    const QString cwd = QDir::currentPath() + QStringLiteral("/menu.jsonc");
    if (QFile::exists(cwd)) return cwd;

    // Check appDir
    const QString app = QCoreApplication::applicationDirPath() + QStringLiteral("/menu.jsonc");
    if (QFile::exists(app)) return app;

    // Check system
    const QString sys = QStringLiteral("/usr/share/ravenspot/menu.jsonc");
    if (QFile::exists(sys)) return sys;

    // Reference
    return QStringLiteral("/home/dokuro/Masaüstü/ravenspot/menu.jsonc");
}

QString ShellBridge::userMenuPath() const {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + QStringLiteral("/ravenspot/menu.jsonc");
}

bool ShellBridge::isDirectory(const QString &path) const {
    return QFileInfo(path).isDir();
}

QString ShellBridge::resolveItemPath(const QString &itemId, const QString &provider,
                                    const QString &action, const QString &value) const {
    Q_UNUSED(action);
    if (!value.isEmpty()) return value;

    if (itemId == QStringLiteral("downloads") || provider == QStringLiteral("files-downloads")) {
        return QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    }
    if (provider.startsWith(QStringLiteral("files-"))) {
        const QString folderName = provider.mid(6);
        if (folderName == QStringLiteral("downloads")) {
            return QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        } else if (folderName == QStringLiteral("documents")) {
            return QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
        } else if (folderName == QStringLiteral("pictures")) {
            return QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        } else if (folderName == QStringLiteral("music")) {
            return QStandardPaths::writableLocation(QStandardPaths::MusicLocation);
        } else if (folderName == QStringLiteral("videos")) {
            return QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
        } else {
            return QDir::homePath() + QStringLiteral("/") + folderName;
        }
    }
    return QString();
}

// Steam kütüphaneleri: libraryfolders.vdf'teki her "path" + /steamapps/common (var olanlar)
static QStringList steamCommonDirs() {
    QStringList libs = {QDir::homePath() + QStringLiteral("/.local/share/Steam")};
    QFile vdf(QDir::homePath() + QStringLiteral("/.local/share/Steam/steamapps/libraryfolders.vdf"));
    if (vdf.open(QIODevice::ReadOnly | QIODevice::Text)) {
        static const QRegularExpression pathRe(QStringLiteral("\"path\"\\s+\"([^\"]+)\""));
        auto it = pathRe.globalMatch(QString::fromUtf8(vdf.readAll()));
        while (it.hasNext()) libs << it.next().captured(1);
    }
    QStringList dirs;
    for (const QString &lib : libs) {
        const QString common = QFileInfo(lib + QStringLiteral("/steamapps/common")).canonicalFilePath();
        if (!common.isEmpty() && !dirs.contains(common)) dirs << common;
    }
    return dirs;
}

// "Steam Library": tüm kütüphanelerin oyun klasörleri, alfabetik (Proton/çalışma
// zamanı/Steamworks gibi araç klasörleri ve dosyalar hariç)
static QString steamLibraryJson() {
    static const QRegularExpression toolDir(QStringLiteral(
        "^(Proton|Steamworks Shared|SteamLinuxRuntime|Steam Linux Runtime|log$)"));
    QFileInfoList games;
    for (const QString &d : steamCommonDirs()) {
        for (const QFileInfo &fi : QDir(d).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (!toolDir.match(fi.fileName()).hasMatch()) games << fi;
        }
    }
    std::sort(games.begin(), games.end(), [](const QFileInfo &a, const QFileInfo &b) {
        return a.fileName().compare(b.fileName(), Qt::CaseInsensitive) < 0;
    });
    QJsonArray arr;
    for (const QFileInfo &fi : games) {
        QJsonObject obj;
        obj[QStringLiteral("name")] = fi.fileName();
        obj[QStringLiteral("path")] = fi.absoluteFilePath();
        obj[QStringLiteral("is_dir")] = true;
        obj[QStringLiteral("desc")] = fi.absolutePath(); // hangi kütüphanede
        obj[QStringLiteral("iconName")] = QStringLiteral("folder-games");
        arr.append(obj);
    }
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

QString ShellBridge::listFolderFiles(const QString &folderName) const {
    if (folderName == QStringLiteral("steam")) return steamLibraryJson();
    QString targetDir;
    if (folderName == QStringLiteral("downloads")) {
        targetDir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    } else if (folderName == QStringLiteral("documents")) {
        targetDir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    } else if (folderName == QStringLiteral("pictures")) {
        targetDir = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    } else if (folderName == QStringLiteral("music")) {
        targetDir = QStandardPaths::writableLocation(QStandardPaths::MusicLocation);
    } else if (folderName == QStringLiteral("videos")) {
        targetDir = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    } else {
        targetDir = QDir::homePath() + QStringLiteral("/") + folderName;
    }

    QDir dir(targetDir);
    if (!dir.exists()) return QStringLiteral("[]");

    const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time);
    QJsonArray arr;
    int count = 0;
    for (const auto &fi : entries) {
        if (++count > 50) break;
        QJsonObject obj;
        obj[QStringLiteral("name")] = fi.fileName();
        obj[QStringLiteral("path")] = fi.absoluteFilePath();
        obj[QStringLiteral("is_dir")] = fi.isDir();
        obj[QStringLiteral("desc")] = fi.isDir() ? QStringLiteral("Dizin") : QStringLiteral("%1 KB").arg(fi.size() / 1024);
        obj[QStringLiteral("iconName")] = fi.isDir() ? QStringLiteral("folder") : QStringLiteral("text-plain");
        arr.append(obj);
    }

    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

void ShellBridge::openPath(const QString &rawPath) {
    // "~/x" -> ev dizini (arama satırları yolu böyle taşır); kabuk kullanılmaz
    const QString path = rawPath.startsWith(QLatin1String("~/")) || rawPath == QLatin1String("~")
        ? QDir::homePath() + rawPath.mid(1) : rawPath;
    if (path.isEmpty()) return;
    if (path.startsWith(QStringLiteral("http://")) || path.startsWith(QStringLiteral("https://"))) {
        QDesktopServices::openUrl(QUrl(path));
        return;
    }

    const QFileInfo fi(path);
    if (fi.isDir()) {
        const QString folderName = fi.fileName().toLower();
        if (!QStandardPaths::findExecutable(QStringLiteral("dolphin")).isEmpty()) {
            QProcess::startDetached(QStringLiteral("dolphin"), {fi.absoluteFilePath()});
        } else {
            QDesktopServices::openUrl(QUrl::fromLocalFile(fi.absoluteFilePath()));
        }
        activateDolphinWindow(folderName);
    } else {
        QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    }
}

void ShellBridge::openContainingFolder(const QString &path) {
    if (path.isEmpty()) return;
    const QFileInfo fi(path);
    const QString folder = fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath();
    const QString folderName = QDir(folder).dirName().toLower();

    if (!QStandardPaths::findExecutable(QStringLiteral("dolphin")).isEmpty()) {
        if (!fi.isDir() && fi.exists()) {
            QProcess::startDetached(QStringLiteral("dolphin"), {QStringLiteral("--select"), fi.absoluteFilePath()});
        } else {
            QProcess::startDetached(QStringLiteral("dolphin"), {folder});
        }
    } else {
        QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
    }

    // Unminimize and bring open Dolphin window to the front
    activateDolphinWindow(folderName);
}

void ShellBridge::activateDolphinWindow(const QString &folderHint) {
    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.KWin"),
        QStringLiteral("/WindowsRunner"),
        QStringLiteral("org.kde.krunner1"),
        QStringLiteral("Match")
    );
    msg << QString(); // query all open windows

    auto reply = QDBusConnection::sessionBus().call(msg);
    if (reply.arguments().isEmpty()) return;

    const QDBusArgument arg = reply.arguments().at(0).value<QDBusArgument>();
    if (arg.currentType() != QDBusArgument::ArrayType) return;

    arg.beginArray();
    QString bestMatchId;
    QString fallbackDolphinId;
    const QString hintLow = folderHint.toLower().trimmed();

    while (!arg.atEnd()) {
        arg.beginStructure();
        QString id;
        QString text;
        QString iconName;
        int type;
        double relevance;
        QVariantMap properties;
        arg >> id >> text >> iconName >> type >> relevance >> properties;
        arg.endStructure();

        const QString tLow = text.toLower();
        const QString iLow = iconName.toLower();

        const bool isDolphin = iLow.contains(QStringLiteral("dolphin")) ||
                               iLow.contains(QStringLiteral("system-file-manager")) ||
                               tLow.contains(QStringLiteral("dolphin"));

        if (isDolphin) {
            if (fallbackDolphinId.isEmpty()) {
                fallbackDolphinId = id;
            }
            if (!hintLow.isEmpty() && tLow.contains(hintLow)) {
                bestMatchId = id;
                break;
            }
        }
    }
    arg.endArray();

    const QString targetId = !bestMatchId.isEmpty() ? bestMatchId : fallbackDolphinId;
    if (!targetId.isEmpty()) {
        auto runMsg = QDBusMessage::createMethodCall(
            QStringLiteral("org.kde.KWin"),
            QStringLiteral("/WindowsRunner"),
            QStringLiteral("org.kde.krunner1"),
            QStringLiteral("Run")
        );
        runMsg << targetId << QString();
        QDBusConnection::sessionBus().call(runMsg);
    }
}

bool ShellBridge::moveToTrash(const QString &path) {
    if (path.isEmpty()) return false;
    return QFile::moveToTrash(path);
}

static QStringList fileSearchArgs(const QString &pat, const QString &homeDir) {
    return {
        QStringLiteral("-i"), QStringLiteral("-a"),
        QStringLiteral("--max-results"), QStringLiteral("35"),
        QStringLiteral("--exclude"), QStringLiteral(".git"),
        QStringLiteral("--exclude"), QStringLiteral("node_modules"),
        QStringLiteral("--exclude"), QStringLiteral(".cache"),
        QStringLiteral("--exclude"), QStringLiteral(".local/share/Trash"),
        pat,
        homeDir
    };
}

// fd çıktısını (satır başına bir yol) QML JSON satırlarına dönüştürür.
static QString fileSearchOutputToJson(const QByteArray &raw) {
    const QString homeDir = QDir::homePath();
    const QString output = QString::fromUtf8(raw);
    const QStringList lines = output.split(QLatin1Char('\n'), Qt::SkipEmptyParts);

    QJsonArray items;
    for (const QString &rawPath : lines) {
        const QString fullPath = QDir::cleanPath(rawPath.trimmed()); // fd klasörleri "/" ile bitirir
        if (fullPath.isEmpty()) continue;

        QFileInfo fi(fullPath);
        if (!fi.exists()) continue;

        bool isDir = fi.isDir();
        QString basename = fi.fileName();
        QString dirPath = fi.dir().path();
        QString shortDir = dirPath;
        if (!homeDir.isEmpty() && shortDir.startsWith(homeDir)) {
            shortDir.replace(0, homeDir.length(), QStringLiteral("~"));
        }

        QString sizeStr;
        if (!isDir) {
            double sz = static_cast<double>(fi.size());
            const char* units[] = {"B", "KB", "MB", "GB", "TB"};
            int unitIdx = 0;
            while (sz >= 1024.0 && unitIdx < 4) {
                sz /= 1024.0;
                ++unitIdx;
            }
            if (unitIdx == 0) {
                sizeStr = QString::number(static_cast<qint64>(sz)) + QStringLiteral(" B");
            } else {
                sizeStr = QString::number(sz, 'f', 1) + QLatin1Char(' ') + QLatin1String(units[unitIdx]);
            }
        }

        QString modStr = fi.lastModified().toString(QStringLiteral("dd.MM.yyyy hh:mm"));

        QString iconName = QStringLiteral("text-plain");
        QString iconGlyph = QStringLiteral("󰈙");

        if (isDir) {
            iconName = QStringLiteral("folder");
            iconGlyph = QStringLiteral("󰝰");
        } else {
            const QString ext = fi.suffix().toLower();
            if (ext == QStringLiteral("png") || ext == QStringLiteral("jpg") || ext == QStringLiteral("jpeg") ||
                ext == QStringLiteral("webp") || ext == QStringLiteral("svg") || ext == QStringLiteral("gif") ||
                ext == QStringLiteral("ico") || ext == QStringLiteral("bmp")) {
                iconName = QStringLiteral("image-x-generic");
                iconGlyph = QStringLiteral("󰋩");
            } else if (ext == QStringLiteral("mp4") || ext == QStringLiteral("mkv") || ext == QStringLiteral("mov") ||
                       ext == QStringLiteral("avi") || ext == QStringLiteral("webm") || ext == QStringLiteral("flv")) {
                iconName = QStringLiteral("video-x-generic");
                iconGlyph = QStringLiteral("󰕼");
            } else if (ext == QStringLiteral("mp3") || ext == QStringLiteral("flac") || ext == QStringLiteral("wav") ||
                       ext == QStringLiteral("ogg") || ext == QStringLiteral("m4a") || ext == QStringLiteral("aac")) {
                iconName = QStringLiteral("audio-x-generic");
                iconGlyph = QStringLiteral("󰕾");
            } else if (ext == QStringLiteral("pdf")) {
                iconName = QStringLiteral("application-pdf");
                iconGlyph = QStringLiteral("󰈦");
            } else if (ext == QStringLiteral("zip") || ext == QStringLiteral("tar") || ext == QStringLiteral("gz") ||
                       ext == QStringLiteral("xz") || ext == QStringLiteral("7z") || ext == QStringLiteral("rar") ||
                       ext == QStringLiteral("bz2") || ext == QStringLiteral("zst")) {
                iconName = QStringLiteral("package-x-generic");
                iconGlyph = QStringLiteral("󰛫");
            } else if (ext == QStringLiteral("doc") || ext == QStringLiteral("docx") || ext == QStringLiteral("odt") || ext == QStringLiteral("rtf")) {
                iconName = QStringLiteral("application-msword");
                iconGlyph = QStringLiteral("󰈬");
            } else if (ext == QStringLiteral("xls") || ext == QStringLiteral("xlsx") || ext == QStringLiteral("ods") || ext == QStringLiteral("csv")) {
                iconName = QStringLiteral("application-vnd.ms-excel");
                iconGlyph = QStringLiteral("󰈛");
            } else if (ext == QStringLiteral("ppt") || ext == QStringLiteral("pptx") || ext == QStringLiteral("odp")) {
                iconName = QStringLiteral("application-vnd.ms-powerpoint");
                iconGlyph = QStringLiteral("󰈧");
            } else if (ext == QStringLiteral("py") || ext == QStringLiteral("js") || ext == QStringLiteral("ts") ||
                       ext == QStringLiteral("html") || ext == QStringLiteral("css") || ext == QStringLiteral("cpp") ||
                       ext == QStringLiteral("c") || ext == QStringLiteral("rs") || ext == QStringLiteral("json") ||
                       ext == QStringLiteral("qml") || ext == QStringLiteral("sh") || ext == QStringLiteral("bash")) {
                iconName = QStringLiteral("text-x-generic");
                iconGlyph = QStringLiteral("󰅩");
            } else if (ext == QStringLiteral("desktop")) {
                iconName = QStringLiteral("system-run");
                iconGlyph = QStringLiteral("󰀻");
            }
        }

        QJsonObject obj;
        obj[QStringLiteral("name")] = basename;
        obj[QStringLiteral("path")] = fullPath;
        obj[QStringLiteral("dir")] = shortDir;
        obj[QStringLiteral("isDir")] = isDir;
        obj[QStringLiteral("size")] = sizeStr;
        obj[QStringLiteral("date")] = modStr;
        obj[QStringLiteral("icon")] = iconGlyph;
        obj[QStringLiteral("iconName")] = iconName;
        items.append(obj);
    }

    return QString::fromUtf8(QJsonDocument(items).toJson(QJsonDocument::Compact));
}

QString ShellBridge::searchFiles(const QString &pattern) const {
    const QString pat = pattern.trimmed();
    if (pat.isEmpty()) return QStringLiteral("[]");

    QProcess proc;
    proc.start(QStringLiteral("fd"), fileSearchArgs(pat, QDir::homePath()));
    if (!proc.waitForFinished(1500)) {
        proc.kill();
        return QStringLiteral("[]");
    }
    return fileSearchOutputToJson(proc.readAllStandardOutput());
}

void ShellBridge::requestFileSearch(const QString &pattern, int requestId) {
    // Önceki aramayı iptal et: yalnızca en güncel sorgu önemlidir.
    if (m_fileSearchProc) {
        m_fileSearchProc->disconnect(this);
        m_fileSearchProc->kill();
        m_fileSearchProc->deleteLater();
        m_fileSearchProc = nullptr;
    }

    const QString pat = pattern.trimmed();
    if (pat.isEmpty()) {
        emit fileSearchFinished(requestId, pattern, QStringLiteral("[]"));
        return;
    }

    auto *proc = new QProcess(this);
    m_fileSearchProc = proc;

    auto *timeout = new QTimer(proc);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, proc, [proc]() { proc->kill(); });

    connect(proc, &QProcess::finished, this, [this, proc, pattern, requestId](int, QProcess::ExitStatus status) {
        if (m_fileSearchProc == proc) m_fileSearchProc = nullptr;
        const QString json = (status == QProcess::NormalExit)
            ? fileSearchOutputToJson(proc->readAllStandardOutput())
            : QStringLiteral("[]");
        proc->deleteLater();
        emit fileSearchFinished(requestId, pattern, json);
    });
    connect(proc, &QProcess::errorOccurred, this, [this, proc, pattern, requestId](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) return; // diğerlerinde finished da gelir
        if (m_fileSearchProc == proc) m_fileSearchProc = nullptr;
        proc->deleteLater();
        emit fileSearchFinished(requestId, pattern, QStringLiteral("[]"));
    });

    proc->start(QStringLiteral("fd"), fileSearchArgs(pat, QDir::homePath()));
    timeout->start(1500);
}

// ── 5. Application Launching & Execution ───────────────────

QString ShellBridge::listAppsCategory(const QString &cat) const {
    return m_appIndexer ? m_appIndexer->listAppsCategoryJson(cat) : QStringLiteral("[]");
}

QString ShellBridge::getAppCategoryCounts() const {
    return m_appIndexer ? m_appIndexer->getAppCategoryCountsJson() : QStringLiteral("{}");
}

void ShellBridge::launchApp(const QString &desktop) {
    if (m_appIndexer) {
        m_appIndexer->launchApp(desktop);
        return;
    }

    if (desktop.trimmed().isEmpty()) return;

    QString cmd = desktop;
    cmd.remove(QRegularExpression(QStringLiteral("%[uUfFdiDnvm]")));
    cmd = cmd.trimmed();
    if (cmd.isEmpty()) return;

    QProcess::startDetached(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), cmd});
}

QString ShellBridge::getAppActions(const QString &desktop) const {
    return m_appIndexer ? m_appIndexer->getAppActionsJson(desktop) : QStringLiteral("[]");
}

// KWin WindowsRunner Match yanıtını QML JSON satırlarına dönüştürür.
static QString windowMatchReplyToJson(const QDBusMessage &reply) {
    if (reply.arguments().isEmpty()) return QStringLiteral("[]");

    const QDBusArgument arg = reply.arguments().at(0).value<QDBusArgument>();
    if (arg.currentType() != QDBusArgument::ArrayType) return QStringLiteral("[]");

    QJsonArray items;
    arg.beginArray();
    while (!arg.atEnd()) {
        arg.beginStructure();
        QString id;
        QString text;
        QString iconName;
        int type;
        double relevance;
        QVariantMap properties;
        arg >> id >> text >> iconName >> type >> relevance >> properties;
        arg.endStructure();

        QJsonObject obj;
        obj[QStringLiteral("id")] = id;
        obj[QStringLiteral("title")] = text;
        obj[QStringLiteral("iconName")] = iconName;
        items.append(obj);
    }
    arg.endArray();

    return QString::fromUtf8(QJsonDocument(items).toJson(QJsonDocument::Compact));
}

static QDBusMessage windowMatchMessage(const QString &q) {
    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.KWin"),
        QStringLiteral("/WindowsRunner"),
        QStringLiteral("org.kde.krunner1"),
        QStringLiteral("Match")
    );
    msg << q;
    return msg;
}

QString ShellBridge::searchWindows(const QString &query) const {
    const QString q = query.trimmed();
    if (q.isEmpty()) return QStringLiteral("[]");
    return windowMatchReplyToJson(QDBusConnection::sessionBus().call(windowMatchMessage(q)));
}

void ShellBridge::requestWindowSearch(const QString &query, int requestId) {
    const QString q = query.trimmed();
    if (q.isEmpty()) {
        emit windowSearchFinished(requestId, query, QStringLiteral("[]"));
        return;
    }
    // UI thread'ini bloklamadan KWin'e sor; eski yanıtlar QML'de requestId ile elenir.
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(windowMatchMessage(q), 500), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, query, requestId](QDBusPendingCallWatcher *w) {
        const QDBusMessage reply = w->reply();
        w->deleteLater();
        emit windowSearchFinished(requestId, query,
            reply.type() == QDBusMessage::ReplyMessage ? windowMatchReplyToJson(reply) : QStringLiteral("[]"));
    });
}

bool ShellBridge::activateWindow(const QString &matchId) {
    if (matchId.isEmpty()) return false;

    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.KWin"),
        QStringLiteral("/WindowsRunner"),
        QStringLiteral("org.kde.krunner1"),
        QStringLiteral("Run")
    );
    msg << matchId << QString();
    auto reply = QDBusConnection::sessionBus().call(msg);
    return reply.type() != QDBusMessage::ErrorMessage;
}

void ShellBridge::editDesktopFile(const QString &desktop) {
    if (desktop.isEmpty()) return;
    QProcess::startDetached(QStringLiteral("xdg-open"), {desktop});
}

void ShellBridge::openInDiscover(const QString &desktop) {
    if (desktop.isEmpty()) return;
    QProcess::startDetached(QStringLiteral("plasma-discover"), {QStringLiteral("--app"), desktop});
}

static QString resolveTerminal(); // aşağıda tanımlı

void ShellBridge::openInTerminal(const QString &path) {
    const QString targetDir = files::resolveTerminalDir(path, QDir::homePath());
    // Yol tek argv öğesi: eskiden "cd \"<yol>\"" metni /bin/sh'ta genişliyordu.
    QProcess::startDetached(resolveTerminal(), files::terminalInDirArgs(targetDir), targetDir);
}

QVariantMap ShellBridge::fileProperties(const QString &path) const {
    return files::properties(path);
}

QString ShellBridge::renamePath(const QString &path, const QString &newName) {
    return files::renamePath(path, newName);
}

bool ShellBridge::isArchive(const QString &path) const {
    return files::isArchive(path);
}

void ShellBridge::extractHere(const QString &path) {
    QProcess::startDetached(QStringLiteral("ark"), files::extractArgs(path), QFileInfo(path).absolutePath());
}

void ShellBridge::compressPath(const QString &path) {
    QProcess::startDetached(QStringLiteral("ark"), files::compressArgs(path), QFileInfo(path).absolutePath());
}

QString ShellBridge::openWithApps(const QString &path) const {
    if (!m_desktopAppsLoaded) {
        m_desktopAppsLoaded = true;
        QStringList dirs = QStandardPaths::standardLocations(QStandardPaths::ApplicationsLocation);
        dirs << QStringLiteral("/var/lib/flatpak/exports/share/applications")
             << QDir::homePath() + QStringLiteral("/.local/share/flatpak/exports/share/applications");
        QStringList seen;
        for (const QString &d : dirs) {
            for (const QFileInfo &fi : QDir(d).entryInfoList({QStringLiteral("*.desktop")}, QDir::Files)) {
                if (seen.contains(fi.fileName())) continue; // XDG önceliği: ilk bulunan kazanır
                seen << fi.fileName();
                m_desktopApps << files::parseDesktopFile(fi.absoluteFilePath());
            }
        }
    }
    // Sistem varsayılanı (xdg-mime); kullanıcı eylemiyle tetiklenir, kısa zaman aşımı
    QString defaultId;
    QProcess q;
    q.start(QStringLiteral("xdg-mime"), {QStringLiteral("query"), QStringLiteral("default"),
                                         files::properties(path).value(QStringLiteral("mime")).toString()});
    if (q.waitForFinished(800)) defaultId = QString::fromUtf8(q.readAllStandardOutput()).trimmed();
    else q.kill();
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(
        files::openWithApps(path, m_desktopApps, defaultId))).toJson(QJsonDocument::Compact));
}

void ShellBridge::openWith(const QString &path, const QString &desktopFile) {
    if (path.isEmpty() || desktopFile.isEmpty()) return;
    // gio launch .desktop Exec alan kodlarını (%f/%u) doğru genişletir; kendi scope'unda başlar
    QProcess::startDetached(QStringLiteral("systemd-run"), {
        QStringLiteral("--user"), QStringLiteral("--scope"), QStringLiteral("--quiet"),
        QStringLiteral("gio"), QStringLiteral("launch"), desktopFile, path});
}

void ShellBridge::copyFileToClipboard(const QString &path) {
    const QUrl url = QUrl::fromLocalFile(QFileInfo(path).absoluteFilePath());
    auto *mime = new QMimeData;
    mime->setUrls({url});
    mime->setData(QStringLiteral("x-special/gnome-copied-files"), QByteArray("copy\n") + url.toEncoded());
    mime->setText(QFileInfo(path).absoluteFilePath());
    QGuiApplication::clipboard()->setMimeData(mime); // Dolphin'e "yapıştır" ile dosya kopyalanır
}

bool ShellBridge::isAutostart(const QString &desktopFile) const {
    return files::isAutostart(desktopFile);
}

bool ShellBridge::setAutostart(const QString &desktopFile, bool enabled) {
    return files::setAutostart(desktopFile, enabled);
}

bool ShellBridge::canUninstall(const QString &desktopFile) const {
    // Menü açılışında pacman sorgusu yapmamak için yola göre karar; sahip tıklamada çözülür
    return desktopFile.contains(QLatin1String("/flatpak/exports/share/applications/"))
        || desktopFile.startsWith(QLatin1String("/usr/"));
}

void ShellBridge::uninstallApp(const QString &desktopFile) {
    const QString cmd = files::uninstallCommand(desktopFile, [](const QString &file) {
        QProcess p;
        p.start(QStringLiteral("pacman"), {QStringLiteral("-Qqo"), file});
        if (!p.waitForFinished(3000)) { p.kill(); return QString(); }
        return p.exitCode() == 0 ? QString::fromUtf8(p.readAllStandardOutput()).trimmed() : QString();
    });
    if (cmd.isEmpty()) {
        QProcess::startDetached(QStringLiteral("notify-send"), {QStringLiteral("-a"), QStringLiteral("RavenSpot"),
            QStringLiteral("-i"), QStringLiteral("dialog-information"),
            QStringLiteral("Cannot uninstall"), QStringLiteral("No package owns ") + QFileInfo(desktopFile).fileName()});
        return;
    }
    // Komut geçmişine yazma (">" önerilerinde "kaldır" tekrar çıkmasın); paket yöneticisi onay sorar
    QProcess::startDetached(resolveTerminal(), cmd::terminalArgs(cmd), QDir::homePath());
}

static QString resolveTerminal() {
    QString term = QString::fromUtf8(qgetenv("TERMINAL"));
    if (term.isEmpty()) {
        const QStringList candidates = {
            QStringLiteral("konsole"), QStringLiteral("kitty"), QStringLiteral("alacritty"),
            QStringLiteral("foot"), QStringLiteral("wezterm"), QStringLiteral("xterm")
        };
        for (const auto &c : candidates) {
            if (!QStandardPaths::findExecutable(c).isEmpty()) return c;
        }
    }
    return term.isEmpty() ? QStringLiteral("xterm") : term;
}

QVariantMap ShellBridge::analyzeCommand(const QString &text) const {
    return cmd::analyze(text, [this](const QString &tok) {
        auto it = m_execCache.constFind(tok);
        if (it != m_execCache.constEnd()) return it.value();
        const bool found = !QStandardPaths::findExecutable(tok).isEmpty();
        m_execCache.insert(tok, found);
        return found;
    });
}

void ShellBridge::runCommandInTerminal(const QString &command) {
    if (command.trimmed().isEmpty()) return;
    // Komut tek argv öğesi olarak bash'e gider: RavenSpot hiçbir şeyi genişletmez.
    QProcess::startDetached(resolveTerminal(), cmd::terminalArgs(command), QDir::homePath());
    m_commandHistory->add(command);
}

bool ShellBridge::runCommandInline(const QString &command) {
    if (command.trimmed().isEmpty()) return false;
    if (cmd::needsTerminal(command)) {
        runCommandInTerminal(command); // sudo / etkileşimli program: terminal gerekir
        return false;
    }
    if (!m_commandRunner->start(command)) return false;
    m_commandHistory->add(command);
    return true;
}

void ShellBridge::stopInlineCommand() {
    m_commandRunner->stop();
}

QStringList ShellBridge::commandHistory(const QString &query) const {
    return query.trimmed().isEmpty() ? m_commandHistory->matching(QString(), 10)
                                     : m_commandHistory->matching(query, 5);
}

QObject *ShellBridge::runner() const {
    return m_commandRunner;
}

void ShellBridge::runInTerminal(const QString &desktopOrCmd) {
    if (desktopOrCmd.trimmed().isEmpty()) return;

    QString term = QString::fromUtf8(qgetenv("TERMINAL"));
    if (term.isEmpty()) {
        const QStringList candidates = {
            QStringLiteral("konsole"),
            QStringLiteral("kitty"),
            QStringLiteral("alacritty"),
            QStringLiteral("foot"),
            QStringLiteral("wezterm"),
            QStringLiteral("xterm")
        };
        for (const auto &c : candidates) {
            if (!QStandardPaths::findExecutable(c).isEmpty()) {
                term = c;
                break;
            }
        }
    }
    if (term.isEmpty()) term = QStringLiteral("xterm");

    QProcess::startDetached(term, {QStringLiteral("-e"), QStringLiteral("/bin/sh"), QStringLiteral("-c"), desktopOrCmd});
}

void ShellBridge::runDetached(const QString &command) {
    if (command.trimmed().isEmpty()) return;
    QProcess::startDetached(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), command});
}

void ShellBridge::executeCommand(const QString &cmdStr, bool inTerminal) {
    if (cmdStr.trimmed().isEmpty()) return;
    if (inTerminal) {
        runInTerminal(cmdStr);
    } else {
        runDetached(cmdStr);
    }
}

QString ShellBridge::bash(const QString &script) {
    if (script.trimmed().isEmpty()) return QString();

    QProcess proc;
    proc.start(QStringLiteral("/bin/bash"), {QStringLiteral("-c"), script});
    if (proc.waitForFinished(1500)) {
        return QString::fromUtf8(proc.readAllStandardOutput());
    }
    proc.kill();
    return QString();
}

bool ShellBridge::isCommandAvailable(const QString &command) const {
    const QString cmd = command.trimmed();
    if (cmd.isEmpty()) return false;
    if (cmd.startsWith(QLatin1Char('/')) || cmd.startsWith(QLatin1String("~/"))) {
        QString expanded = cmd;
        if (expanded.startsWith(QLatin1String("~/"))) {
            expanded = QDir::homePath() + expanded.mid(1);
        }
        return QFile::exists(expanded);
    }
    return !QStandardPaths::findExecutable(cmd).isEmpty();
}

QString ShellBridge::detectGpuVendor() const {
    QDir driDir(QStringLiteral("/sys/class/drm"));
    const QStringList cards = driDir.entryList({QStringLiteral("card*")}, QDir::Dirs | QDir::NoDotAndDotDot);
    for (const auto &c : cards) {
        if (c.contains(QLatin1Char('-'))) continue;
        QFile vendorFile(QStringLiteral("/sys/class/drm/%1/device/vendor").arg(c));
        if (vendorFile.open(QIODevice::ReadOnly)) {
            const QString v = QString::fromUtf8(vendorFile.readAll()).trimmed().toLower();
            if (v == QStringLiteral("0x1002")) return QStringLiteral("amd");
            if (v == QStringLiteral("0x10de")) return QStringLiteral("nvidia");
            if (v == QStringLiteral("0x8086")) return QStringLiteral("intel");
        }
    }
    if (!QStandardPaths::findExecutable(QStringLiteral("nvidia-smi")).isEmpty()) {
        return QStringLiteral("nvidia");
    }
    return QStringLiteral("amd");
}

QString ShellBridge::getNashiPath() const {
    const QString inPath = QStandardPaths::findExecutable(QStringLiteral("nashi"));
    if (!inPath.isEmpty()) return inPath;

    const QString localBin = QDir::homePath() + QStringLiteral("/.local/bin/nashi");
    if (QFile::exists(localBin)) return localBin;

    const QString localShare = QDir::homePath() + QStringLiteral("/.local/share/nashi/nashi");
    if (QFile::exists(localShare)) return localShare;

    const QString desktopPath = QStringLiteral("/home/dokuro/Masaüstü/orkunprogram/nashi-linux/nashi");
    if (QFile::exists(desktopPath)) return desktopPath;

    return QString();
}

void ShellBridge::installPackage(const QString &packageName, const QString &customCommand) {
    if (packageName == QStringLiteral("nashi") || packageName == QStringLiteral("nashi-app") || customCommand == QStringLiteral("install-nashi")) {
        installNashi();
        return;
    }

    QString cmd = customCommand.trimmed();
    if (cmd.isEmpty()) {
        cmd = QStringLiteral("sudo pacman -S --noconfirm %1 || yay -S --noconfirm %1").arg(packageName);
    }

    const QString script = QStringLiteral("%1; echo; echo 'Kurulum tamamlandı. Kapatmak için Enter tuşuna basın...'; read -r _").arg(cmd);
    runInTerminal(script);
}

void ShellBridge::installNashi() {
    const QString script = QStringLiteral(
        "echo '=== Nashi Kurulumu Başlatılıyor (GitHub: cdokuro/nashi-app) ==='; "
        "mkdir -p ~/.local/share && cd ~/.local/share && "
        "if [ -d nashi/.git ]; then "
        "  echo 'Mevcut kopya güncelleniyor...'; cd nashi && git pull; "
        "else "
        "  echo 'GitHub deposu klonlanıyor...'; rm -rf nashi && git clone https://github.com/cdokuro/nashi-app.git nashi && cd nashi; "
        "fi && "
        "chmod +x nashi && "
        "mkdir -p ~/.local/bin && ln -sf ~/.local/share/nashi/nashi ~/.local/bin/nashi && "
        "echo 'Nashi başarıyla kuruldu (~/.local/bin/nashi)!'; "
        "notify-send 'Nashi' 'Kurulum tamamlandı ve menüye bağlandı!' 2>/dev/null || true; "
        "echo; echo 'Devam etmek için Enter tuşuna basın...'; read -r _"
    );
    runInTerminal(script);
}

// ── 6. Power & System Actions ──────────────────────────────

void ShellBridge::powerOff() {
    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.Shutdown"),
        QStringLiteral("/Shutdown"),
        QStringLiteral("org.kde.Shutdown"),
        QStringLiteral("logoutAndShutdown")
    );
    QDBusReply<void> reply = QDBusConnection::sessionBus().call(msg);
    if (!reply.isValid()) {
        QProcess::startDetached(QStringLiteral("systemctl"), {QStringLiteral("poweroff")});
    }
}

void ShellBridge::rebootSystem() {
    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.Shutdown"),
        QStringLiteral("/Shutdown"),
        QStringLiteral("org.kde.Shutdown"),
        QStringLiteral("logoutAndReboot")
    );
    QDBusReply<void> reply = QDBusConnection::sessionBus().call(msg);
    if (!reply.isValid()) {
        QProcess::startDetached(QStringLiteral("systemctl"), {QStringLiteral("reboot")});
    }
}

void ShellBridge::rebootToBios() {
    QProcess::startDetached(QStringLiteral("systemctl"), {QStringLiteral("reboot"), QStringLiteral("--firmware-setup")});
}

void ShellBridge::lockScreen() {
    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("/ScreenSaver"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("Lock")
    );
    QDBusReply<void> reply = QDBusConnection::sessionBus().call(msg);
    if (!reply.isValid()) {
        QProcess::startDetached(QStringLiteral("loginctl"), {QStringLiteral("lock-session")});
    }
}

void ShellBridge::suspendSystem() {
    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.PowerManagement"),
        QStringLiteral("/org/freedesktop/PowerManagement"),
        QStringLiteral("org.freedesktop.PowerManagement"),
        QStringLiteral("Suspend")
    );
    QDBusReply<void> reply = QDBusConnection::sessionBus().call(msg);
    if (!reply.isValid()) {
        QProcess::startDetached(QStringLiteral("systemctl"), {QStringLiteral("suspend")});
    }
}

void ShellBridge::logoutUser() {
    // org.kde.Shutdown.logout() argümansızdır. Eskiden (1,2,2) gönderiliyordu:
    // imza eşleşmediği için "No such method" dönüyor ve oturum
    // `loginctl terminate-session` ile kaydedilmeden, uygulamalar kapanmadan
    // öldürülüyordu. Bu çağrı oturumu düzgün kapatır (ayarlıysa kaydeder).
    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.Shutdown"),
        QStringLiteral("/Shutdown"),
        QStringLiteral("org.kde.Shutdown"),
        QStringLiteral("logout")
    );
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [](QDBusPendingCallWatcher *w) {
        if (w->isError()) {
            qWarning() << "logout failed:" << w->error().message() << "- falling back to KDE logout prompt";
            // Asla sert sonlandırma yapma: KDE'nin onay penceresini göster.
            QDBusConnection::sessionBus().asyncCall(QDBusMessage::createMethodCall(
                QStringLiteral("org.kde.LogoutPrompt"), QStringLiteral("/LogoutPrompt"),
                QStringLiteral("org.kde.LogoutPrompt"), QStringLiteral("promptLogout")));
        }
        w->deleteLater();
    });
}

void ShellBridge::saveSession() {
    // KDE "Save Session": açık uygulamaları kaydeder; oturum açılışında
    // "Restore manually saved session" (ksmserverrc loginMode=restoreSavedSession)
    // ile geri yüklenir. İstemciler tek tek kaydettiği için async çağrılır.
    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.ksmserver"),
        QStringLiteral("/KSMServer"),
        QStringLiteral("org.kde.KSMServerInterface"),
        QStringLiteral("saveCurrentSession")
    );
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(msg, 30000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [](QDBusPendingCallWatcher *w) {
        const bool ok = !w->isError();
        if (!ok) qWarning() << "saveCurrentSession failed:" << w->error().message();
        QProcess::startDetached(QStringLiteral("notify-send"), {
            QStringLiteral("-a"), QStringLiteral("RavenSpot"),
            QStringLiteral("-i"), ok ? QStringLiteral("document-save") : QStringLiteral("dialog-error"),
            ok ? QStringLiteral("Session saved") : QStringLiteral("Session could not be saved"),
            ok ? QStringLiteral("Open apps will be restored at next login.") : w->error().message()
        });
        w->deleteLater();
    });
}

void ShellBridge::restartPlasma() {
    QProcess::startDetached(QStringLiteral("/bin/sh"), {
        QStringLiteral("-c"),
        QStringLiteral("systemctl --user restart plasma-plasmashell.service || (kquitapp6 plasmashell || killall plasmashell; kstart plasmashell)")
    });
}

QString ShellBridge::listPowerProfiles() const {
    QJsonArray arr;
    auto addProfile = [&arr, this](const QString &val, const QString &label) {
        QJsonObject obj;
        obj[QStringLiteral("value")] = val;
        obj[QStringLiteral("label")] = label;
        obj[QStringLiteral("current")] = (val == m_powerProfile);
        arr.append(obj);
    };

    addProfile(QStringLiteral("power-saver"), QStringLiteral("Power Saver"));
    addProfile(QStringLiteral("balanced"), QStringLiteral("Balanced"));
    addProfile(QStringLiteral("performance"), QStringLiteral("Performance"));

    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

void ShellBridge::applyPowerProfile(const QString &profile) {
    setPowerProfile(profile);
}

QString ShellBridge::getPowerProfile() const {
    return m_powerProfile;
}

bool ShellBridge::setPowerProfile(const QString &profile) {
    if (profile != QStringLiteral("power-saver") &&
        profile != QStringLiteral("balanced") &&
        profile != QStringLiteral("performance")) {
        return false;
    }

    m_powerProfile = profile;

    auto msg = QDBusMessage::createMethodCall(
        QStringLiteral("net.hadess.PowerProfiles"),
        QStringLiteral("/net/hadess/PowerProfiles"),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("Set")
    );
    msg << QStringLiteral("net.hadess.PowerProfiles")
        << QStringLiteral("ActiveProfile")
        << QVariant::fromValue(QDBusVariant(profile));
    QDBusReply<void> reply = QDBusConnection::systemBus().call(msg);
    if (!reply.isValid()) {
        QProcess::startDetached(QStringLiteral("powerprofilesctl"), {QStringLiteral("set"), profile});
    }

    emit powerProfileChanged(m_powerProfile);
    return true;
}

bool ShellBridge::isSleepInhibited() const {
    return (m_sleepInhibitCookie != 0) || m_sleepInhibited;
}

bool ShellBridge::setSleepInhibited(bool inhibit) {
    if (inhibit) {
        if (m_sleepInhibitCookie != 0) return true;

        auto msg = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
            QStringLiteral("/org/freedesktop/PowerManagement/Inhibit"),
            QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
            QStringLiteral("Inhibit")
        );
        msg << QStringLiteral("RavenSpot") << QStringLiteral("Manually Block Sleep and Screen Locking");
        QDBusReply<uint> reply = QDBusConnection::sessionBus().call(msg);
        if (reply.isValid() && reply.value() != 0) {
            m_sleepInhibitCookie = reply.value();
            m_sleepInhibited = true;
            emit sleepInhibitedChanged(true);
            return true;
        }
        return false;
    } else {
        if (m_sleepInhibitCookie == 0) return true;

        auto msg = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
            QStringLiteral("/org/freedesktop/PowerManagement/Inhibit"),
            QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
            QStringLiteral("UnInhibit")
        );
        msg << m_sleepInhibitCookie;
        QDBusConnection::sessionBus().call(msg);
        m_sleepInhibitCookie = 0;
        m_sleepInhibited = false;
        emit sleepInhibitedChanged(false);
        return true;
    }
}

// ── 7. Clipboard & Process Management ──────────────────────

static QString clipEntriesJson(const QList<ClipEntry> &entries) {
    QJsonArray arr;
    for (const ClipEntry &e : entries) {
        QString label = e.text.trimmed().section(QLatin1Char('\n'), 0, 0).simplified();
        if (label.size() > 90) label = label.left(89) + QChar(0x2026);
        arr.append(QJsonObject{{QStringLiteral("label"), label}, {QStringLiteral("value"), e.text},
                               {QStringLiteral("truncated"), e.truncated}});
    }
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

QString ShellBridge::listClipboard() const {
    return clipEntriesJson(m_clipHistory->entries());
}

QString ShellBridge::clipboardMatching(const QString &query) const {
    return clipEntriesJson(m_clipHistory->matching(query, 15));
}

QString ShellBridge::recentFiles(const QString &query) const {
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(
        pc::recentFiles(pc::defaultXbelPath(), query))).toJson(QJsonDocument::Compact));
}

QString ShellBridge::searchEmoji(const QString &query) const {
    if (!m_emoji.isLoaded()) m_emoji.load(m_assetsDir + QStringLiteral("/emoji.json"));
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(m_emoji.search(query, 20)))
                                 .toJson(QJsonDocument::Compact));
}

void ShellBridge::setClipboard(const QString &text) {
    copyToClipboard(text);
}

void ShellBridge::copyToClipboard(const QString &text) {
    QString sanitized = text;
    sanitized.remove(QChar(0));
    if (auto *cb = QGuiApplication::clipboard()) {
        cb->setText(sanitized);
    }
}

QString ShellBridge::listProcesses(const QString &query) const {
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(
        pc::listProcesses(query, QStringLiteral("/proc"), ::getuid()))).toJson(QJsonDocument::Compact));
}

bool ShellBridge::forceKillProcess(const QString &pid) {
    bool ok = false;
    const int p = pid.trimmed().toInt(&ok);
    if (!ok || p <= 1) return false;
    QProcess::startDetached(QStringLiteral("kill"), {QStringLiteral("-9"), QString::number(p)});
    return true;
}

bool ShellBridge::killProcess(const QString &pid) {
    if (pid.trimmed().isEmpty()) return false;
    bool ok = false;
    int p = pid.toInt(&ok);
    if (!ok || p <= 1) return false;
    QProcess::startDetached(QStringLiteral("kill"), {QStringLiteral("-15"), QString::number(p)});
    return true;
}

// ── 8. Telemetry & Updates ─────────────────────────────────

QVariantMap ShellBridge::getSysMonitorInfo() const {
    QVariantMap map;
    map[QStringLiteral("ram_text")] = QStringLiteral("--");
    map[QStringLiteral("ram_pct")] = 0;
    map[QStringLiteral("disk_text")] = QStringLiteral("--");
    map[QStringLiteral("disk_pct")] = 0;
    map[QStringLiteral("temp")] = QStringLiteral("--");
    map[QStringLiteral("uptime")] = QStringLiteral("--");

    // RAM calculation via /proc/meminfo
    QFile memFile(QStringLiteral("/proc/meminfo"));
    if (memFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        unsigned long long totalMem = 0;
        unsigned long long availMem = 0;
        while (!memFile.atEnd()) {
            const QByteArray line = memFile.readLine();
            if (line.startsWith("MemTotal:")) {
                const auto parts = line.simplified().split(' ');
                if (parts.size() >= 2) totalMem = parts[1].toULongLong();
            } else if (line.startsWith("MemAvailable:")) {
                const auto parts = line.simplified().split(' ');
                if (parts.size() >= 2) availMem = parts[1].toULongLong();
            }
        }
        memFile.close();
        if (totalMem > 0) {
            const unsigned long long usedMem = totalMem > availMem ? totalMem - availMem : 0;
            const int ramPct = static_cast<int>((usedMem * 100) / totalMem);
            map[QStringLiteral("ram_pct")] = ramPct;
            map[QStringLiteral("ram_text")] = QStringLiteral("%1 / %2 GB")
                .arg(usedMem / (1024.0 * 1024.0), 0, 'f', 1)
                .arg(totalMem / (1024.0 * 1024.0), 0, 'f', 1);
        }
    }

    // Disk calculation via statvfs on "/"
    struct statvfs svfs{};
    if (statvfs("/", &svfs) == 0) {
        const unsigned long long total = svfs.f_blocks * svfs.f_frsize;
        const unsigned long long free = svfs.f_bavail * svfs.f_frsize;
        if (total > 0) {
            const unsigned long long used = total - free;
            const int diskPct = static_cast<int>((used * 100) / total);
            map[QStringLiteral("disk_pct")] = diskPct;
            map[QStringLiteral("disk_text")] = QStringLiteral("%1 / %2 GB")
                .arg(used / (1024.0 * 1024.0 * 1024.0), 0, 'f', 0)
                .arg(total / (1024.0 * 1024.0 * 1024.0), 0, 'f', 0);
        }
    }

    // Thermal read
    QFile tempFile(QStringLiteral("/sys/class/thermal/thermal_zone0/temp"));
    if (tempFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const int milliC = tempFile.readLine().trimmed().toInt();
        tempFile.close();
        if (milliC > 0) {
            map[QStringLiteral("temp")] = QStringLiteral("%1°C").arg(milliC / 1000);
        }
    }

    // Uptime read
    QFile uptimeFile(QStringLiteral("/proc/uptime"));
    if (uptimeFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const double secs = QString::fromUtf8(uptimeFile.readLine()).section(' ', 0, 0).toDouble();
        uptimeFile.close();
        const int hours = static_cast<int>(secs) / 3600;
        const int mins = (static_cast<int>(secs) % 3600) / 60;
        map[QStringLiteral("uptime")] = QStringLiteral("%1h %2m").arg(hours).arg(mins);
    }

    return map;
}

QVariantMap ShellBridge::getUpdateInfo() const {
    // Yeni RavenSpot sürümü sistem güncellemesinden önce gelir (bridge.py ile aynı alanlar)
    if (m_appUpdateAvailable && !m_appUpdateVersion.isEmpty()) {
        QVariantMap m;
        m[QStringLiteral("has_updates")] = true;
        m[QStringLiteral("count")] = 1;
        m[QStringLiteral("label")] = QStringLiteral("v%1 Yeni").arg(m_appUpdateVersion);
        m[QStringLiteral("app_update")] = true;
        m[QStringLiteral("url")] = m_appUpdateUrl;
        m[QStringLiteral("icon_path")] = QStringLiteral("image://themeicon/system-software-update");
        m[QStringLiteral("tooltip")] = QStringLiteral("RavenSpot v%1 mevcut (mevcut: v%2) — GitHub'da aç").arg(m_appUpdateVersion, version());
        return m;
    }
    const QString stateDir = QDir::homePath() + QStringLiteral("/.local/state/arch-update");
    const QString trayFile = stateDir + QStringLiteral("/tray_icon");
    const QString updatesFile = stateDir + QStringLiteral("/last_updates_check");
    const QString notifFile = QStringLiteral("/run/user/%1/arch-update/notif_param").arg(getuid());

    bool hasUpdates = false;
    int count = 0;
    QString trayVal;

    QFile fTray(trayFile);
    if (fTray.open(QIODevice::ReadOnly | QIODevice::Text)) {
        trayVal = QString::fromUtf8(fTray.readAll()).trimmed();
        fTray.close();
        if (trayVal.contains(QStringLiteral("updates-available"))) {
            hasUpdates = true;
        }
    }

    QFile fUpdates(updatesFile);
    if (fUpdates.open(QIODevice::ReadOnly | QIODevice::Text)) {
        while (!fUpdates.atEnd()) {
            if (!fUpdates.readLine().trimmed().isEmpty()) {
                ++count;
            }
        }
        fUpdates.close();
        if (count > 0) {
            hasUpdates = true;
        }
    } else if (hasUpdates) {
        QFile fNotif(notifFile);
        if (fNotif.open(QIODevice::ReadOnly | QIODevice::Text)) {
            QString c = QString::fromUtf8(fNotif.readAll()).trimmed();
            fNotif.close();
            bool ok = false;
            int n = c.toInt(&ok);
            if (ok && n > 0) count = n;
        }
    }

    QString iconPath;
    QString tooltip;
    if (hasUpdates) {
        QString iconName = trayVal.contains(QStringLiteral("updates-available")) ? trayVal : QStringLiteral("cachy-update_updates-available-blue");
        iconPath = QStringLiteral("/usr/share/icons/hicolor/scalable/apps/%1.svg").arg(iconName);
        if (!QFile::exists(iconPath)) {
            iconPath = QStringLiteral("/usr/share/icons/hicolor/scalable/apps/cachy-update_updates-available-blue.svg");
        }
        QString cntStr = count > 0 ? QStringLiteral(" (%1)").arg(count) : QString();
        tooltip = QStringLiteral("Updates Available%1 — Click to Update").arg(cntStr);
    } else {
        QString iconName = (!trayVal.isEmpty() && !trayVal.contains(QStringLiteral("updates-available"))) ? trayVal : QStringLiteral("cachy-update-blue");
        iconPath = QStringLiteral("/usr/share/icons/hicolor/scalable/apps/%1.svg").arg(iconName);
        if (!QFile::exists(iconPath)) {
            iconPath = QStringLiteral("/usr/share/icons/hicolor/scalable/apps/cachy-update-blue.svg");
        }
        tooltip = QStringLiteral("System Up to Date (CachyOS)");
    }

    QVariantMap map;
    map[QStringLiteral("has_updates")] = hasUpdates;
    map[QStringLiteral("count")] = count;
    map[QStringLiteral("icon_path")] = iconPath;
    map[QStringLiteral("tooltip")] = tooltip;
    return map;
}

void ShellBridge::launchUpdate() {
    if (m_appUpdateAvailable && !m_appUpdateUrl.isEmpty()) {
        QDesktopServices::openUrl(QUrl(m_appUpdateUrl));
        return;
    }
    runInTerminal(QStringLiteral("cachy-update || yay -Syu || sudo pacman -Syu"));
}

void ShellBridge::openSystemMonitor(const QString &section) {
    if (section == QStringLiteral("gpu")) {
        if (!QStandardPaths::findExecutable(QStringLiteral("lact")).isEmpty()) {
            QProcess::startDetached(QStringLiteral("lact"), {});
            return;
        }
    } else if (section == QStringLiteral("cpu")) {
        if (!QStandardPaths::findExecutable(QStringLiteral("cpu-x")).isEmpty()) {
            QProcess::startDetached(QStringLiteral("cpu-x"), {});
            return;
        }
    }

    if (!QStandardPaths::findExecutable(QStringLiteral("plasma-systemmonitor")).isEmpty()) {
        QProcess::startDetached(QStringLiteral("plasma-systemmonitor"), {});
    } else if (!QStandardPaths::findExecutable(QStringLiteral("btop")).isEmpty()) {
        runInTerminal(QStringLiteral("btop"));
    } else if (!QStandardPaths::findExecutable(QStringLiteral("htop")).isEmpty()) {
        runInTerminal(QStringLiteral("htop"));
    }
}

void ShellBridge::updateTelemetry() {
    // Read /proc/stat for CPU
    QFile statFile(QStringLiteral("/proc/stat"));
    if (statFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QByteArray firstLine = statFile.readLine();
        statFile.close();

        unsigned long long user = 0, nice = 0, sys = 0, idle = 0;
        if (sscanf(firstLine.constData(), "cpu %llu %llu %llu %llu", &user, &nice, &sys, &idle) == 4) {
            if (m_lastTotalUser != 0 || m_lastTotalSys != 0 || m_lastTotalIdle != 0) {
                const unsigned long long diffUser = (user > m_lastTotalUser) ? (user - m_lastTotalUser) : 0;
                const unsigned long long diffNice = (nice > m_lastTotalUserLow) ? (nice - m_lastTotalUserLow) : 0;
                const unsigned long long diffSys = (sys > m_lastTotalSys) ? (sys - m_lastTotalSys) : 0;
                const unsigned long long diffIdle = (idle > m_lastTotalIdle) ? (idle - m_lastTotalIdle) : 0;
                const unsigned long long totalDiff = diffUser + diffNice + diffSys + diffIdle;
                if (totalDiff > 0) {
                    m_lastCpuPercent = static_cast<int>(((diffUser + diffNice + diffSys) * 100) / totalDiff);
                }
            }
            m_lastTotalUser = user;
            m_lastTotalUserLow = nice;
            m_lastTotalSys = sys;
            m_lastTotalIdle = idle;
        }
    }

    // Try reading AMD/Intel GPU busy percent from sysfs
    QFile gpuFile(QStringLiteral("/sys/class/drm/card0/device/gpu_busy_percent"));
    if (gpuFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        m_lastGpuPercent = gpuFile.readLine().trimmed().toInt();
        gpuFile.close();
    }

    const int vol = m_audioEngine ? m_audioEngine->volume() : 10;
    const bool muted = m_audioEngine ? m_audioEngine->isMuted() : false;

    emit statsUpdated(m_lastCpuPercent, m_lastGpuPercent, vol, muted);

    QVariantMap metrics = getSysMonitorInfo();
    metrics[QStringLiteral("cpu")] = m_lastCpuPercent;
    metrics[QStringLiteral("gpu")] = m_lastGpuPercent;
    emit telemetryUpdated(metrics);
}

} // namespace ravenspot
