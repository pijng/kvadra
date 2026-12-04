#!/usr/bin/env python3
"""Generate synthetic wake-word samples with Piper and Silero TTS.

Output: 16 kHz mono int16 PCM WAV, silence trimmed, 100-200 ms margins.
File names encode the voice and the phrase, e.g.
    piper-denis__kvadra__0007.wav
    silero-ru_zhadyra__kvadrat__0012.wav

The script is idempotent: existing files are skipped unless --overwrite is
given.  A fixed per-clip seed makes re-runs reproducible.

Examples:
    # smoke run: 20 clips per voice into work/smoke
    python gen_positives.py --count 20 --out work/smoke

    # full positive set
    python gen_positives.py --count 400 --out work/positives

    # hard negatives (arbitrary phrase)
    python gen_positives.py --text "квадрат" --count 100 --out work/negatives_hard

    # list voices / re-select the Silero speakers
    python gen_positives.py --list-voices
    python gen_positives.py --select-silero 8
"""

from __future__ import annotations

import argparse
import math
import random
import re
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
WORK = HERE / "work"
VOICES_DIR = WORK / "voices"
TARGET_SR = 16000

# Russian words whose stress the naive first-vowel heuristic would get wrong.
# Used for Silero; Piper/eSpeak places stress itself.
RU_STRESS = {
    "квадра": "+квадра",
    "квадрат": "квадр+ат",
    "квадрата": "квадр+ата",
    "квадрату": "квадр+ату",
    "квадраты": "квадр+аты",
    "квадратный": "квадр+атный",
    "квадрокоптер": "квадрок+оптер",
    "кадр": "к+адр",
    "кадра": "к+адра",
    "кобра": "к+обра",
    "кобры": "к+обры",
    "квадро": "кв+адро",
    "кварда": "кв+арда",
    "браво": "бр+аво",
    "эй": "+эй",
}

# Curated from the 29 ru_* voices exposed by Silero v5 CIS base: four male and
# four female voices spread over f0 ~108-224 Hz and spectral centroid
# ~1.1-2.5 kHz.  Regenerate with --select-silero if the model changes.
DEFAULT_SILERO_SPEAKERS = [
    "ru_igor", "ru_dmitriy", "ru_gamat", "ru_albina",
    "ru_zhadyra", "ru_ekaterina", "ru_karina", "ru_zhazira",
]

VOWELS = "аеёиоуыэюя"

TRANSLIT = {
    "а": "a", "б": "b", "в": "v", "г": "g", "д": "d", "е": "e", "ё": "yo",
    "ж": "zh", "з": "z", "и": "i", "й": "y", "к": "k", "л": "l", "м": "m",
    "н": "n", "о": "o", "п": "p", "р": "r", "с": "s", "т": "t", "у": "u",
    "ф": "f", "х": "kh", "ц": "ts", "ч": "ch", "ш": "sh", "щ": "sch",
    "ъ": "", "ы": "y", "ь": "", "э": "e", "ю": "yu", "я": "ya",
}


def slugify(text: str) -> str:
    """Transliterate a Russian phrase into a short ASCII file-name slug."""
    out = []
    for ch in text.lower():
        if ch in TRANSLIT:
            out.append(TRANSLIT[ch])
        elif ch.isalnum() and ch.isascii():
            out.append(ch)
        else:
            out.append("_")
    slug = re.sub(r"_+", "_", "".join(out)).strip("_")
    return slug or "text"


def add_stress(text: str) -> str:
    """Insert Silero '+' stress marks into Russian words.

    Known words come from RU_STRESS; unknown words get an approximate mark on
    the first vowel (Silero accepts it, the placement may be wrong).
    """
    if "+" in text:
        return text
    tokens = re.split(r"(\s+|[^\wа-яёА-ЯЁ]+)", text)
    out = []
    for tok in tokens:
        low = tok.lower()
        if low in RU_STRESS:
            out.append(RU_STRESS[low])
            continue
        if re.fullmatch(r"[а-яёА-ЯЁ]+", tok) or re.fullmatch(r"[A-Za-z]+", tok):
            if any(v in low for v in VOWELS):
                pos = min(low.index(v) for v in VOWELS if v in low)
                out.append(tok[:pos] + "+" + tok[pos:])
                continue
        out.append(tok)
    return "".join(out)


def strip_stress(text: str) -> str:
    return text.replace("+", "")


# --------------------------------------------------------------------------
# audio helpers
# --------------------------------------------------------------------------

def trim_silence(x: np.ndarray, sr: int, rng: random.Random) -> np.ndarray:
    """Trim leading/trailing silence and add 100-200 ms of zero margins."""
    if x.size == 0:
        return x
    win = max(1, int(0.02 * sr))
    hop = max(1, int(0.01 * sr))
    n = 1 + max(0, (x.size - win) // hop)
    idx = np.arange(win)[None, :] + hop * np.arange(n)[:, None]
    frames = x[idx]
    rms = np.sqrt(np.mean(frames.astype(np.float64) ** 2, axis=1) + 1e-12)
    peak_rms = float(rms.max())
    if peak_rms < 1e-6:
        return x
    thresh = max(peak_rms * 10 ** (-35 / 20.0), 1e-4)
    active = np.flatnonzero(rms >= thresh)
    if active.size == 0:
        return x
    start = active[0] * hop
    end = min(x.size, active[-1] * hop + win)
    margin = int(rng.uniform(0.10, 0.20) * sr)
    start = max(0, start - margin)
    end = min(x.size, end + margin)
    return x[start:end]


def resample(x: np.ndarray, sr_in: int, sr_out: int) -> np.ndarray:
    from scipy.signal import resample_poly

    g = math.gcd(sr_in, sr_out)
    return resample_poly(x.astype(np.float32), sr_out // g, sr_in // g)


def to_pcm16(x: np.ndarray) -> np.ndarray:
    peak = float(np.max(np.abs(x))) if x.size else 0.0
    if peak > 0:
        x = x * (0.7 / peak)
    return np.clip(np.round(x * 32767.0), -32768, 32767).astype(np.int16)


def write_wav(path: Path, pcm: np.ndarray, sr: int = TARGET_SR) -> None:
    import soundfile as sf

    path.parent.mkdir(parents=True, exist_ok=True)
    sf.write(str(path), pcm, sr, subtype="PCM_16")


# --------------------------------------------------------------------------
# voices
# --------------------------------------------------------------------------

def piper_models() -> dict[str, Path]:
    """Piper voices we ship support for: CC0 denis/dmitri."""
    found = {}
    for name in ("denis", "dmitri", "irina", "ruslan"):
        p = VOICES_DIR / f"ru_RU-{name}-medium.onnx"
        if p.exists():
            found[name] = p
    return found


def silero_model_path() -> Path | None:
    for name in ("v5_cis_base.pt", "v5_cis_base_nostress.pt"):
        p = VOICES_DIR / name
        if p.exists():
            return p
    return None


def selected_silero_speakers() -> list[str]:
    f = VOICES_DIR / "silero_ru_selected.txt"
    if f.exists():
        ids = [ln.strip() for ln in f.read_text().splitlines() if ln.strip() and not ln.startswith("#")]
        if ids:
            return ids
    return list(DEFAULT_SILERO_SPEAKERS)


def all_silero_speakers(model=None) -> list[str]:
    if model is None:
        model = load_silero()
    return sorted(s for s in model.speakers if s.startswith("ru_"))


def load_silero():
    import torch

    path = silero_model_path()
    if path is None:
        raise SystemExit(f"Silero model not found in {VOICES_DIR}; run voices.sh first")
    model = torch.package.PackageImporter(str(path)).load_pickle("tts_models", "model")
    model.to(torch.device("cpu"))
    return model


class PiperVoiceWrapper:
    def __init__(self, name: str, path: Path):
        from piper import PiperVoice

        self.name = name
        self.slug = f"piper-{name}"
        self.voice = PiperVoice.load(str(path))
        self.sr = self.voice.config.sample_rate

    def synth(self, text: str, rng: random.Random) -> tuple[np.ndarray, int]:
        from piper import SynthesisConfig

        cfg = SynthesisConfig(
            length_scale=rng.choice([0.90, 0.95, 1.0, 1.0, 1.05, 1.10, 1.15, 1.20]),
            noise_scale=rng.choice([0.50, 0.60, 0.667, 0.75, 0.85, 1.0, 1.2]),
            noise_w_scale=rng.choice([0.6, 0.7, 0.8, 0.9, 1.0, 1.1]),
        )
        chunks = list(self.voice.synthesize(strip_stress(text), syn_config=cfg))
        audio = np.concatenate([c.audio_float_array for c in chunks]).astype(np.float32)
        return audio, self.sr


class SileroVoiceWrapper:
    RATE_TAGS = [None, None, None, "slow", "fast", "x-slow", "x-fast"]

    def __init__(self, model, speaker: str):
        self.model = model
        self.speaker = speaker
        self.slug = f"silero-{speaker}"
        self.sr = 24000

    def synth(self, text: str, rng: random.Random) -> tuple[np.ndarray, int]:
        marked = add_stress(text)
        tag = rng.choice(self.RATE_TAGS)
        if tag is None:
            audio = self.model.apply_tts(text=marked, speaker=self.speaker, sample_rate=self.sr)
        else:
            ssml = f'<speak><prosody rate="{tag}">{marked}</prosody></speak>'
            audio = self.model.apply_tts(ssml_text=ssml, speaker=self.speaker, sample_rate=self.sr)
        return audio.detach().cpu().numpy().astype(np.float32), self.sr


# --------------------------------------------------------------------------
# generation
# --------------------------------------------------------------------------

def make_voice(spec: str, silero_model):
    kind, _, name = spec.partition(":")
    if kind == "piper":
        models = piper_models()
        if name not in models:
            raise SystemExit(f"unknown piper voice {name!r}; have {sorted(models)}")
        return PiperVoiceWrapper(name, models[name])
    if kind == "silero":
        return SileroVoiceWrapper(silero_model, name)
    raise SystemExit(f"bad voice spec {spec!r} (want piper:<name> or silero:<speaker>)")


def generate(voice, text: str, out: Path, count: int, seed: int, overwrite: bool) -> tuple[int, int]:
    text_slug = slugify(text)
    voice_dir = out
    voice_dir.mkdir(parents=True, exist_ok=True)
    made = skipped = 0
    for i in range(count):
        path = voice_dir / f"{voice.slug}__{text_slug}__{i:04d}.wav"
        if path.exists() and not overwrite:
            skipped += 1
            continue
        rng = random.Random(f"{seed}|{voice.slug}|{text}|{i}")
        audio, sr = voice.synth(text, rng)
        audio = trim_silence(audio, sr, rng)

        # Silero: optional small pitch/tempo variation on top of SSML rate.
        factor = 1.0
        if isinstance(voice, SileroVoiceWrapper):
            factor = rng.choice([0.85, 0.90, 0.94, 0.97, 1.0, 1.0, 1.03, 1.06, 1.10, 1.15])
        # Resample to 16k*factor, then label the result as 16k: the pitch and
        # tempo both scale by `factor`, giving per-clip voice variety.
        pcm = to_pcm16(resample(audio, sr, int(round(TARGET_SR * factor))))
        write_wav(path, pcm, TARGET_SR)
        made += 1
    return made, skipped


# --------------------------------------------------------------------------
# Silero speaker probing / selection
# --------------------------------------------------------------------------

def estimate_f0(x: np.ndarray, sr: int) -> float | None:
    win = int(0.04 * sr)
    hop = int(0.02 * sr)
    if x.size < win:
        return None
    n = 1 + (x.size - win) // hop
    idx = np.arange(win)[None, :] + hop * np.arange(n)[:, None]
    frames = x[idx].astype(np.float64)
    rms = np.sqrt(np.mean(frames**2, axis=1) + 1e-12)
    frames = frames[rms > max(rms.max() * 0.1, 1e-4)]
    if frames.size == 0:
        return None
    nfft = 1 << int(math.ceil(math.log2(2 * win)))
    lo, hi = int(sr / 350), int(sr / 70)
    f0s = []
    for f in frames:
        f = f - f.mean()
        spec = np.fft.rfft(f, n=nfft)
        ac = np.fft.irfft(spec * np.conj(spec), n=nfft)[:win]
        if ac[0] <= 0:
            continue
        ac = ac / ac[0]
        seg = ac[lo:hi]
        if seg.size == 0:
            continue
        lag = lo + int(np.argmax(seg))
        if ac[lag] < 0.25:
            continue
        f0s.append(sr / lag)
    if not f0s:
        return None
    return float(np.median(f0s))


def spectral_centroid(x: np.ndarray, sr: int) -> float:
    win = int(0.04 * sr)
    hop = int(0.02 * sr)
    if x.size < win:
        return 0.0
    n = 1 + (x.size - win) // hop
    idx = np.arange(win)[None, :] + hop * np.arange(n)[:, None]
    frames = x[idx].astype(np.float64) * np.hanning(win)[None, :]
    rms = np.sqrt(np.mean(frames**2, axis=1) + 1e-12)
    frames = frames[rms > max(rms.max() * 0.1, 1e-4)]
    if frames.size == 0:
        return 0.0
    mag = np.abs(np.fft.rfft(frames, n=2048, axis=1)).mean(axis=0)
    freqs = np.fft.rfftfreq(2048, 1 / sr)
    return float(np.sum(freqs * mag) / (np.sum(mag) + 1e-12))


def select_silero(n: int = 8) -> list[str]:
    model = load_silero()
    speakers = all_silero_speakers(model)
    # ru_alfia2 is a second style of ru_alfia; keep one to avoid near-duplicates.
    speakers = [s for s in speakers if not (s.endswith("2") and s[:-1] in speakers)]
    rows = []
    for spk in speakers:
        a = model.apply_tts(text="+квадра", speaker=spk, sample_rate=24000)
        x = a.detach().cpu().numpy().astype(np.float32)
        f0 = estimate_f0(x, 24000)
        cen = spectral_centroid(x, 24000)
        rows.append((spk, f0, cen))
        f0s = f"{f0:6.1f}" if f0 else "  n/a "
        print(f"  {spk:18s} f0={f0s} Hz  centroid={cen:7.0f} Hz  dur={x.size/24000:.3f}s")

    usable = [r for r in rows if r[1]]
    if len(usable) < n:
        raise SystemExit(f"only {len(usable)} ru_ speakers with valid pitch, need {n}")
    lf0 = np.log([r[1] for r in usable])
    cen = np.log([max(r[2], 1.0) for r in usable])
    pts = np.stack([
        (lf0 - lf0.min()) / max(np.ptp(lf0), 1e-9),
        (cen - cen.min()) / max(np.ptp(cen), 1e-9),
    ], axis=1)
    chosen = [int(np.argmin(lf0))]  # deepest voice first
    while len(chosen) < n:
        d = np.min(np.linalg.norm(pts[:, None, :] - pts[chosen][None, :, :], axis=2), axis=1)
        d[chosen] = -1
        chosen.append(int(np.argmax(d)))
    picked = sorted(usable[i][0] for i in chosen)

    out = VOICES_DIR / "silero_ru_selected.txt"
    out.write_text("# selected ru_* Silero v5_cis_base speakers (f0/centroid spread)\n" + "\n".join(picked) + "\n")
    meta = VOICES_DIR / "silero_ru_selected.tsv"
    meta.write_text("speaker\tf0_hz\tcentroid_hz\n" + "".join(
        f"{r[0]}\t{r[1]:.1f}\t{r[2]:.0f}\n" for r in rows if r[0] in picked
    ))
    print(f"\nselected {len(picked)}: {', '.join(picked)}")
    print(f"written {out}")
    return picked


# --------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--text", default="квадра", help="phrase to synthesise (default: квадра)")
    ap.add_argument("--silero-text", default=None, help="explicit stress-marked text for Silero")
    ap.add_argument("--count", type=int, default=200, help="clips per voice (default: 200)")
    ap.add_argument("--out", type=Path, default=WORK / "positives", help="output directory")
    ap.add_argument("--voices", default="all", help="comma list piper:denis,silero:ru_zhadyra or 'all'")
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--overwrite", action="store_true")
    ap.add_argument("--list-voices", action="store_true")
    ap.add_argument("--select-silero", type=int, nargs="?", const=8, default=None,
                    help="probe all ru_* Silero speakers, pick N (default 8), write selection file")
    args = ap.parse_args()

    if args.select_silero is not None:
        print(f"probing {len(all_silero_speakers())} ru_* speakers on '+квадра' ...")
        select_silero(args.select_silero)
        return 0

    if args.list_voices:
        print("Piper voices in work/voices:")
        for name, path in piper_models().items():
            print(f"  piper:{name}  ({path.name})")
        mp = silero_model_path()
        if mp is None:
            print("Silero: model not downloaded")
        else:
            print(f"Silero ({mp.name}) ru_* speakers:")
            sel = selected_silero_speakers()
            for spk in all_silero_speakers():
                mark = "*" if spk in sel else " "
                print(f" {mark} silero:{spk}")
            print(f"  selected file: {VOICES_DIR / 'silero_ru_selected.txt'}")
        return 0

    silero_model = None
    if args.voices == "all":
        specs = [f"piper:{n}" for n in piper_models()]
        if silero_model_path() is not None:
            silero_model = load_silero()
            specs += [f"silero:{s}" for s in selected_silero_speakers()]
    else:
        specs = [s.strip() for s in args.voices.split(",") if s.strip()]
        if any(s.startswith("silero:") for s in specs):
            silero_model = load_silero()

    if not specs:
        raise SystemExit("no voices available; run voices.sh")

    text = args.silero_text if args.silero_text else args.text
    print(f"phrase: {text!r}  clips/voice: {args.count}  out: {args.out}")
    total_made = total_skipped = 0
    for spec in specs:
        voice = make_voice(spec, silero_model)
        if isinstance(voice, SileroVoiceWrapper) and args.silero_text:
            voice_text = args.silero_text
        else:
            voice_text = text
        made, skipped = generate(voice, voice_text, args.out, args.count, args.seed, args.overwrite)
        total_made += made
        total_skipped += skipped
        print(f"  {voice.slug:24s} made={made:4d} skipped={skipped:4d}")
    print(f"done: {total_made} generated, {total_skipped} already existed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
