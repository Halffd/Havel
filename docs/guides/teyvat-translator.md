# Teyvat Translator (Havel port)

Havel port of [kaseyho/TeyvatTranslator](https://github.com/kaseyho/TeyvatTranslator):
real-time Mandarin OCR translation for Genshin Impact, implemented on Havel's
`ui`, `ocr`, `image`, `screenshot` and `window` modules.

## Files

| File | Contents |
|------|----------|
| `modules/app/teyvat_translator.hv` | Application: UI, capture, OCR pipeline, translation, overlay |
| `modules/app/teyvat_vocabulary.hv` | 338 curated Genshin terms, generated from the source `vocabulary.py` |
| `modules/app/image.hv` | Image kernels (grayscale/contrast/resize), optimized for bulk use |
| `modules/std/ocr.hv` | Tesseract wrapper; `lastConfidence()`/`lastWords()` added |

## Run

```bash
/host/havel-3/build-debug/havel run modules/app/teyvat_translator.hv
```

The UI toolkit must be loadable. In a build tree:

```bash
HAVEL_BUILD_DIR=/host/havel-3/build-debug \
HAVEL_TOOLKIT_DIR=/host/havel-3/build-debug/toolkits \
/host/havel-3/build-debug/havel run modules/app/teyvat_translator.hv
```

## Requirements

- Tesseract with Chinese language data (`chi_sim`; `chi_tra` for Traditional)
- Qt or GTK UI toolkit built (`build-debug/toolkits/havel_toolkit_qt.so`)
- X11 session for capture
- Network access for translation (Google Translate endpoint)

## What was ported

- Simplified/Traditional Chinese source selection, with Traditional text
  normalized only for vocabulary lookup (display keeps the captured script)
- Window selection (dropdown + "Find Genshin" auto-detect) and manual screen
  region entry, plus active-window and monitor helpers
- Dialogue-only capture geometry (bottom 22% of the window, 8% side margins)
- OCR preprocessing: downscale to 1280px max side, grayscale, contrast
- Temporal consensus voting across 3 frames, high-confidence fast path,
  800ms text-stability gate (350ms for choice menus)
- Speaker detection, NPC descriptor filtering, Traveller choice-marker layout
- Curated vocabulary matching, fuzzy fallback, exact-term override
- Translation with source-aware cache key, layered source fallback, retry
  backoff, and rejection of invalid/repetitive output
- Pinyin from vocabulary, persistent LRU translation cache (500 entries)
- Per-session diagnostics: `translator.log`, `pipeline-events.jsonl`, PNG captures
- Overlay with speaker/pinyin/Chinese/English/context, copy buttons, opacity
  control, always-on-top, undecorated, top-right positioning

## Not ported (host capability gaps)

- PaddleOCR — Havel's `ocr` module is Tesseract. Recognition accuracy on
  stylized game fonts differs from the source app.
- MarianMT local translation — no neural model runtime on the Havel side;
  translation uses the Google Translate endpoint, so the app is not offline.
- ChromaDB/sentence-transformers retrieval — vocabulary lookup is substring +
  character-similarity, no embeddings.
- `pyttsx3` TTS — not exposed by any Havel module (and the source UI always
  runs with it disabled).
- Drag-to-draw region selection — the Havel UI wrapper exposes no mouse
  position events, so region entry is numeric. `scripts/tests/mod/` has the
  equivalent X11 capture tests.

## Known limitations

- Preprocessing is a per-pixel FFI loop (~3s for a 450x100 frame). The hot
  kernels were optimized word-wise (8 FFI calls/px -> 2), a 4x speedup, but
  real-time 10fps needs these kernels in C++. Measured on the interpreter;
  see `docs/known-issues/ui-backend-reinit-corrupts-module-binding.md` for a
  separate UI module defect found while verifying this port.
