#!/usr/bin/env python3
"""Download negative sources and turn them into 10 ms uint16 feature mmaps.

Sources / outputs (all under work/features):
    common_voice  40+ h speech   -> speech/{training,validation,testing}
    golos         3 h speech     -> speech/training
    fleurs        1 h eval       -> ambient/{validation_ambient,testing_ambient}
    fma           13 h music     -> noise/{training,validation,testing}
    audioset      1 h ambient    -> noise/training + ambient/{validation,testing}_ambient
    hard          TTS near-miss  -> hard_negatives/{training,validation,testing}

Also prepares the augmentation material in work/background:
    mit_rirs/      273 impulse responses (16 kHz)
    fma_16k/       ~1 h of 16 kHz music chunks
    audioset_16k/  ~1 h of 16 kHz ambient chunks

Everything streams/clips to keep the downloads inside the Stage 2 plan; cache
files are deleted after use.  Re-running skips finished mmaps.

Examples:
    python negatives.py --source rir,background --fma-tracks 60
    python negatives.py --source common_voice
    python negatives.py --source golos,fleurs,fma,audioset,hard
"""

from __future__ import annotations

import argparse
import io
import os
import shutil
import subprocess
import sys
import tarfile
import zipfile
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
WORK = HERE / "work"
CACHE = WORK / "cache"
FEATURES = WORK / "features"
BACKGROUND = WORK / "background"
HF = "https://huggingface.co/datasets"


def _content_length(url: str) -> int:
    out = subprocess.run(["curl", "-sIL", "--max-time", "30", url],
                         capture_output=True, text=True).stdout
    lengths = [int(x.split(":")[-1].strip()) for x in out.splitlines()
               if x.lower().startswith("content-length:")]
    return lengths[-1] if lengths else 0


def ensure(url: str, dest: Path, min_bytes: int = 1000) -> Path:
    """Download via the LFS CDN, in 8 parallel ranges for large files.

    Parallel ranges are needed on this host: a single connection is throttled
    after a short burst, while 8 ranges sustain ~2 MB/s.
    """
    if dest.exists() and dest.stat().st_size >= min_bytes:
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    if "?" not in url:
        url += "?download=true"
    if dest.exists():
        dest.unlink()
    size = _content_length(url)
    print(f"  download {url} ({size/1e6:.1f} MB)", flush=True)
    if size < min_bytes:
        raise SystemExit(f"cannot determine size for {url}")

    n = 32 if size > 20_000_000 else 1
    chunk = (size + n - 1) // n
    parts = [dest.with_suffix(dest.suffix + f".part.{i}") for i in range(n)]

    def one(i: int) -> None:
        s = i * chunk
        e = min(size - 1, s + chunk - 1)
        want = e - s + 1
        for attempt in range(1, 9):
            subprocess.run(
                ["curl", "-sSL", "--fail", "--max-time", "180",
                 "-r", f"{s}-{e}", "-o", str(parts[i]),
                 f"{url}&p={i}&a={attempt}"],
                check=False,
            )
            if parts[i].exists() and parts[i].stat().st_size >= want:
                return
        raise SystemExit(f"range {i} failed for {url}")

    if n == 1:
        one(0)
    else:
        from concurrent.futures import ThreadPoolExecutor

        with ThreadPoolExecutor(max_workers=n) as ex:
            list(ex.map(one, range(n)))
    with open(dest, "wb") as fh:
        for p in parts:
            fh.write(p.read_bytes())
            p.unlink()
    if dest.stat().st_size < min_bytes:
        raise SystemExit(f"short download: {dest} ({dest.stat().st_size} B)")
    return dest


def decode(data: bytes):
    import soundfile as sf

    x, sr = sf.read(io.BytesIO(data), dtype="int16", always_2d=False)
    if x.ndim > 1:
        x = x.mean(axis=1).astype(np.int16)
    return x, sr


def to_features(x: np.ndarray, sr: int) -> np.ndarray:
    from scipy.signal import resample_poly
    from microwakeword.audio.audio_utils import generate_features_for_clip

    if sr != 16000:
        x = resample_poly(x.astype(np.float32), 16000, sr)
    f = generate_features_for_clip(np.ascontiguousarray(x, dtype=np.int16), step_ms=10)
    return np.rint(np.clip(f, 0.0, 26.0) * 25.6).astype(np.uint16)


def write_mmap(out_dir: Path, arrays: list[np.ndarray]) -> dict:
    from mmap_ninja.ragged import RaggedMmap

    if not arrays:
        return {"path": str(out_dir), "clips": 0, "hours": 0.0, "skipped": True}
    if out_dir.exists():
        return {"path": str(out_dir), "clips": len(arrays), "hours": 0.0, "skipped": True}
    out_dir.parent.mkdir(parents=True, exist_ok=True)
    RaggedMmap.from_generator(str(out_dir), iter(arrays), batch_size=100)
    frames = sum(a.shape[0] for a in arrays)
    return {"path": str(out_dir), "clips": len(arrays), "hours": round(frames / 100 / 3600, 3)}


def add(store: dict, split: str, arr: np.ndarray) -> None:
    store.setdefault(split, []).append(arr)


# --------------------------------------------------------------------------
# sources
# --------------------------------------------------------------------------

def common_voice(store: dict | None = None, limit_hours: float | None = 44.0) -> dict:
    """Process each CV shard into its own mmap; resumable per shard."""
    shards = [f"train-{i:05d}-of-00008.parquet" for i in range(8)]
    total = 0.0
    written = []
    for i, name in enumerate(shards):
        split = "training" if i < 6 else ("validation" if i == 6 else "testing")
        out = FEATURES / "speech" / split / f"speech_mmap_{i:02d}"
        p = CACHE / name
        if out.exists():
            from mmap_ninja.ragged import RaggedMmap

            r = RaggedMmap(str(out))
            h = sum(a.shape[0] for a in r) / 100 / 3600
            total += h
            written.append(out)
            print(f"  CV shard {name}: cached {h:.1f} h", flush=True)
            if p.exists():
                p.unlink()
            continue
        p = ensure(f"{HF}/fixie-ai/common_voice_17_0/resolve/main/ru/{name}",
                   p, 50_000_000)
        import pyarrow.parquet as pq

        arrays = []
        pf = pq.ParquetFile(p)
        for batch in pf.iter_batches(batch_size=200, columns=["audio"]):
            for rec in batch.column("audio").to_pylist():
                b = rec["bytes"] if isinstance(rec, dict) else rec
                if not b:
                    continue
                x, sr = decode(b)
                if x.size < 8000:
                    continue
                arrays.append(to_features(x, sr))
        info = write_mmap(out, arrays)
        total += info["hours"]
        written.append(out)
        p.unlink()
        print(f"  CV shard {name} -> {split}: {info['hours']:.1f} h", flush=True)
        if limit_hours and total >= limit_hours:
            break
    return {"hours": round(total, 2), "mmaps": [str(x) for x in written]}


def golos(store: dict | None = None) -> dict:
    shards = [
        "data/train-00000-of-00003-85be0fb4b3de87ab.parquet",
        "data/train-00001-of-00003-fcf1367484d8316d.parquet",
    ]
    total = 0.0
    written = []
    for i, name in enumerate(shards):
        out = FEATURES / "speech_golos" / "training" / f"speech_golos_mmap_{i:02d}"
        p = CACHE / Path(name).name
        if out.exists():
            from mmap_ninja.ragged import RaggedMmap

            r = RaggedMmap(str(out))
            total += sum(a.shape[0] for a in r) / 100 / 3600
            written.append(out)
            continue
        p = ensure(f"{HF}/bond005/sberdevices_golos_10h_crowd/resolve/main/{name}",
                   p, 50_000_000)
        import pyarrow.parquet as pq

        arrays = []
        for batch in pq.ParquetFile(p).iter_batches(batch_size=200, columns=["audio"]):
            for rec in batch.column("audio").to_pylist():
                b = rec["bytes"] if isinstance(rec, dict) else rec
                if not b:
                    continue
                x, sr = decode(b)
                if x.size < 8000:
                    continue
                arrays.append(to_features(x, sr))
        info = write_mmap(out, arrays)
        total += info["hours"]
        written.append(out)
        p.unlink()
        print(f"  Golos shard {i}: {info['hours']:.1f} h", flush=True)
    return {"hours": round(total, 2), "mmaps": [str(x) for x in written]}


def fleurs(store: dict, max_hours: float = 1.0) -> dict:
    tar = ensure(f"{HF}/google/fleurs/resolve/main/data/ru_ru/audio/dev.tar.gz",
                 CACHE / "fleurs_dev.tar.gz", 50_000_000)
    out = CACHE / "fleurs_dev"
    if not out.exists():
        out.mkdir(parents=True)
        with tarfile.open(tar) as tf:
            tf.extractall(out)
    wavs = sorted(out.rglob("*.wav")) or sorted(out.rglob("*.flac"))
    total = 0.0
    for i, f in enumerate(wavs):
        import soundfile as sf

        x, sr = sf.read(str(f), dtype="int16", always_2d=False)
        if x.ndim > 1:
            x = x.mean(axis=1).astype(np.int16)
        if x.size < 8000:
            continue
        a = to_features(x, sr)
        add(store, "validation_ambient" if i % 2 == 0 else "testing_ambient", a)
        total += a.shape[0] / 100 / 3600
        if total >= max_hours:
            break
    print(f"  FLEURS: {len(wavs)} files, kept {total:.2f} h", flush=True)
    return {"hours": round(total, 2)}


def ensure_fma_extracted() -> Path:
    z = ensure(f"{HF}/mchl914/fma_xsmall/resolve/main/fma_xs.zip",
               CACHE / "fma_xs.zip", 100_000_000)
    out = CACHE / "fma_xs"
    if not out.exists() or not any(out.rglob("*.mp3")):
        out.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(z) as zf:
            zf.extractall(out)
    return out


def fma(store: dict, max_hours: float | None = None) -> dict:
    out = ensure_fma_extracted()
    mp3s = sorted(out.rglob("*.mp3"))
    total = 0.0
    for i, f in enumerate(mp3s):
        import soundfile as sf

        x, sr = sf.read(str(f), dtype="int16", always_2d=False)
        if x.ndim > 1:
            x = x.mean(axis=1).astype(np.int16)
        if x.size < 16000:
            continue
        a = to_features(x, sr)
        split = "training" if i < int(len(mp3s) * 0.8) else ("validation" if i % 2 else "testing")
        add(store, split, a)
        total += a.shape[0] / 100 / 3600
        if i % 20 == 0:
            print(f"  FMA {i}/{len(mp3s)} {total:.1f} h", flush=True)
        if max_hours and total >= max_hours:
            break
    return {"hours": round(total, 2), "files": len(mp3s)}


def audioset(store: dict, audio_bg: bool = True) -> dict:
    p = ensure(f"{HF}/agkphysics/AudioSet/resolve/main/data/bal_train/00.parquet",
               CACHE / "audioset_bal00.parquet", 100_000_000)
    import pyarrow.parquet as pq

    pf = pq.ParquetFile(p)
    total = 0.0
    bg_dir = BACKGROUND / "audioset_16k"
    if audio_bg:
        bg_dir.mkdir(parents=True, exist_ok=True)
    n = 0
    for batch in pf.iter_batches(batch_size=50, columns=["audio"]):
        for rec in batch.column("audio").to_pylist():
            b = rec["bytes"] if isinstance(rec, dict) else rec
            if not b:
                continue
            x, sr = decode(b)
            if x.size < 8000:
                continue
            a = to_features(x, sr)
            if total < 0.5:
                split = "training"
            elif total < 0.75:
                split = "validation_ambient"
            elif total < 1.0:
                split = "testing_ambient"
            else:
                break
            add(store, split, a)
            if audio_bg:
                import soundfile as sf
                from scipy.signal import resample_poly

                y = x if sr == 16000 else resample_poly(x.astype(np.float32), 16000, sr)
                sf.write(str(bg_dir / f"audioset_{n:05d}.wav"),
                         np.asarray(y, dtype=np.int16), 16000, subtype="PCM_16")
                n += 1
            total += a.shape[0] / 100 / 3600
        if total >= 1.0:
            break
    p.unlink()
    print(f"  AudioSet: {total:.2f} h, {n} background wavs", flush=True)
    return {"hours": round(total, 2), "bg_wavs": n}


def fma_background(tracks: int = 60, chunk_s: int = 60) -> dict:
    out = BACKGROUND / "fma_16k"
    out.mkdir(parents=True, exist_ok=True)
    ensure_fma_extracted()
    mp3s = sorted((CACHE / "fma_xs").rglob("*.mp3"))
    import soundfile as sf
    from scipy.signal import resample_poly

    n = 0
    for f in mp3s[:tracks]:
        x, sr = sf.read(str(f), dtype="int16", always_2d=False)
        if x.ndim > 1:
            x = x.mean(axis=1).astype(np.int16)
        if sr != 16000:
            x = resample_poly(x.astype(np.float32), 16000, sr).astype(np.int16)
        step = chunk_s * 16000
        for j in range(0, min(len(x), step * 2), step):
            y = x[j : j + step]
            if len(y) < 16000:
                continue
            sf.write(str(out / f"fma_{n:05d}.wav"), y, 16000, subtype="PCM_16")
            n += 1
    print(f"  FMA background: {n} wavs", flush=True)
    return {"wavs": n}


def rir() -> dict:
    out = BACKGROUND / "mit_rirs"
    if out.exists() and any(out.glob("*.wav")):
        return {"wavs": len(list(out.glob("*.wav")))}
    from huggingface_hub import snapshot_download

    os.environ.setdefault("HF_ENDPOINT", "https://hf-mirror.com")
    snapshot_download(
        repo_id="davidscripka/MIT_environmental_impulse_responses",
        repo_type="dataset",
        local_dir=str(CACHE / "mit_rirs_dl"),
        allow_patterns="16khz/*",
    )
    out.mkdir(parents=True, exist_ok=True)
    for f in (CACHE / "mit_rirs_dl" / "16khz").glob("*.wav"):
        shutil.copy2(f, out / f.name)
    n = len(list(out.glob("*.wav")))
    print(f"  RIRs: {n} wavs", flush=True)
    return {"wavs": n}


def hard_negatives(store: dict) -> dict:
    # Accepted hard negatives live in work/audio/hard_accepted/<voice>/*.wav
    # (QA writes a flat dir; data.sh splits it per voice).
    src = WORK / "audio" / "hard_accepted"
    if not src.exists():
        raise SystemExit(f"{src} missing (run qa_positives.py --mode negative first)")
    test_v = {"piper-dmitri", "silero-ru_karina"}
    val_v = {"silero-ru_gamat"}
    total = 0.0
    for f in sorted(src.rglob("*.wav")):
        import soundfile as sf

        voice = f.stem.split("__")[0]
        split = "testing" if voice in test_v else ("validation" if voice in val_v else "training")
        x, sr = sf.read(str(f), dtype="int16", always_2d=False)
        if x.ndim > 1:
            x = x.mean(axis=1).astype(np.int16)
        a = to_features(x, sr)
        add(store, split, a)
        total += a.shape[0] / 100 / 3600
    return {"hours": round(total, 2)}


def tts_speech(store: dict) -> dict:
    """Fallback speech negatives: TTS reads neutral sentences (see gen_tts_negatives.py)."""
    src = WORK / "audio" / "tts_neg"
    total = 0.0
    for split in ("training", "validation", "testing"):
        for f in sorted((src / split).glob("*.wav")):
            import soundfile as sf

            x, sr = sf.read(str(f), dtype="int16", always_2d=False)
            if x.ndim > 1:
                x = x.mean(axis=1).astype(np.int16)
            a = to_features(x, sr)
            add(store, split, a)
            total += a.shape[0] / 100 / 3600
    return {"hours": round(total, 2)}


RULS_URL = "https://www.openslr.org/resources/96/ruls_data.tar.gz"
RULS_TARGETS = {"training": 30.0, "validation_ambient": 2.5, "testing_ambient": 2.5}


def _ruls_split(speaker: str) -> str:
    """Fallback routing (kept for reference); ruls() uses a dynamic map."""
    import hashlib

    h = int(hashlib.sha1(f"ruls:{speaker}".encode()).hexdigest(), 16) % 16
    if h == 0:
        return "validation_ambient"
    if h == 1:
        return "testing_ambient"
    return "training"


def _chunk_dir(split: str) -> Path:
    return CACHE / "ruls_chunks" / split


def _chunk_hours(split: str) -> float:
    import glob

    frames = 0
    for f in glob.glob(str(_chunk_dir(split) / "*.npz")):
        with np.load(f) as z:
            frames += sum(z[k].shape[0] for k in z.files)
    return frames / 100 / 3600


def _flush_chunk(split: str, arrays: list[np.ndarray], seq: list[int]) -> str | None:
    if not arrays:
        return None
    seq[0] += 1
    d = _chunk_dir(split)
    d.mkdir(parents=True, exist_ok=True)
    path = d / f"{seq[0]:05d}.npz"
    np.savez_compressed(path, **{f"a{i:04d}": a for i, a in enumerate(arrays)})
    return str(path)


def ruls() -> dict:
    """Stream Russian LibriSpeech (Public Domain in the USA) into feature mmaps.

    Speaker-disjoint: every speaker id is routed to one split by a stable hash.
    The archive is never stored; members already processed are skipped on a
    restart, features are checkpointed into .npz chunks.
    """
    import glob
    import hashlib
    import io
    import json
    import tarfile

    import soundfile as sf

    done_path = CACHE / "ruls_done.json"
    done = set(json.loads(done_path.read_text())) if done_path.exists() else set()
    routing_path = CACHE / "ruls_routing.json"
    routing = json.loads(routing_path.read_text()) if routing_path.exists() else {}

    def split_for(speaker: str) -> str:
        if speaker in routing:
            return routing[speaker]
        # Speaker-disjoint: whole speakers, ambient first so the targets are met
        # before the stream reaches 30 h of training speech.
        if hours["validation_ambient"] < RULS_TARGETS["validation_ambient"]:
            sp = "validation_ambient"
        elif hours["testing_ambient"] < RULS_TARGETS["testing_ambient"]:
            sp = "testing_ambient"
        else:
            sp = "training"
        routing[speaker] = sp
        routing_path.write_text(json.dumps(routing))
        return sp
    seq: dict[str, list[int]] = {k: [0] for k in RULS_TARGETS}
    for split in RULS_TARGETS:
        seq[split][0] = len(glob.glob(str(_chunk_dir(split) / "*.npz")))
    hours = {k: _chunk_hours(k) for k in RULS_TARGETS}
    print(f"  resume: done={len(done)} hours={ {k: round(v,2) for k,v in hours.items()} }", flush=True)

    proc = subprocess.Popen(["curl", "-sSL", "--fail", RULS_URL], stdout=subprocess.PIPE)
    assert proc.stdout is not None
    pending: dict[str, list[np.ndarray]] = {k: [] for k in RULS_TARGETS}
    pending_names: dict[str, list[str]] = {k: [] for k in RULS_TARGETS}
    n_members = 0
    try:
        tf = tarfile.open(fileobj=proc.stdout, mode="r|gz")
        for m in tf:
            if not m.name.endswith(".wav"):
                continue
            parts = m.name.split("/")
            if len(parts) < 4:
                continue
            # RuLS layout: .../<speaker>/<book>/<file>.wav — speaker is not
            # the book directory right before the file.
            speaker = parts[-3]
            split = split_for(speaker)
            if split not in RULS_TARGETS:
                continue
            if hours[split] >= RULS_TARGETS[split]:
                continue
            if m.name in done:
                continue
            if m.size and m.size > 30_000_000:
                # chapter-length file; skip to keep memory/stream sane
                continue
            b = tf.extractfile(m).read()
            x, sr = decode(b)
            if x.size < 8000:
                continue
            a = to_features(x, sr)
            pending[split].append(a)
            pending_names[split].append(m.name)
            hours[split] += a.shape[0] / 100 / 3600
            n_members += 1
            if n_members % 50 == 0:
                for sp in RULS_TARGETS:
                    if _flush_chunk(sp, pending[sp], seq[sp]):
                        done.update(pending_names[sp])
                        pending[sp] = []
                        pending_names[sp] = []
                done_path.write_text(json.dumps(sorted(done)))
                print(f"  {n_members} members; hours={ {k: round(v,2) for k,v in hours.items()} }", flush=True)
                if all(hours[k] >= RULS_TARGETS[k] for k in RULS_TARGETS):
                    break
    finally:
        for sp in RULS_TARGETS:
            if _flush_chunk(sp, pending[sp], seq[sp]):
                done.update(pending_names[sp])
        done_path.write_text(json.dumps(sorted(done)))
        proc.kill()

    out = {}
    for split in RULS_TARGETS:
        chunks = sorted(glob.glob(str(_chunk_dir(split) / "*.npz")))
        if not chunks:
            continue
        out_dir = FEATURES / "ruls" / split / "ruls_mmap"
        if out_dir.exists():
            continue

        def gen(chunks=chunks):
            for f in chunks:
                with np.load(f) as z:
                    for k in sorted(z.files):
                        yield z[k]

        frames_total = 0
        for f in chunks:
            with np.load(f) as z:
                frames_total += sum(z[k].shape[0] for k in z.files)
        info = write_mmap(out_dir, gen())
        info["hours"] = round(frames_total / 100 / 3600, 2)
        out[split] = info
        for f in chunks:
            Path(f).unlink()
    return {"hours": round(sum(hours.values()), 2), "splits": out}




RULS_HF = "https://huggingface.co/datasets/istupakov/russian_librispeech/resolve/main/data"


def _ensure_parquet(url: str, dest: Path) -> Path:
    import pyarrow.parquet as pq

    dest = Path(dest)
    # Single stream: 32 parallel ranges are faster but lose individual ranges
    # on this flaky CDN, leaving a corrupt parquet.
    if not (dest.exists() and dest.stat().st_size > 50_000_000):
        if dest.exists():
            dest.unlink()
        print(f"  download {url}", flush=True)
        subprocess.run(["curl", "-sSL", "--fail", "--retry", "5", "--max-time", "1800",
                        "-o", str(dest), url], check=True)
    pq.ParquetFile(dest)
    return dest


def ruls_hf() -> dict:
    """Stream RuLS from the HF parquet mirror (24 independent shards).

    Each shard is downloaded with the parallel-range downloader, processed,
    and deleted; members already in ruls_done.json are skipped.  Speaker ids
    are routed exactly like the OpenSLR stream (same chunk/done files), so a
    partially streamed RuLS is resumed seamlessly.
    """
    import glob
    import json
    import pyarrow.parquet as pq

    done_path = CACHE / "ruls_done.json"
    done = set(json.loads(done_path.read_text())) if done_path.exists() else set()
    routing_path = CACHE / "ruls_routing.json"
    routing = json.loads(routing_path.read_text()) if routing_path.exists() else {}
    seq = {k: [len(glob.glob(str(_chunk_dir(k) / "*.npz")))] for k in RULS_TARGETS}
    hours = {k: _chunk_hours(k) for k in RULS_TARGETS}
    print(f"  resume: done={len(done)} hours={ {k: round(v,2) for k,v in hours.items()} }", flush=True)

    def split_for(speaker: str) -> str:
        if speaker in routing:
            return routing[speaker]
        if hours["validation_ambient"] < RULS_TARGETS["validation_ambient"]:
            sp = "validation_ambient"
        elif hours["testing_ambient"] < RULS_TARGETS["testing_ambient"]:
            sp = "testing_ambient"
        else:
            sp = "training"
        routing[speaker] = sp
        routing_path.write_text(json.dumps(routing))
        return sp

    pending = {k: [] for k in RULS_TARGETS}
    pending_names = {k: [] for k in RULS_TARGETS}
    n = 0
    for i in range(24):
        if all(hours[k] >= RULS_TARGETS[k] for k in RULS_TARGETS):
            break
        name = f"train-{i:05d}-of-00024.parquet"
        p = _ensure_parquet(f"{RULS_HF}/{name}", CACHE / f"ruls_hf_{i:02d}.parquet")
        pf = pq.ParquetFile(p)
        for batch in pf.iter_batches(batch_size=200, columns=["audio", "audio_filepath"]):
            recs = batch.to_pylist()
            for r in recs:
                path = r["audio_filepath"] or ""
                parts = path.split("/")
                if len(parts) < 2:
                    continue
                speaker = parts[-3] if len(parts) >= 3 else parts[-2]
                key = "hf:" + path
                if key in done:
                    continue
                split = split_for(speaker)
                if hours[split] >= RULS_TARGETS[split]:
                    continue
                b = r["audio"]["bytes"] if isinstance(r["audio"], dict) else r["audio"]
                if not b:
                    continue
                x, sr = decode(b)
                if x.size < 8000:
                    continue
                a = to_features(x, sr)
                pending[split].append(a)
                pending_names[split].append(key)
                hours[split] += a.shape[0] / 100 / 3600
                n += 1
                if n % 50 == 0:
                    for sp in RULS_TARGETS:
                        if _flush_chunk(sp, pending[sp], seq[sp]):
                            done.update(pending_names[sp])
                            pending[sp] = []
                            pending_names[sp] = []
                    done_path.write_text(json.dumps(sorted(done)))
                    print(f"  {n} members; hours={ {k: round(v,2) for k,v in hours.items()} }", flush=True)
            if all(hours[k] >= RULS_TARGETS[k] for k in RULS_TARGETS):
                break
        p.unlink()
        print(f"  shard {i} done; hours={ {k: round(v,2) for k,v in hours.items()} }", flush=True)

    for sp in RULS_TARGETS:
        if _flush_chunk(sp, pending[sp], seq[sp]):
            done.update(pending_names[sp])
    done_path.write_text(json.dumps(sorted(done)))

    out = {}
    for split in RULS_TARGETS:
        chunks = sorted(glob.glob(str(_chunk_dir(split) / "*.npz")))
        if not chunks:
            continue
        out_dir = FEATURES / "ruls" / split / "ruls_mmap"
        if out_dir.exists():
            continue
        frames_total = 0
        for f in chunks:
            with np.load(f) as z:
                frames_total += sum(z[k].shape[0] for k in z.files)

        def gen(chunks=chunks):
            for f in chunks:
                with np.load(f) as z:
                    for k in sorted(z.files):
                        yield z[k]

        info = write_mmap(out_dir, gen())
        info["hours"] = round(frames_total / 100 / 3600, 2)
        out[split] = info
        for f in chunks:
            Path(f).unlink()
    return {"hours": round(sum(hours.values()), 2), "splits": out}




CV_HF = "https://huggingface.co/datasets/fixie-ai/common_voice_17_0/resolve/main/ru"
CV_TARGETS = {"training": 12.0, "validation_ambient": 1.0, "testing_ambient": 1.0}


def cv_speech() -> dict:
    """Common Voice ru validation/test shards with speaker-disjoint routing.

    Uses client_id as the speaker.  Validation shards fill training and
    validation_ambient; test shards fill testing_ambient.  Each shard is
    downloaded, processed and deleted.
    """
    import glob
    import hashlib
    import json
    import pyarrow.parquet as pq

    routing_path = CACHE / "cv_routing.json"
    routing = json.loads(routing_path.read_text()) if routing_path.exists() else {}
    hours = {k: 0.0 for k in CV_TARGETS}
    for k in CV_TARGETS:
        for f in glob.glob(str(FEATURES / "cv" / k / "*_mmap")):
            r = __import__("mmap_ninja.ragged", fromlist=["RaggedMmap"]).RaggedMmap(f)
            hours[k] += sum(a.shape[0] for a in r) / 100 / 3600
    print(f"  resume hours={ {k: round(v,2) for k,v in hours.items()} }", flush=True)

    def split_for(client: str, pool: str) -> str:
        key = f"{pool}:{client}"
        if key in routing:
            return routing[key]
        if pool == "test":
            sp = "testing_ambient"
        elif hours["validation_ambient"] < CV_TARGETS["validation_ambient"]:
            sp = "validation_ambient"
        else:
            sp = "training"
        routing[key] = sp
        routing_path.write_text(json.dumps(routing))
        return sp

    pending = {k: [] for k in CV_TARGETS}
    for pool, shards in (("val", [f"validation-{i:05d}-of-00008.parquet" for i in range(8)]),
                         ("test", [f"test-{i:05d}-of-00008.parquet" for i in range(2)]),
                         ("train", [f"train-{i:05d}-of-00008.parquet" for i in range(4)])):
        for name in shards:
            if pool == "val" and hours["training"] >= CV_TARGETS["training"] and \
               hours["validation_ambient"] >= CV_TARGETS["validation_ambient"]:
                continue
            if pool == "test" and hours["testing_ambient"] >= CV_TARGETS["testing_ambient"]:
                continue
            if pool == "train" and hours["training"] >= CV_TARGETS["training"]:
                continue
            p = CACHE / f"cv_{name}"
            if pool == "val" and name == "validation-00000-of-00008.parquet" and not p.exists():
                import shutil
                shutil.copy2("/tmp/cvv.parquet", p)
            if not p.exists() or p.stat().st_size < 20_000_000:
                if p.exists():
                    p.unlink()
                print(f"  download {name}", flush=True)
                subprocess.run(["curl", "-sSL", "--fail", "--retry", "3",
                                "--max-time", "600", "-o", str(p),
                                f"{CV_HF}/{name}?download=true"], check=True)
            p = Path(p)
            pf = pq.ParquetFile(p)
            for batch in pf.iter_batches(batch_size=200, columns=["client_id", "audio"]):
                for r in batch.to_pylist():
                    b = r["audio"]["bytes"] if isinstance(r["audio"], dict) else r["audio"]
                    if not b:
                        continue
                    sp = split_for(r["client_id"], pool)
                    if hours[sp] >= CV_TARGETS[sp]:
                        continue
                    x, sr = decode(b)
                    if x.size < 8000:
                        continue
                    a = to_features(x, sr)
                    pending[sp].append(a)
                    hours[sp] += a.shape[0] / 100 / 3600
            p.unlink()
            print(f"  {name}: hours={ {k: round(v,2) for k,v in hours.items()} }", flush=True)
            if all(hours[k] >= CV_TARGETS[k] for k in CV_TARGETS):
                break

    out = {}
    for split, arrays in pending.items():
        info = write_mmap(FEATURES / "cv" / split / "cv_mmap", arrays)
        if info.get("clips"):
            out[split] = info
    return {"hours": round(sum(hours.values()), 2), "splits": out}


# --------------------------------------------------------------------------

def have(*paths: Path) -> bool:
    return all(Path(p).exists() for p in paths)


def flush(store: dict, name: str) -> list[dict]:
    info = []
    for split, arrays in sorted(store.items()):
        info.append(write_mmap(FEATURES / name / split / f"{name}_mmap", arrays))
    return info


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--source", default="all",
                    help="comma list: rir,background,common_voice,golos,fleurs,fma,audioset,hard,all")
    ap.add_argument("--fma-tracks", type=int, default=60)
    args = ap.parse_args()
    srcs = args.source.split(",")
    if "all" in srcs:
        srcs = ["rir", "background", "common_voice", "golos", "cv", "ruls", "fleurs", "fma", "audioset", "tts", "hard"]
    CACHE.mkdir(parents=True, exist_ok=True)
    FEATURES.mkdir(parents=True, exist_ok=True)

    if "rir" in srcs:
        print("== RIRs"); print("RESULT rir", rir(), flush=True)

    if "background" in srcs:
        print("== background audio")
        if not (BACKGROUND / "fma_16k").exists():
            print("RESULT background", fma_background(args.fma_tracks), flush=True)
        else:
            print("  fma_16k exists, skip")

    if "common_voice" in srcs:
        print("== Common Voice ru")
        info = common_voice()
        print("RESULT common_voice", info, flush=True)

    if "golos" in srcs:
        print("== Golos 10h crowd")
        info = golos()
        print("RESULT golos", info, flush=True)

    if "fleurs" in srcs:
        if have(FEATURES / "ambient/validation_ambient/ambient_mmap",
                FEATURES / "ambient/testing_ambient/ambient_mmap"):
            print("== FLEURS ru: cached, skip")
        else:
            print("== FLEURS ru")
            st = {}; info = fleurs(st); info["splits"] = flush(st, "ambient")
            print("RESULT fleurs", info, flush=True)

    if "fma" in srcs:
        if have(FEATURES / "noise/training/noise_mmap",
                FEATURES / "noise/validation/noise_mmap",
                FEATURES / "noise/testing/noise_mmap"):
            print("== FMA-xsmall: cached, skip")
        else:
            print("== FMA-xsmall")
            st = {}; info = fma(st); info["splits"] = flush(st, "noise")
            print("RESULT fma", info, flush=True)

    if "audioset" in srcs:
        if have(FEATURES / "ambient_audioset/validation_ambient/ambient_audioset_mmap",
                FEATURES / "ambient_audioset/testing_ambient/ambient_audioset_mmap"):
            print("== AudioSet: cached, skip")
        else:
            print("== AudioSet balanced")
            st = {}; info = audioset(st); info["splits"] = flush(st, "ambient_audioset")
            st2 = {k: v for k, v in st.items() if k == "training"}
            info["noise"] = flush(st2, "noise_audioset")
            print("RESULT audioset", info, flush=True)

    if "tts" in srcs:
        if have(FEATURES / "speech_tts/training/speech_tts_mmap"):
            print("== TTS speech negatives: cached, skip")
        else:
            print("== TTS speech negatives (fallback)")
            st = {}; info = tts_speech(st); info["splits"] = flush(st, "speech_tts")
            print("RESULT tts", info, flush=True)

    if "cv" in srcs:
        print("== Common Voice ru (validation/test/train shards)")
        print("RESULT cv", cv_speech(), flush=True)

    if "ruls" in srcs:
        if have(FEATURES / "ruls/training/ruls_mmap"):
            print("== RuLS: cached, skip")
        else:
            print("== Russian LibriSpeech (HF parquet shards)")
            print("RESULT ruls", ruls_hf(), flush=True)

    if "hard" in srcs:
        if have(FEATURES / "hard_negatives/training/hard_negatives_mmap"):
            print("== hard negatives: cached, skip")
        else:
            print("== hard negatives")
            st = {}; info = hard_negatives(st); info["splits"] = flush(st, "hard_negatives")
            print("RESULT hard", info, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
