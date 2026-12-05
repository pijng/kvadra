#!/usr/bin/env python3
"""Generate the alarm sounds as raw PCM (16 kHz mono int16) for firmware/assets/sounds/.

    tools/gen_alarm_sounds.py

Three 2 s loops, each ending in silence so a plain repeat sounds natural. Everything is
synthesised here: no samples, no licences, nothing to download.
"""
import math
import os
import struct

RATE = 16000
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "firmware/assets/sounds")


def tone(freq, dur, amp=0.30, attack=0.008, release=0.10, harmonics=(1.0,)):
    """One note: sine plus harmonics, raised-cosine attack and release."""
    n = int(dur * RATE)
    out = []
    for i in range(n):
        t = i / RATE
        env = 1.0
        if t < attack:
            env = 0.5 - 0.5 * math.cos(math.pi * t / attack)
        left = dur - t
        if left < release:
            env *= 0.5 - 0.5 * math.cos(math.pi * left / release)
        v = 0.0
        for k, g in enumerate(harmonics, start=1):
            v += g * math.sin(2 * math.pi * freq * k * t)
        out.append(amp * env * v)
    return out


def silence(dur):
    return [0.0] * int(dur * RATE)


def ambient(dur, freq, amp=0.25):
    """Soft pad with slow tremolo: two detuned sines."""
    n = int(dur * RATE)
    return [
        amp * (0.5 + 0.5 * math.sin(2 * math.pi * 0.5 * i / RATE))
        * (math.sin(2 * math.pi * freq * i / RATE) + 0.7 * math.sin(2 * math.pi * (freq * 1.005) * i / RATE))
        for i in range(n)
    ]


def mix(*parts):
    n = max(len(p) for p in parts)
    out = [0.0] * n
    for p in parts:
        for i, v in enumerate(p):
            out[i] += v
    return out


def write(name, samples):
    path = os.path.join(OUT, name)
    peak = max(1e-9, max(abs(v) for v in samples))
    scale = 0.85 / peak if peak > 0.85 else 1.0
    data = b"".join(struct.pack("<h", max(-32768, min(32767, int(v * scale * 32767)))) for v in samples)
    with open(path, "wb") as f:
        f.write(data)
    print(f"{name}: {len(data) // 2} samples, {len(data) / 2 / RATE:.2f} s, {len(data)} B")


def main():
    os.makedirs(OUT, exist_ok=True)

    # 0 «Сигнал»: two short high beeps, pause, repeat — the classic phone alarm.
    beep = tone(1046.5, 0.18, amp=0.5, harmonics=(1.0, 0.25))
    beat = beep + silence(0.10) + beep
    write("alarm0.pcm", beat + silence(0.62) + beat + silence(0.62))

    # 1 «Мягкий»: rising major arpeggio, long soft notes, one loop per 2 s.
    soft = [(523.25, 0.34), (659.25, 0.34), (783.99, 0.34), (1046.5, 0.34)]
    seq = []
    for f, d in soft:
        seq += tone(f, d, amp=0.22, attack=0.04, release=0.18, harmonics=(1.0, 0.3, 0.12))
    write("alarm1.pcm", seq + silence(0.30))

    # 2 «Радио»: a tremolo pad with a slow swell, no sharp edges.
    pad = ambient(1.55, 440.0, amp=0.30)
    swell = ambient(1.55, 659.25, amp=0.12)
    write("alarm2.pcm", mix(pad, swell) + silence(0.45))


if __name__ == "__main__":
    main()
