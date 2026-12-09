"""Havel ML backend helpers.

Installed next to the Havel module as ``_hml_backend.py`` and loaded with
``py.import("_hml_backend")`` so the machine-learning stack is reached from
Havel.

The py.* bridge cannot return a value from ``py.run`` (it compiles with
Py_file_input and discards the result), and ``py.call`` imports a *module*
rather than calling a namespace function. ``py.import`` materializes this
module's public callables as direct fields, so every helper below is callable
from Havel as ``h.load_marian()`` with its return value converted.

Each helper returns a JSON string so Havel's json.parse gets a stable shape.
Missing dependencies report ``{"ok": false, "error": ...}`` rather than
raising, so the Havel side can fall back to its non-ML path.
"""

import json
import os

# ---------------------------------------------------------------------------
# MarianMT translation
# ---------------------------------------------------------------------------

_tok = None
_model = None
_model_name = None


def load_marian():
    """Load and warm the MarianMT model. Idempotent."""
    global _tok, _model, _model_name
    if _model is not None:
        return json.dumps({"ok": True, "cached": True})
    try:
        from transformers import MarianMTModel, MarianTokenizer
    except Exception as exc:
        return json.dumps({"ok": False, "error": "import: %s" % exc})
    try:
        _model_name = os.environ.get(
            "HAVEL_TRANSLATE_MODEL", "Helsinki-NLP/opus-mt-zh-en"
        )
        _tok = MarianTokenizer.from_pretrained(_model_name)
        _model = MarianMTModel.from_pretrained(_model_name)
        _model.eval()
        import torch

        enc = _tok("测试", return_tensors="pt", padding=True, truncation=True)
        with torch.no_grad():
            _model.generate(**enc, max_new_tokens=50)
        return json.dumps({"ok": True, "model": _model_name})
    except Exception as exc:
        _tok = None
        _model = None
        return json.dumps({"ok": False, "error": "load: %s" % exc})


def unload_marian():
    """Release the model so a later load re-reads it from disk."""
    global _tok, _model, _model_name
    _tok = None
    _model = None
    _model_name = None
    return json.dumps({"ok": True})


def translate(text):
    """Translate with MarianMT, or None when it is not loaded."""
    if _model is None or _tok is None or text is None:
        return None
    import torch

    enc = _tok(text, return_tensors="pt", padding=True, truncation=True)
    with torch.no_grad():
        ids = _model.generate(
            **enc, max_new_tokens=80, repetition_penalty=1.2, no_repeat_ngram_size=3
        )
    return _tok.decode(ids[0], skip_special_tokens=True)


def backend():
    return "MarianMT" if _model is not None else "unloaded"


# ---------------------------------------------------------------------------
# PaddleOCR
# ---------------------------------------------------------------------------

_engine = None


def load_paddle():
    """Load the shared PP-OCRv6 Chinese engine once."""
    global _engine
    if _engine is not None:
        return json.dumps({"ok": True, "cached": True})
    try:
        import paddleocr
    except Exception as exc:
        return json.dumps({"ok": False, "error": "import: %s" % exc})
    try:
        # The source app pins these before importing paddleocr so the model
        # host check does not run at load time.
        os.environ.setdefault("DISABLE_MODEL_SOURCE_CHECK", "True")
        os.environ.setdefault("PADDLE_PDX_DISABLE_MODEL_SOURCE_CHECK", "True")
        from paddleocr import PaddleOCR

        lang = os.environ.get("HAVEL_OCR_PADDLE_LANG", "ch")
        _engine = PaddleOCR(lang=lang)
        return json.dumps({"ok": True, "lang": lang})
    except Exception as exc:
        _engine = None
        return json.dumps({"ok": False, "error": "load: %s" % exc})


def unload_paddle():
    global _engine
    _engine = None
    return json.dumps({"ok": True})


def ocr_file(png_path, width, height, max_side, min_side):
    """Recognize text in a PNG file. Returns a JSON list of results.

    Havel writes the frame to a temp path and passes it here. The py bridge
    converts strings and lists but has no zero-copy binary path, so the file
    is read on the Python side rather than routed through a Havel string.
    """
    if _engine is None:
        status = json.loads(load_paddle())
        if not status.get("ok"):
            return json.dumps({"ok": False, "error": status.get("error")})
    import numpy as np
    from PIL import Image

    img = Image.open(png_path).convert("RGB")
    arr = np.array(img)
    side = max(width, height)
    # Same resolution contract as the source app: cap long sides and expand
    # short ones so dialogue crops stay above the recognition floor.
    if side > max_side and side > 0:
        k = float(max_side) / float(side)
        import cv2

        arr = cv2.resize(
            arr, (max(1, int(width * k)), max(1, int(height * k))),
            interpolation=cv2.INTER_AREA,
        )
    elif 0 < side < min_side:
        k = float(min_side) / float(side)
        import cv2

        arr = cv2.resize(
            arr, (max(1, int(width * k)), max(1, int(height * k))),
            interpolation=cv2.INTER_LINEAR,
        )

    result = _engine.predict(arr)
    lines, scores, boxes = [], [], []
    if result:
        page = result[0]
        if isinstance(page, dict):
            for rec in page.get("rec_texts", []) or []:
                lines.append(str(rec))
            for score in page.get("rec_scores", []) or []:
                scores.append(float(score))
            for box in page.get("rec_boxes", []) or []:
                boxes.append([float(v) for v in np.asarray(box).reshape(-1).tolist()])
    return json.dumps(
        {"ok": True, "lines": lines, "scores": scores, "boxes": boxes}
    )


def paddle_backend():
    return "PaddleOCR" if _engine is not None else "unloaded"


# ---------------------------------------------------------------------------
# ChromaDB / sentence-transformers retrieval
# ---------------------------------------------------------------------------

_embedder = None
_client = None
_collection = None


def load_store():
    """Load the embedding model and bind the collection."""
    global _embedder, _client, _collection
    if _collection is not None:
        return json.dumps({"ok": True, "cached": True})
    try:
        from sentence_transformers import SentenceTransformer
        import chromadb
    except Exception as exc:
        return json.dumps({"ok": False, "error": "import: %s" % exc})
    try:
        _embedder = SentenceTransformer(
            os.environ.get(
                "HAVEL_EMBED_MODEL", "paraphrase-multilingual-MiniLM-L12-v2"
            )
        )
        _client = chromadb.Client()
        _collection = _client.get_or_create_collection(
            os.environ.get("HAVEL_CHROMA_COLLECTION", "genshin_vocab")
        )
        return json.dumps({"ok": True})
    except Exception as exc:
        _embedder = None
        _client = None
        _collection = None
        return json.dumps({"ok": False, "error": "load: %s" % exc})


def index_terms(terms):
    """Index vocabulary terms. Skips re-indexing at the same count."""
    if _collection is None:
        status = json.loads(load_store())
        if not status.get("ok"):
            return status
    try:
        if _collection.count() == len(terms):
            return json.dumps({"ok": True, "reindexed": False, "count": len(terms)})
        documents = []
        ids = []
        for i, term in enumerate(terms):
            documents.append(
                "%s %s %s"
                % (
                    term.get("mandarin", ""),
                    term.get("english", ""),
                    term.get("game_definition", ""),
                )
            )
            ids.append("vocab_%d" % i)
        embeddings = _embedder.encode(documents).tolist()
        _collection.add(
            documents=documents,
            embeddings=embeddings,
            ids=ids,
            metadatas=[{"idx": i} for i in range(len(terms))],
        )
        return json.dumps({"ok": True, "reindexed": True, "count": len(terms)})
    except Exception as exc:
        return json.dumps({"ok": False, "error": "index: %s" % exc})


def semantic_search(text, top_k):
    """Return the indices of the nearest terms."""
    if _collection is None or _embedder is None:
        return json.dumps({"ok": False, "error": "store not loaded"})
    try:
        results = _collection.query(
            query_embeddings=_embedder.encode([text]).tolist(), n_results=top_k
        )
        idxs = []
        for metadata in results.get("metadadata") or results.get("metadatas", [[]])[0]:
            if isinstance(metadata, dict) and "idx" in metadata:
                idxs.append(int(metadata["idx"]))
        return json.dumps({"ok": True, "idxs": idxs})
    except Exception as exc:
        return json.dumps({"ok": False, "error": "query: %s" % exc})


def store_backend():
    return "chromadb+sentence-transformers" if _collection is not None else "unloaded"


# ---------------------------------------------------------------------------
# Text to speech
# ---------------------------------------------------------------------------

_engine_tts = None


def load_tts():
    global _engine_tts
    if _engine_tts is not None:
        return json.dumps({"ok": True, "cached": True})
    try:
        import pyttsx3

        _engine_tts = pyttsx3.init()
        return json.dumps(
            {"ok": True, "voices": len(_engine_tts.getProperty("voices"))}
        )
    except Exception as exc:
        _engine_tts = None
        return json.dumps({"ok": False, "error": "load: %s" % exc})


def speak(text, rate, volume):
    if _engine_tts is None:
        status = json.loads(load_tts())
        if not status.get("ok"):
            return status
    try:
        _engine_tts.setProperty("rate", int(rate))
        _engine_tts.setProperty("volume", float(volume))
        _engine_tts.say(text or "")
        _engine_tts.runAndWait()
        return json.dumps({"ok": True})
    except Exception as exc:
        return json.dumps({"ok": False, "error": "speak: %s" % exc})


def stop_tts():
    if _engine_tts is None:
        return json.dumps({"ok": True})
    try:
        _engine_tts.stop()
        return json.dumps({"ok": True})
    except Exception as exc:
        return json.dumps({"ok": False, "error": "stop: %s" % exc})


def tts_voices():
    if _engine_tts is None:
        status = json.loads(load_tts())
        if not status.get("ok"):
            return []
    return [v.id for v in _engine_tts.getProperty("voices")]


def tts_backend():
    return "pyttsx3" if _engine_tts is not None else "unloaded"


# ---------------------------------------------------------------------------
# Traditional to Simplified normalization (opencc)
# ---------------------------------------------------------------------------

_converter = None


def normalize_t2s(text):
    """Convert Traditional Chinese to Simplified for vocabulary lookup."""
    global _converter
    if _converter is None:
        try:
            from opencc import OpenCC

            _converter = OpenCC("t2s")
        except Exception:
            return text
    try:
        return _converter.convert(text)
    except Exception:
        return text


def convert_available():
    try:
        import opencc  # noqa: F401

        return True
    except Exception:
        return False