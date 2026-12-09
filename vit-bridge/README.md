# vit-bridge

SubBridge's VI Translator mode. It runs [VI Translator](https://github.com/vi-translator/vi-translator-desktop)'s
open-source core (reading loop, translation memory, the reviewed translations it downloads from
vitranslator.app, its TV/overlay page) on the pictures SubBridge takes from the capture card.

- Pictures come in through a shared-memory file (64-byte header + two RGBA slots), events go out as JSON lines.
- `src/ocr_paddle.rs` and `src/ocr_tesseract.rs` are VI Translator's desktop readers, unchanged apart from comments.
- Licence: AGPL-3.0-only, like VI Translator (and SubBridge 2.0). The reviewed translations are VI Translator's
  data, downloaded by the core from vitranslator.app at run time; SubBridge does not redistribute them.

Build: `cargo build --release` (needs libtesseract + leptonica development packages on Linux).
