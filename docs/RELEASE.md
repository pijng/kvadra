# Релиз прошивки

OTA-обновление устроено на GitHub Releases: плата читает последний релиз, сравнивает версию и
скачивает `ota.bin` (см. [`STORE.md`](STORE.md)). Релиз собирает
`.github/workflows/release.yml` по тегу `fw-v*`.

## Выпустить версию

1. Поднять версию в `firmware/CMakeLists.txt` (`set(PROJECT_VER "0.6.1")`) и закоммитить — эта
   версия показывается в «Настройки → Система → Версия» и сравнивается платой с релизом.
2. Поставить тег (сообщение тега попадёт в заметки к релизу) и отправить его:

```bash
git tag -a fw-v0.6.1 -m "Экран обновления, подпись образов"
git push origin fw-v0.6.1
```

Тег обязан совпадать с `PROJECT_VER`: `fw-v0.6.1` ↔ `0.6.1`, иначе workflow падает на первой
проверке. Ничего собирать вручную не нужно.

## Что делает workflow

Образ `espressif/idf:release-v5.5`, шаги:

1. Проверяет, что `PROJECT_VER` совпадает с тегом.
2. `tools/build_firmware.sh`: `idf.py build`, затем `merge_bin` → 16 МБ `flash_image.bin`
   (для USB). Приложений в `apps/` нет, поэтому zig не нужен — `build_wasm_apps.py` только
   создаёт пустой `/storage`.
3. `firmware/build/amoled216.bin` копируется в `ota.bin` и подписывается ключом из секрета
   `OTA_PRIVATE_KEY`: `openssl dgst -sha256 -sign keys/ota_private.pem -out ota.sig ota.bin`.
4. Пишет `sha256.txt` для `ota.bin` и `flash_image.bin`.
5. Создаёт GitHub Release с `ota.bin`, `ota.sig`, `flash_image.bin`, `sha256.txt`;
   заметки — сообщение тега плюс список коммитов с прошлого тега.

## Секрет GitHub

Settings → Secrets and variables → Actions → New repository secret:

- **Name**: `OTA_PRIVATE_KEY`
- **Secret**: всё содержимое `keys/ota_private.pem`, включая строки
  `-----BEGIN EC PRIVATE KEY-----` / `-----END EC PRIVATE KEY-----` и переводы строк.

Приватный ключ в репозиторий не попадает (`keys/` в `.gitignore`). Плата доверяет только
публичному ключу `OTA_PUBLIC_KEY` в `firmware/components/os/ota_pubkey.h`: образ, подписанный
другим ключом, отклоняется («Подпись не совпала»). Смена ключа требует новой прошивки с новым
`ota_pubkey.h` — по воздуху такую прошивку уже не поставить.

## Проверить подпись локально

```bash
openssl ec -in keys/ota_private.pem -pubout -out /tmp/ota_public.pem
openssl dgst -sha256 -verify /tmp/ota_public.pem -signature ota.sig ota.bin
# Verified OK
```

`sha256.txt` сверяется командой `sha256sum -c sha256.txt` рядом со скачанными файлами.

## Если плата не загрузилась после обновления

Откат автоматический: новая прошивка должна подтвердить удачную загрузку, иначе загрузчик
возвращается в предыдущий раздел (`ota_0`/`ota_1`). Если не помогло — прошить по USB полным
образом из релиза:

```bash
python -m esptool --chip esp32s3 write_flash 0x0 flash_image.bin
```

`flash_image.bin` перезаписывает и таблицу разделов, и оба слота, поэтому это восстановление
«как с завода»; пользовательские данные в `/storage` при этом теряются.
