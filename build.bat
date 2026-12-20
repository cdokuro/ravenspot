@echo off
setlocal enabledelayedexpansion

echo ===================================================
echo        RavenSpot - Windows 11 Build Script
echo ===================================================

python --version >nul 2>&1
if errorlevel 1 (
    echo [HATA] Python bulunamadi! Lutfen Python 3.10+ yukleyin ve PATH'e ekleyin.
    pause
    exit /b 1
)

echo.
echo [1/3] Bagimliliklar kontrol ediliyor ve yukleniyor...
pip install --upgrade pip
pip install -r requirements.txt pyinstaller

echo.
echo [1b/3] LibreHardwareMonitor (CPU/GPU sicaklik ve GPU kullanimi) indiriliyor...
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\fetch_lhm.ps1"
if errorlevel 1 (
    echo [HATA] LibreHardwareMonitor indirilemedi!
    pause
    exit /b 1
)

echo.
echo [2/3] PyInstaller ile RavenSpot.exe derleniyor...
pyinstaller --noconsole --onefile --icon "assets/ravenspot.ico" --name "RavenSpot" ^
    --hidden-import=win_platform ^
    --hidden-import=pycaw ^
    --hidden-import=pycaw.pycaw ^
    --hidden-import=comtypes ^
    --hidden-import=comtypes.stream ^
    --hidden-import=PySide6.QtSvg ^
    --hidden-import=PySide6.QtSvgWidgets ^
    --hidden-import=PySide6.QtNetwork ^
    --hidden-import=PySide6.QtMultimedia ^
    --add-data "Menu.qml;." ^
    --add-data "CommandOutputPanel.qml;." ^
    --add-data "OpenCloseAnimation.qml;." ^
    --add-data "ThemeGlyph.qml;." ^
    --add-data "MenuModel.js;." ^
    --add-data "menu.jsonc;." ^
    --add-data "menu_win.jsonc;." ^
    --add-data "themes.json;." ^
    --add-data "assets;assets" ^
    --add-data "sounds;sounds" ^
    --add-data "icons;icons" ^
    --add-data "lhm;lhm" ^
    --clean ^
    bridge.py

if errorlevel 1 (
    echo.
    echo [HATA] Derleme basarisiz oldu!
    pause
    exit /b 1
)

echo.
echo [3/3] Derleme basariyla tamamlandi!
echo ===================================================
echo Exe konumu: dist\RavenSpot.exe
echo RavenSpot'u baslatmak icin dist\RavenSpot.exe calistirabilirsiniz.
echo Kisayol: Win tusu (tek basina) RavenSpot, Alt+Space Baslat menusu
echo ===================================================
pause
