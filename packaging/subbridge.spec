# PyInstaller spec – builds a one-folder app (Linux and Windows).
#   pyinstaller packaging/subbridge.spec --noconfirm
# Optional: put a tessdata/ folder (eng.traineddata) and, on Windows, a tesseract/ folder
# (tesseract.exe + DLLs) into packaging/bundle/ before building; they are shipped next to the app.
import os
import sys
from pathlib import Path

ROOT = Path(SPECPATH).parent
PKG = ROOT / "subbridge"
BUNDLE_DIR = ROOT / "packaging" / "bundle"
win = sys.platform == "win32"
mac = sys.platform == "darwin"
vit = sys.platform.startswith("linux") and (ROOT / "packaging" / "vit" / "vit-bridge").exists()

datas = [
    (str(PKG / "server" / "web"), "subbridge/server/web"),
    (str(PKG / "assets"), "subbridge/assets"),
    (str(PKG / "gui" / "gameview_gpu.qml"), "subbridge/gui"),
    (str(PKG / "gui" / "shaders"), "subbridge/gui/shaders"),
]
if sys.platform.startswith("linux") and (ROOT / "packaging" / "nr" / "sb-nrview").exists():
    # DLSS 5 / Vulkan Game View worker (DLSSNR-AMD runtime, MIT) – no NVIDIA files; the user loads their own DLL
    datas.append((str(ROOT / "packaging" / "nr"), "subbridge/nr"))
if sys.platform.startswith("linux") and (ROOT / "packaging" / "vit" / "vit-bridge").exists():
    # VI Translator mode (vit-bridge: VI Translator's core, AGPL-3.0-only; source in vit-bridge/)
    datas.append((str(ROOT / "packaging" / "vit"), "subbridge/vit"))
if (BUNDLE_DIR / "tessdata").exists():
    datas.append((str(BUNDLE_DIR / "tessdata"), "subbridge/tessdata"))
if win and (BUNDLE_DIR / "tesseract").exists():
    datas.append((str(BUNDLE_DIR / "tesseract"), "tesseract"))

hidden = ["PySide6.QtNetwork", "PySide6.QtMultimedia", "PySide6.QtMultimediaWidgets", "PySide6.QtSvg",
          "subbridge.capture.windows" if win else "subbridge.capture.mss_backend" if mac else "subbridge.capture.x11",
          "aiohttp", "qrcode", "ctranslate2", "sentencepiece", "sacremoses", "subword_nmt", "cv2",
          "subbridge.framegen",
          "subbridge.fgmodes", "subbridge.gui.gameview_gpu", "PySide6.QtQuick", "PySide6.QtQml"]
if win:
    hidden += ["subbridge.ocr.winocr", "winrt.runtime", "winrt.system", "winrt.windows.foundation",
               "winrt.windows.foundation.collections", "winrt.windows.globalization",
               "winrt.windows.graphics.imaging", "winrt.windows.media.ocr", "winrt.windows.storage.streams"]

excludes = ["tkinter", "torch", "PySide6.Qt3DCore",
            "PySide6.QtQuick3D", "PySide6.QtCharts", "PySide6.QtDataVisualization", "PySide6.QtPdf",
            "PySide6.QtBluetooth", "PySide6.QtLocation", "PySide6.QtPositioning", "PySide6.QtSensors",
            "PySide6.QtSerialPort", "PySide6.QtWebSockets", "PySide6.QtDesigner",
            "PySide6.QtQuickWidgets", "rapidocr_onnxruntime", "onnxruntime",
            "matplotlib", "pytest", "IPython"]
if vit:
    # VI Translator mode shows its core's overlay page in a transparent web view
    hidden += ["PySide6.QtWebEngineCore", "PySide6.QtWebEngineWidgets", "PySide6.QtWebChannel"]
else:
    excludes += ["PySide6.QtWebEngineCore", "PySide6.QtWebEngineWidgets"]

a = Analysis([str(ROOT / "packaging" / "entry.py")], pathex=[str(ROOT)], datas=datas, hiddenimports=hidden,
             excludes=excludes, noarchive=False)
# drop Qt parts the app never uses (pulled in by plugins). Keep Qt6Qml/Quick: the FFmpeg media plugin links them.
_DROP = ("Qt6Pdf", "Qt6VirtualKeyboard", "Qt6WlShell", "Qt6EglFS", "Qt6EglFs",
         "libgtk-3", "libgdk-3", "qpdf", "virtualkeyboard", "platforminputcontexts", "libqgtk3",
         "Qt6Designer", "Qt6Test", "Qt6Sql", "Qt6Xml", "egldeviceintegrations", "wayland-decoration",
         "wayland-shell", "wayland-graphics")
a.binaries = [b for b in a.binaries if not any(k.lower() in b[0].lower() for k in _DROP)]
# QML: only what the GPU Game View imports (QtQuick, QtMultimedia and their QtQml base) – not Controls, 3D …
_QML_KEEP = ("QtQuick/", "QtQml/", "QtMultimedia/")


def _qml_ok(dest: str) -> bool:
    d = dest.replace("\\", "/")
    i = d.find("/qml/")
    if i < 0:
        return True
    rest = d[i + 5:]
    if rest.startswith("QtQuick/"):
        return "/" not in rest[len("QtQuick/"):]          # QtQuick itself, not QtQuick/Controls etc.
    return rest.startswith(_QML_KEEP)


a.binaries = [b for b in a.binaries if _qml_ok(b[0])]
a.datas = [d for d in a.datas if _qml_ok(d[0])]
a.datas = [d for d in a.datas if not (d[0].startswith("PySide6/Qt/translations") and "qt_" not in d[0]
                                      and "qtbase_" not in d[0] and "qtmultimedia_" not in d[0])]
pyz = PYZ(a.pure)
icon = str(ROOT / "packaging" / ("subbridge.ico" if win else "subbridge.png"))
exe = EXE(pyz, a.scripts, [], exclude_binaries=True, name="subbridge" if not win else "SubBridge",
          console=False, icon=icon if os.path.exists(icon) else None, upx=False)
coll = COLLECT(exe, a.binaries, a.datas, name="SubBridge", upx=False)
if mac:
    # macOS beta: an .app bundle (packed into a .dmg by the CI). The capture card is a camera to macOS, its sound a
    # microphone, and reading a game window needs screen recording: the system asks for each once.
    app = BUNDLE(coll, name="SubBridge.app", icon=None, bundle_identifier="hu.rolandhrvth.subbridge",
                 info_plist={"CFBundleShortVersionString": "2.0.0", "CFBundleVersion": "2.0.0",
                             "NSHighResolutionCapable": True, "LSMinimumSystemVersion": "12.0",
                             "NSCameraUsageDescription": "SubBridge reads the capture card's picture to translate the subtitles.",
                             "NSMicrophoneUsageDescription": "SubBridge plays the capture card's sound in the Game View.",
                             "NSLocalNetworkUsageDescription": "SubBridge sends the subtitles to your phone on the local network."})
