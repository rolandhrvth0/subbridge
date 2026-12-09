"""Credits and sources: every open-source project, model, data source, font and picture SubBridge uses.

Shown in Settings -> Credits and sources (and kept in step with THIRD_PARTY_LICENSES.md). Each entry:
(name, url, licence, what it does in Hungarian, in English).
"""
from __future__ import annotations

SOURCE_URL = "https://github.com/rolandhrvth0/subbridge"
LICENCE = "GNU AGPL-3.0-only"

GROUPS: list[tuple[str, str, list[tuple[str, str, str, str, str]]]] = [
    ("Felismerés és fordítás", "Reading and translation", [
        ("VI Translator", "https://github.com/vi-translator/vi-translator-desktop", "AGPL-3.0-only",
         "A VI Translator mód magja: olvasás, fordítómemória, ellenőrzött fordítások, feliratoldal",
         "The core of VI Translator mode: reading, translation memory, reviewed translations, overlay page"),
        ("Tesseract OCR", "https://github.com/tesseract-ocr/tesseract", "Apache-2.0",
         "Szövegfelismerés", "Text recognition"),
        ("PaddleOCR modellek", "https://github.com/PaddlePaddle/PaddleOCR", "Apache-2.0",
         "Pontos felismerés telefonképernyőn, táblákon, menükben", "Accurate reading of phone screens, signs and menus"),
        ("oar-ocr + ONNX Runtime", "https://github.com/GreatV/oar-ocr", "Apache-2.0 / MIT",
         "A PaddleOCR modellek futtatása", "Runs the PaddleOCR models"),
        ("Argos Translate", "https://github.com/argosopentech/argos-translate", "MIT (modellek: CC-BY-4.0)",
         "Offline fordítás, kulcs nélkül", "Offline translation, no key needed"),
        ("CTranslate2", "https://github.com/OpenNMT/CTranslate2", "MIT", "Az offline fordítás motorja",
         "Offline translation runtime"),
        ("OpenCV", "https://opencv.org", "Apache-2.0", "Doboz nélküli feliratok felismerése",
         "Detecting box-less subtitles"),
        ("NooB GPT magyarítás", "https://gep.monster/games/grand-theft-auto-vi", "a szerző engedélyével",
         "A SubBridge ebből a közösségi magyarításból is tanult", "SubBridge also learned from this community translation"),
    ]),
    ("Játéknézet és grafika", "Game View and graphics", [
        ("DLSSNR-AMD", "https://gitlab.com/mochizuki0323/DLSSNR-AMD", "MIT",
         "A DLSS 5 futtatása AMD RX 9000 kártyán (NVIDIA-fájlt nem tartalmaz)",
         "Runs DLSS 5 on AMD RX 9000 cards (contains no NVIDIA files)"),
        ("AMD FidelityFX CAS", "https://github.com/GPUOpen-Effects/FidelityFX-CAS", "MIT",
         "Az élesítés módszere", "The sharpening method"),
        ("lsfg-vk", "https://lsfg-vk.dev", "saját licenc (külön telepítve, nem része a SubBridge-nek)",
         "Frame generation Linuxon (ha telepítve van)", "Frame generation on Linux (when installed)"),
        ("FreeType", "https://freetype.org", "FreeType License",
         "Szövegrajzolás a Játéknézet állapotpaneljén", "Text in the Game View status panel"),
        ("Vulkan", "https://www.vulkan.org", "Apache-2.0 (fejlécek)", "GPU-s képfeldolgozás", "GPU picture processing"),
    ]),
    ("Alkalmazás", "Application", [
        ("Qt 6 / PySide6", "https://www.qt.io/qt-for-python", "LGPL-3.0", "Felület és videóbemenet",
         "Interface and video input"),
        ("FFmpeg", "https://ffmpeg.org", "LGPL-2.1+", "Videódekódolás", "Video decoding"),
        ("Python", "https://www.python.org", "PSF-2.0", "Futtatókörnyezet", "Runtime"),
        ("aiohttp", "https://github.com/aio-libs/aiohttp", "Apache-2.0", "A telefonos oldal szervere",
         "Server for the phone page"),
        ("NumPy · Pillow · qrcode · cryptography · zeroconf · python-xlib", "https://pypi.org",
         "BSD / HPND / Apache-2.0 / LGPL-2.1+", "Képfeldolgozás, párosító QR-kód, HTTPS, hálózat",
         "Image processing, pairing QR code, HTTPS, networking"),
        ("Android: Jetpack Compose · OkHttp · ZXing", "https://developer.android.com/jetpack/androidx", "Apache-2.0",
         "Az Android alkalmazás", "The Android app"),
    ]),
    ("Betűtípusok, képek, adatok", "Fonts, pictures, data", [
        ("Inter", "https://rsms.me/inter/", "SIL OFL 1.1", "A felület betűtípusa", "Interface font"),
        ("Figtree", "https://github.com/erikdkennedy/figtree", "SIL OFL 1.1", "A feliratok betűtípusa",
         "Subtitle font"),
        ("SCOWL szólista", "http://wordlist.aspell.net", "SCOWL", "HUD-szövegek kiszűrése", "Filtering HUD text"),
        ("Miami fotó (Pexels)", "https://www.pexels.com/photo/skyscrapers-overlooking-sea-15312055/", "Pexels License",
         "Háttérkép", "Background picture"),
        ("vitranslator.app", "https://vitranslator.app", "a VI Translator adatai",
         "Ellenőrzött fordítások és játékadatok, futás közben letöltve (a SubBridge nem terjeszti őket)",
         "Reviewed translations and game data, downloaded at run time (not redistributed by SubBridge)"),
    ]),
]
