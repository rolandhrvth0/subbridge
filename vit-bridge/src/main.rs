//! vit-bridge — SubBridge's VI Translator mode (AGPL-3.0-only, like VI Translator's core it runs).
//! Copyright (C) 2026 Roland Horváth; uses VI Translator (C) its authors, https://github.com/vi-translator.
//!
//! Runs VI Translator's core exactly as the desktop app's reading loop does (main.rs `ocr_loop`):
//! the same config, translation memory, reviewed-translation downloads (sync), Tesseract + PaddleOCR
//! readers and the engine's reader/translator/presenter threads. The only difference: the picture
//! comes from SubBridge through shared memory instead of the desktop's own capture, and the overlays
//! are drawn by the core's own TV page (served here; SubBridge shows it over its Game View).
//!
//! Frames: a file (default /dev/shm/sb-vit.frame) = 64-byte header + two RGBA slots.
//!   header: magic u32 "SBV1", active slot u32, seq u64, w u32, h u32 (little endian)
//! Out (stdout): one JSON object per line: {"event": name, "payload": ...}.
//! In (stdin): "quit".

mod ocr_paddle;
mod ocr_tesseract;

use std::io::{BufRead, Write};
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use anyhow::Result;
use vi_translator_core::config::Config;
use vi_translator_core::engine;
use vi_translator_core::frame::FrameData;
use vi_translator_core::live::Live;
use vi_translator_core::memory::Memory;
use vi_translator_core::ocr::{Ocr, RawWord, TextEngine};
use vi_translator_core::sync::{self, Paths};
use vi_translator_core::tv_server::TvServer;

const MAGIC: u32 = u32::from_le_bytes(*b"SBV1");
const HEADER: usize = 64;

/// Events go out as JSON lines (one writer at a time).
struct StdoutSink(Mutex<std::io::Stdout>);

impl vi_translator_core::Sink for StdoutSink {
    fn emit(&self, event: &str, payload: serde_json::Value) {
        let line = serde_json::json!({ "event": event, "payload": payload }).to_string();
        let mut out = self.0.lock().unwrap();
        let _ = writeln!(out, "{line}");
        let _ = out.flush();
    }
}

struct Tess(ocr_tesseract::Engine);

impl TextEngine for Tess {
    fn read(&self, bgra: &[u8], w: u32, h: u32) -> Result<Vec<RawWord>> {
        self.0.read(bgra, w, h)
    }
    fn max_dim(&self) -> u32 {
        ocr_tesseract::Engine::max_dim()
    }
}

/// The latest frame SubBridge wrote (None before the first, or when the file isn't there).
struct FrameFile {
    path: PathBuf,
    map: Option<memmap2::Mmap>,
}

impl FrameFile {
    fn latest(&mut self) -> Option<(u64, u32, u32, Vec<u8>)> {
        if self.map.as_ref().is_none_or(|m| m.len() < HEADER) {
            let f = std::fs::File::open(&self.path).ok()?;
            self.map = unsafe { memmap2::Mmap::map(&f) }.ok();
        }
        let m = self.map.as_ref()?;
        let u32_at = |o: usize| u32::from_le_bytes(m[o..o + 4].try_into().unwrap());
        let u64_at = |o: usize| u64::from_le_bytes(m[o..o + 8].try_into().unwrap());
        for _ in 0..3 {
            if u32_at(0) != MAGIC {
                return None;
            }
            let (slot, seq, w, h) = (u32_at(4) as usize, u64_at(8), u32_at(16), u32_at(20));
            let size = w as usize * h as usize * 4;
            if w == 0 || h == 0 || slot > 1 {
                return None;
            }
            let slot_len = (m.len() - HEADER) / 2;
            if size > slot_len {
                // (the writer made the file bigger: map it again)
                self.map = None;
                return None;
            }
            let start = HEADER + slot * slot_len;
            let rgba = m[start..start + size].to_vec();
            // (the writer fills the other slot, then flips: a frame is torn only if it flipped twice meanwhile)
            if u64_at(8) <= seq + 1 {
                return Some((seq, w, h, rgba));
            }
        }
        None
    }
}

fn home() -> PathBuf {
    std::env::var_os("HOME").map(PathBuf::from).unwrap_or_else(|| PathBuf::from("."))
}

fn main() -> Result<()> {
    let args: Vec<String> = std::env::args().collect();
    let opt = |name: &str| args.iter().position(|a| a == name).and_then(|i| args.get(i + 1)).cloned();
    // --check-pack FILE GAME LANG VERSION: does a downloaded translation pack open? (prints its line count)
    if let Some(i) = args.iter().position(|a| a == "--check-pack") {
        let a = |k: usize| args.get(i + k).cloned().unwrap_or_default();
        let bytes = std::fs::read(a(1))?;
        return match vi_translator_core::sync::open_pack(&bytes, &a(2), &a(3), &a(4)) {
            Some(entries) => { println!("ok {}", entries.len()); Ok(()) }
            None => { println!("bad"); std::process::exit(1) }
        };
    }
    let data = opt("--data").map(PathBuf::from).unwrap_or_else(|| home().join(".local/share/subbridge/vit"));
    let db = opt("--db").map(PathBuf::from).unwrap_or_else(|| data.join("translation-db"));
    let frames = opt("--frames").map(PathBuf::from).unwrap_or_else(|| PathBuf::from("/dev/shm/sb-vit.frame"));
    let port: u16 = opt("--port").and_then(|p| p.parse().ok()).unwrap_or(8793);
    std::fs::create_dir_all(&data)?;
    std::fs::create_dir_all(&db)?;
    let paths = Paths { config: data.join("config.json"), data: data.clone(), db: db.clone() };

    // the settings, as the desktop loads them (main.rs)
    let mut loaded = Config::load(&paths.config);
    loaded.debug_save_frames = false;
    let mut save_now = std::mem::take(&mut loaded.defaults_moved);
    if loaded.install_id.is_empty() {
        loaded.install_id = uuid::Uuid::new_v4().to_string();
        save_now = true;
    }
    if save_now {
        let _ = loaded.save(&paths.config);
    }
    let cfg = Arc::new(Mutex::new(loaded));
    let memory = Arc::new(Mutex::new(Memory::load(db.clone(), &cfg.lock().unwrap().target_lang)));
    let live = Arc::new(Live::default());
    live.tvs.load(data.join("tvs.json"));
    let sink: Arc<dyn vi_translator_core::Sink> = Arc::new(StdoutSink(Mutex::new(std::io::stdout())));

    // the reviewed translations and layout updates (vitranslator.app), as the desktop
    {
        let (k, c, m, p) = (sink.clone(), cfg.clone(), memory.clone(), paths.clone());
        std::thread::spawn(move || sync::run(k, c, m, p));
    }

    // the core's TV page: draws the overlays exactly as the desktop/TVs do (transparent background)
    let server = TvServer::start(port, cfg.clone(), live.clone(), None)?;
    sink.emit("viewer", serde_json::json!({ "url": format!("http://127.0.0.1:{}/tv?t={}", server.port, live.tvs.local_key()), "port": server.port }));

    // "quit" on stdin (or stdin closed: SubBridge went away) ends the bridge
    std::thread::spawn(|| {
        let stdin = std::io::stdin();
        for line in stdin.lock().lines() {
            match line {
                Ok(l) if l.trim() == "quit" => std::process::exit(0),
                Ok(_) => {}
                Err(_) => std::process::exit(0),
            }
        }
        std::process::exit(0);
    });

    // the reading, as the desktop's ocr_loop
    let status_sink = sink.clone();
    ocr_paddle::start(data.join("ocr-models").join("pp-ocrv6-medium"), move |m| status_sink.emit("status-msg", serde_json::Value::String(m)));
    let ocr = Ocr::with_engine(Box::new(Tess(ocr_tesseract::Engine::new()?))).with_pages_where_asked(Box::new(ocr_paddle::Engine));
    let ctx = engine::Context { cfg: cfg.clone(), live: live.clone(), memory: memory.clone(), sink: sink.clone(), paths: paths.clone() };
    let mut reader = engine::start(ctx);
    let mut file = FrameFile { path: frames, map: None };
    let mut last_seq = 0u64;
    let mut last_new = Instant::now() - Duration::from_secs(10);
    let mut current: Option<Arc<FrameData>> = None;
    loop {
        let give_up = Instant::now() + Duration::from_millis(120);
        loop {
            if let Some((seq, w, h, rgba)) = file.latest().filter(|f| f.0 != last_seq) {
                last_seq = seq;
                last_new = Instant::now();
                current = Some(Arc::new(FrameData { w, h, rgba, seq }));
                break;
            }
            if Instant::now() >= give_up {
                break;
            }
            std::thread::sleep(Duration::from_millis(2));
        }
        // (no new picture for 2 s: the source stopped)
        if last_new.elapsed() > Duration::from_secs(2) {
            current = None;
        }
        let step = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| match &current {
            Some(f) => reader.step(engine::Input::Frame(f, &ocr)),
            None => reader.step(engine::Input::Nothing),
        }));
        let wait = step.unwrap_or_else(|_| {
            sink.emit("status-msg", serde_json::Value::String("A reading failed and was skipped.".into()));
            Duration::from_millis(200)
        });
        std::thread::sleep(wait);
    }
}
