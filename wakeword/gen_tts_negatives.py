#!/usr/bin/env python3
"""Generate synthetic Russian speech negatives (fallback for CV/Golos).

Used only when the planned natural-speech corpora are unavailable: the same
TTS voices as the positives read neutral Russian sentences.  This teaches the
model that these *words* are not wake words, but it shares speakers with the
positives, so it is a temporary stand-in.

Output: work/audio/tts_neg/{training,validation,testing}/*.wav
"""

from __future__ import annotations

import multiprocessing as mp
import sys
from pathlib import Path

import gen_dataset as gd
import gen_positives as gp

SENTENCES = [
    "Сегодня на улице прохладно и ветрено.",
    "Включи пожалуйста свет в коридоре.",
    "Мне нужно купить хлеб и молоко.",
    "Завтра утром будет собрание.",
    "Открой окно, здесь очень душно.",
    "Который сейчас час?",
    "Мы поедем на дачу в субботу.",
    "Не забудь позвонить маме.",
    "На столе лежит синяя папка.",
    "Я люблю пить чай с лимоном.",
    "Поезд отправляется через двадцать минут.",
    "Где находится ближайшая аптека?",
    "Этот фильм мне совсем не понравился.",
    "Давай встретимся возле метро.",
    "В комнате работает телевизор.",
    "Спасибо большое за помощь.",
    "Пожалуйста, говорите немного медленнее.",
    "На кухне пахнет свежим кофе.",
    "Мы долго гуляли по парку.",
    "Курс доллара снова вырос.",
    "У меня болит голова с утра.",
    "Приготовь что-нибудь на ужин.",
    "В библиотеке было тихо и прохладно.",
    "Он работает программистом в большой компании.",
    "Сколько стоит эта книга?",
    "Дети играют во дворе.",
    "Я забыл ключи дома.",
    "Позвони мне, когда приедешь.",
    "На небе появились тёмные тучи.",
    "Мы смотрели интересный документальный фильм.",
    "Врач сказал пить больше воды.",
    "Эта дорога ведёт к вокзалу.",
    "Можно мне ещё немного супа?",
    "Я не понимаю этот вопрос.",
    "Магазин закрывается в девять вечера.",
    "Наш самолёт задерживается на час.",
    "Она любит читать перед сном.",
    "В городе открылся новый музей.",
    "Пожалуйста, закрой дверь.",
    "Мы живём на пятом этаже.",
    "Сегодня отличная погода для прогулки.",
    "Я потерял свой телефон.",
    "Это задание оказалось слишком сложным.",
    "В парке много людей и собак.",
    "Куда вы собираетесь поехать летом?",
    "Мне нравится эта песня.",
    "Он опоздал на встречу на полчаса.",
    "На завтрак я обычно ем кашу.",
    "В офисе установили новое оборудование.",
    "Покажи мне фотографии из отпуска.",
    "Мы обсудили план на следующую неделю.",
    "Автобус остановился прямо у дома.",
    "Она купила билеты в театр.",
    "На улице начинается дождь.",
    "Я забыл, как называется этот фильм.",
    "Пожалуйста, подождите несколько минут.",
    "В холодильнике осталось немного сыра.",
    "Он говорит по-русски очень хорошо.",
    "Нам нужно закончить работу до пятницы.",
    "Эта история закончилась неожиданно.",
]


def gen_voice(task):
    spec, repeat, root, sentences = task
    voice = gp.make_voice(spec, gp.load_silero() if spec.startswith("silero:") else None)
    split = gd.split_of(spec)
    out = root / split
    out.mkdir(parents=True, exist_ok=True)
    made = skipped = 0
    for r in range(repeat):
        for i, text in enumerate(sentences):
            path = out / f"{voice.slug}__ttsneg__{r:02d}__{i:03d}.wav"
            if path.exists():
                skipped += 1
                continue
            gd._synth_one(voice, text, path, f"ttsneg|{spec}|{r}|{i}")
            made += 1
    return spec, split, made, skipped


def main() -> int:
    global SENTENCES
    import argparse

    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=5, help="passes over the sentence list")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--root", type=Path, default=gp.WORK / "audio" / "tts_neg")
    ap.add_argument("--texts", type=Path, default=None, help="one sentence per line (default: built-in list)")
    args = ap.parse_args()
    global SENTENCES
    if args.texts:
        SENTENCES = [ln.strip() for ln in args.texts.read_text().splitlines() if ln.strip()]
    print(f"{len(SENTENCES)} sentences x {args.repeat} x voices")
    specs = gd.all_voices()
    tasks = [(s, args.repeat, args.root, list(SENTENCES)) for s in specs]
    with mp.Pool(min(args.jobs, len(tasks)), initializer=gd._init_worker) as pool:
        for res in pool.imap_unordered(gen_voice, tasks):
            print("  ", res, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
