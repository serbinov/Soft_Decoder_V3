# ADDITIPUS AURA-X (Soft_Decoder_V3) — аппаратно-программная архитектура

Референс-документ по прошивке `firmware/`. Содержит всё, что нужно, чтобы
без «раскопок» вносить доработки: состав железа, карту выводов, распределение
периферии и памяти, список задач, компоненты и их взаимодействие, настройки,
REST API и ресурсы.

Версия прошивки: **0.39** (`version.txt` — единственный источник; попадает в
веб-страницу, CV7 и OTA-образ).
Целевой чип: `esp32-s3` (плата ESP32-S3-DevKitC-1), фреймворк ESP-IDF
`6.0`. Язык: C (C11), без C++.

---

## 1. Что это за устройство

DCC-декодер для модели железной дороги с:

- приёмом DCC с рельсов (GPIO-вход, программный разбор полупериодов);
- управлением двигателем (DRV8870, ШИМ + регулирование по противо-ЭДС/BEMF);
- до 20 звуковых голосов (I2S → MAX98357A), звуки лежат на внешней NOR;
- 9 световых/AUX-выходами (F0F, F0R, AUX1..AUX7) с эффектами;
- веб-интерфейсом (точка доступа Wi-Fi + встроенная страница + REST API);
- хранением настроек в NVS, звуков — в LittleFS на внешней NOR;
- обновлением по OTA и «провижинингом» звуков по UART.

Управление может идти либо с рельсов (DCC), либо из веба
(`control_source`). Для рельсов CV29.bit2 разрешает обнаружение DC после
отсутствия DCC; сам установленный бит не переключает цифровой поток в DC.

---

## 2. Аппаратная платформа

### 2.1 Микроконтроллер

| Параметр | Значение |
|---|---|
| МК | ESP32-S3FH4R2 (по мастер-документу, `pinmap.h:6`) |
| Ядра | 2 × Xtensa LX7 |
| Тактовая частота | **160 МГц** (`CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=160`; 240 доступно, не используется ради нагрева/потребления) |
| Встроенная flash | **4 МБ** (`CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y`) |
| Встроенная PSRAM | **2 МБ, включена** как heap (quad, 80 МГц; `CONFIG_SPIRAM=y`) |
| Целевой чип | `esp32s3` (плата ESP32-S3-DevKitC-1; микросхема на плате — S3FH4R2) |
| Режим загрузки flash | DIO @ 80 МГц |

> Важно: конфигурация чипа задаётся таргетом `esp32s3` и `sdkconfig.defaults`.
> Размер встроенной flash (4 МБ) и границы приложения определяют
> `CONFIG_ESPTOOLPY_FLASHSIZE_4MB` и таблица разделов (`partitions.csv`).

### 2.2 Питание, сброс, защита

- Brownout-детектор ESP-IDF включён (уровень 7). При просадке питания на
  старте двигателя в логе будет `BROWNOUT` в `esp_reset_reason()`.
  После такого сброса движение запрещено, пока локомотиву не дадут скорость 0
  (со станции или из веба). Команда станции «стоп всем» запрет не снимает.
- Аппаратная защита по току: `PIN_CURRENT_SENSE` (GPIO7) — вход внешнего
  компаратора; **кодом не читается** (защита чисто аппаратная).
- Core dump включён в отдельный раздел (`CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y`).
- OTA rollback включён (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`): новая
  прошивка стартует как PENDING_VERIFY и подтверждается в конце `app_main`
  (`esp_ota_mark_app_valid_cancel_rollback()`); аварийный старт откатывает её.
- Boot-safe при старте: hook 2-й ступени загрузчика
  (`bootloader_components/board_boot_safe`, `bootloader_before_init`) прижимает
  актуаторы (IN1/IN2, AUX, SD_MODE, I2S, ACK) к 0 сразу после ROM; затем первым
  действием `app_main` вызывается `board_boot_safe()`. Пины flash/PSRAM, USB,
  UART0 и внешней NOR не трогаются. Остаточное high-Z окно — только ROM
  (~20–40 мс), закрывается внешними pull-down. Соответствие маски и
  `pinmap.h` проверяет `test/test_boot_safe_pins.py`.
  HIL-процедура: docs/HIL_BOOT_SAFE.md.
- Power management выключен: light sleep «усыплял» бы радио AP
  (загрузка падала до ~2 КБ/с), см. `sdkconfig.defaults`.

### 2.3 Карта выводов (`components/pinmap/include/pinmap.h`)

| GPIO | Обозначение | Назначение |
|---|---|---|
| 12 | `PIN_MOTOR_IN1` | Драйвер двигателя DRV8870, IN1 (PWM, LEDC ch0) |
| 11 | `PIN_MOTOR_IN2` | Драйвер двигателя DRV8870, IN2 (PWM, LEDC ch1) |
| 9 | `PIN_DCC_IN` | DCC-сигнал с рельсов (вход, прерывание по фронту) |
| 3 | `PIN_ACK_LOAD` | Service-mode ACK (импульс ~6 мс, NMRA) |
| 4 | `PIN_BEMF1` | ADC1_CH3 — ЭДС двигателя, плечо 1 |
| 5 | `PIN_BEMF2` | ADC1_CH4 — ЭДС двигателя, плечо 2 |
| 6 | `PIN_RAIL_SENSE` | ADC1_CH5 — делитель напряжения рельсов |
| 7 | `PIN_CURRENT_SENSE` | Вход аппаратной защиты по току (не используется кодом) |
| 34 | `PIN_AUDIO_BCLK` | I2S BCLK (MAX98357A) |
| 35 | `PIN_AUDIO_WS` | I2S WS/LRCK |
| 33 | `PIN_AUDIO_DOUT` | I2S данные |
| 37 | `PIN_AUDIO_SD_MODE` | MAX98357A SD_MODE: держится в 1 (усилитель включён) |
| 13 | `PIN_STORAGE_CS` | CS внешней NOR (SPI2) |
| 16 | `PIN_STORAGE_SCK` | SCK внешней NOR |
| 15 | `PIN_STORAGE_MOSI` | MOSI внешней NOR |
| 14 | `PIN_STORAGE_MISO` | MISO внешней NOR |
| 10 | `PIN_AUX_F0F` | Передний свет (LEDC ch2) |
| 46 | `PIN_AUX_F0R` | Задний свет (LEDC ch3) |
| 41 | `PIN_AUX1` | AUX1 (LEDC ch4) |
| 40 | `PIN_AUX2` | AUX2 (LEDC ch5) |
| 1 | `PIN_AUX3` | AUX3 (LEDC ch6) |
| 36 | `PIN_AUX4` | AUX4 (LEDC ch7) |
| 42 | `PIN_AUX5` | AUX5 (MCPWM0A) |
| 39 | `PIN_AUX6` | AUX6 (MCPWM0B) |
| 38 | `PIN_AUX7` | AUX7 (MCPWM1A) |
| 17 | `PIN_I2C_SDA` | I2C SDA — **зарезервирован, кодом не используется** |
| 18 | `PIN_I2C_SCL` | I2C SCL — **зарезервирован, кодом не используется** |

`pinmap_validate()` (`components/pinmap/src/pinmap.c`) проверяет, что среди
используемых выводов нет недоступных на ESP32-S3 GPIO22/23/24/25, нет значений
вне 0..48 и нет дублей. Вызывается первым делом в `app_main`.

### 2.4 Распределение периферийных блоков

| Блок ESP32-S3 | Что занимает | Параметры |
|---|---|---|
| LEDC timer 0, каналы 0–1 | Мотор (IN1/IN2) | 10 бит, 20 кГц |
| LEDC timer 1, каналы 2–7 | F0F, F0R, AUX1..AUX4 | 8 бит, 20 кГц |
| MCPWM unit 0, timer 0 (op A/B) | AUX5, AUX6 | 20 кГц |
| MCPWM unit 0, timer 1 (op A) | AUX7 | 20 кГц |
| I2S0 (TX, master) | Аудио → MAX98357A | 16 бит, моно, 22050 Гц |
| ADC1 | BEMF1/BEMF2/RAIL_SENSE | 12 бит, atten 12 дБ (0…~3.1 В) |
| SPI2_HOST | Внешняя NOR (W25Q128, ZD25Q128C и др.) | 40 МГц Fast Read, авто-fallback |
| Wi-Fi radio | SoftAP / STA | канал 1/6/11, WPA2/Open, TX power 5..20 dBm |
| GPIO ISR (level 3) | DCC-вход (GPIO9) | ANYEDGE, сервис ставится на CPU1 |

Почему AUX5..AUX7 на MCPWM: у ESP32-S3 всего 8 каналов LEDC, из них 0–1 заняты
мотором; 6 каналов (2–7) уходят на F0F/F0R/AUX1..AUX4, остальные три выхода
сделаны на MCPWM.

---

## 3. Память и разделы

### 3.1 Внутренняя flash 4 МБ (`partitions.csv`)

| Раздел | Тип | Смещение | Размер | Назначение |
|---|---|---|---|---|
| `nvs` | data/nvs | 0x009000 | 64 КБ | настройки, CV и пр. |
| `phy_init` | data/phy | 0x019000 | 4 КБ | калибровка RF |
| `otadata` | data/ota | 0x01A000 | 8 КБ | выбор OTA-слота |
| `ota_0` | app | 0x020000 | 1920 КБ | приложение (текущий образ) |
| `ota_1` | app | 0x200000 | 1920 КБ | приложение (OTA-приёмник) |
| `coredump` | data/coredump | 0x3E0000 | 128 КБ | core dump |

Таблица разделов на смещении 0x8000 (`CONFIG_PARTITION_TABLE_OFFSET`). Между
`otadata` (конец 0x01C000) и `ota_0` (0x020000) — выравнивающая пауза 16 КБ.
Внутреннего `userdata`/fallback **нет**: звуки хранятся только на внешней NOR;
без неё устройство работает с отключённым звуком.

### 3.2 Внешняя NOR 16 МБ

- Микросхема на SPI2 (GPIO13/16/15/14), обычно W25Q128 или ZD25Q128C
  (16 МБ, взаимозаменяемые SPI-NOR). Драйвер определяет JEDEC ID; для
  неизвестных производителей ESP-IDF использует generic-драйвер.
- Запуск перебирает профили 40 МГц Fast Read → 40/20 МГц Slow Read →
  10 МГц Slow Read: если конкретный чип не держит быстрый режим, шина
  понижается, а не отключает звук. JEDEC ID и объём пишутся в лог.
- Регистрируется как раздел с меткой `ext_userdata` на весь объём
  (`components/storage/src/storage.c`, `EXT_PARTITION_SIZE = 16 МБ`).
- Форматируется в **LittleFS** и монтируется в `/userdata`.
- Если внешняя NOR не отвечает или mount не удался — прошивка **не форматирует**
  её автоматически (чтобы не потерять звуки) и продолжает работу с отключённым
  звуком (внутреннего fallback нет). Backend смотрится в `storage_get_backend()`
  (`STORAGE_BACKEND_EXTERNAL_NOR`/`STORAGE_BACKEND_NONE`) и выводится в лог.
- Формат внешней NOR выполняется только явно — при провижининге
  (`storage_format()`).

### 3.3 NVS

Пространство имён `decoder`. CV хранятся в одном versioned `cv_record`: header,
513 байт и CRC32. Legacy `cv` + `cv_crc` (FNV-1a, несмотря на старое имя)
читаются при миграции и сохраняются, но будущие записи идут в новый record.
Остальные ключи — `components/settings/src/settings.c`.

Рядом со звуками на внешней NOR лежит **манифест** `/userdata/audio/tracks.txt`
(список слотов + карта F↔AUX). Он перезаписывается при любом изменении этих
метаданных и читается при отсутствующих/невалидных данных NVS — так имена, категории и карта F↔AUX
переживают полный сброс (см. §15).

### 3.4 RAM

- Встроенная SRAM ESP32-S3 — 512 КБ, из них под приложение доступно
  ~320 КБ DRAM (IDF считает от 327 680 Б).
- **PSRAM 2 МБ включена** (`CONFIG_SPIRAM=y`, quad, 80 МГц) и отдаётся в heap:
  крупные аллокации уходят в PSRAM, мелкие остаются во внутренней DRAM.
- Точные цифры — в разделе 17.

---

## 4. Программная среда и инструменты

### 4.1 Стек

| Слой | Версия/инструмент |
|---|---|
| SDK | ESP-IDF **6.0** |
| ОСРВ | FreeRTOS (в составе IDF), тик 1000 Гц (`CONFIG_FREERTOS_HZ=1000`) |
| Сборщик | ESP-IDF (`idf.py`), CMake + Ninja |
| Компилятор | `xtensa-esp32s3-elf-gcc` (GCC 15.2) |
| Оптимизация | `-Os` (`CONFIG_COMPILER_OPTIMIZATION_SIZE`), Picolibc |
| Хранилище | esp_littlefs (вкомпилированный компонент) |
| Веб-сервер | esp_http_server |
| Сеть | esp_wifi (точка доступа или клиент), lwIP, esp_netif |
| Core dump | espcoredump → flash |

Зависимости компонентов заданы в `components/*/CMakeLists.txt` (см. раздел 6).

### 4.2 Сборка и прошивка

Стандартный проект ESP-IDF: `CMakeLists.txt` → `project(soft_decoder_v3)`,
таргет `esp32s3`, разделы — `partitions.csv`, база настроек —
`sdkconfig.defaults`. Нужен ESP-IDF **6.0.x**; путь задаётся через
`$env:IDF_PATH`, `-IdfPath` или файл `firmware\.idf_path`.

Команды (из каталога `firmware/`):

```
.\idf_build.ps1                     # сборка (idf.py build)
.\idf_build.ps1 -Flash              # сборка + прошивка (автопоиск COM)
.\idf_build.ps1 -Erase -Flash       # полное стирание чипа + прошивка
idf.py size                         # размер образа
```

Готовые bat/ps1-обёртки в корне `firmware/`:

| Скрипт | Назначение |
|---|---|
| `flash_firmware_and_sounds.bat [COMx] [erase]` | Прошивка + заливка всей папки `SOUND` пакетом `.asp` на внешнюю NOR (внешняя NOR всегда стирается; `erase` дополнительно чистит внутреннюю flash/NVS) |
| `build_ota_with_sounds.ps1` | Сборка составного OTA-контейнера (прошивка + до 20 звуков); при большей папке — прошивка и пакет `.asp` двумя файлами |
| `provision_sounds.ps1` | Заливка звуков по UART: до 20 — по слотам, больше — пакетом `.asp` |
| `read_bemf.ps1` | Чтение коэффициентов BEMF по UART, опц. запись в `bemf_cal_base.h` |
| `bump_version.bat` / `tools/bump_version.ps1` | Инкремент версии в `version.txt` |

Первичная настройка окружения — `setup.ps1` в корне репозитория: находит или
ставит ESP-IDF 6.0, пишет `firmware\.idf_path`, ставит расширения VS Code и
делает первую сборку. В VS Code доступны задачи `ESP-IDF: build / flash /
flash + monitor / erase + flash / fullclean` и `Host tests`.

### 4.3 Генерация веб-страницы и ассетов редактора

`tools/gen_web_html.py` вызывается из CMake (`components/web/CMakeLists.txt`)
до сборки `web.c`:

- читает `firmware/web_ui.html` (единственный источник страницы);
- вырезает HTML-комментарии, схлопывает переводы строк и пробелы (безопасный
  сабсет — в исходнике нельзя использовать `//`-комментарии JS, многострочные
  шаблонные литералы и двойные пробелы внутри строк);
- подставляет `__VERSION__` из `version.txt`;
- сжимает страницу gzip (`mtime=0`) и пишет `s_page_html[]`, `s_page_html_gz[]`,
  `WEB_FW_VERSION` и `WEB_HTML_ETAG`;
- перезаписывает файл только при реальном изменении, чтобы не пересобирать `web.c`.

`root_handler` отдаёт gzip при `Accept-Encoding: gzip` (150 КБ → ~43 КБ) и
поддерживает `If-None-Match`/304, поэтому повторное открытие страницы не
скачивает её заново. Библиотека звуков в UI загружается лениво при открытии
раздела «Звуки», а не при каждом старте страницы.

> Правите веб-интерфейс **только** в `web_ui.html`, не в `web_html.h`.

Офлайн-редактор блоков (`/sound-editor/`) собирается отдельно и попадает в
прошивку как gzip-ассеты. `tools/gen_sound_editor.py` на каждом шаге сборки:

- сверяет `sound_editor/public/` и `sound_editor/scripts/` с хэшами в
  `sound_editor/dist/build-inputs.json` и останавливает сборку, если исходник
  изменился без пересборки бандла (`npm run build` в `sound_editor/`);
- читает `sound_editor/dist/blocks.html` и остальные ассеты, сжимает их gzip
  и пишет `sound_editor_assets.c` в build-каталог (лимит 512 КБ gzip);
- перезаписывает файл только при изменении, чтобы не пересобирать `web.c`.

Сам бандл (`dist/`) коммитится, поэтому чистая сборка не требует Node.js.
Подробности — `docs/sound_blocks_editor.md`.

### 4.4 Нативные тесты (без железа)

`test/run_tests.ps1` собирает тест-наборы обычным `gcc` (или TCC) вместе с
Unity и гоняет на ПК. Компоненты подключаются «белым ящиком» (`#define static`
снимается вокруг include `.c`), ESP-IDF подменяется заглушками в
`test_libs/teststubs/`.

```
powershell -ExecutionPolicy Bypass -File test\run_tests.ps1
powershell -ExecutionPolicy Bypass -File test\coverage.ps1            # gcov, union по строкам
powershell -ExecutionPolicy Bypass -File test\coverage.ps1 -Only test_web
```

Наборы: 20 C-наборов (`test_dcc`, `test_settings`, `test_motor`, `test_auxio`,
`test_web_util`, `test_track`, `test_audio`, `test_pinmap`,
`test_track_manifest`, `test_storage`, `test_track_recover`, `test_provision`,
`test_selftest`, `test_web`, `test_sound_graph`, `test_sound_graph_store`,
`test_audio_pack`, `test_main`, `test_concurrency`, `test_motor_concurrency`)
и 10 Node/Python-скриптов (`test_web_ui`, `test_blocks_editor`,
`test_pack_integration`; `test_no_sync_conflicts`, `test_sound_editor_assets`,
`test_release_artifacts`, `test_pack_crypto`, `test_dcc28_sound_parity`,
`test_boot_safe_pins`, `test_ota_compat`), а также
`web_preview/test_mock_pack.py`.
Итог 2026-12-25 (версия 0.39): **1173 C-теста (20 наборов) PASSED**;
Node — **152 теста** (57 web UI, 86 block editor, 9 pack integration), Python —
**35 тестов** в семи наборах, preview-mock self-check — PASS. Всего 1360
автотестов, плюс preview self-check.

Покрытие (`test\coverage.ps1`, gcov, union по строкам, 2026-12-25): **95,5 % —
13891 из 14553 исполняемых строк** first-party исходников, попавших в host-сборки.
Скрипт обходит все 20 C-наборов, включая `test_concurrency` и
`test_motor_concurrency` (они собираются с `-DMOCK_FREERTOS_REAL_SYNC`).
Слабее всего покрыты `web_pack.c` (84,2 %), `provision.c` (85,3 %),
`web_http.c` (88,2 %), `track_recover.c` (88,7 %), `web_wifi.c` (90,4 %);
`sound.c` — 98,5 %, `web_audio_lib.c` — 96,4 %,
`web_audio_api.c` — 95,4 %. Исходники, не включённые в эти сборки
(RTOS/аппаратная обвязка), в отчёт не входят; показатель не означает покрытие
всех ветвей или аппаратного поведения.

Для Linux/CI: `bash test/run_tests.sh`; ASan+UBSan — `bash test/run_tests.sh
--sanitize` (workflow `.github/workflows/host-tests.yml`).

При добавлении нового набора обновляйте include-пути и список наборов во всех
скриптах (`run_tests.ps1`, `run_tests.sh`, `coverage.ps1`). Частично исполненные
строки (gcov `N*`) считаются покрытыми. ASan/UBSan запускаются в CI через
`run_tests.sh --sanitize`; на Windows `-Sanitize` требует toolchain с
`libasan`/`libubsan`.

Заглушки с инъекцией отказов (`test_libs/teststubs/stubs.c`): `mock_sem_take_fail`,
`mock_mutex_create_fail`, `mock_nvs_*`, `mock_task_create_*`, `mock_adc_unit_new_ok`/`mock_adc_config_ok`, `mock_mcpwm_*`,
`mock_i2s_*`, `mock_queue_*`, `mock_gpio_isr_install_err`, `mock_uart_*`,
`mock_usbjtag_*`, `mock_ota_*`, `mock_spi_*`, `mock_flash_*`, `mock_lfs_*`,
`mock_partition_register_err`, а также `mock_timer_now_us`/мок UART
(`mock_uart_feed`/`mock_uart_tx`/`mock_uart_reset`). Для `test_web` дополнительно
`web_stubs.c`: host-shim `esp_http_server` (скриптованные запросы, захват
ответа, таблица маршрутов), заглушки `esp_wifi`/`esp_netif`/`esp_event`/`lwip`,
инъекция OOM (`mock_web_malloc/calloc`) и отказов `fsync`/`fwrite`/`fflush`/
`fclose`.

Тест-хуки в коде для ограничения бесконечных циклов (в проде = 0, «вечно»):
`s_iter_cap` (track), `s_fx_iter_cap` (auxio), `s_mix_iter_cap` (audio),
`s_motor_iter_cap` (motor), `s_dcc_iter_cap`/`s_ack_iter_cap` (dcc),
`s_listen_iter_cap` (provision),
`s_autooff_iter_cap`/`s_dns_iter_cap`/`s_pipe_iter_cap` (web). Переопределяемые
для host пути: `MANIFEST_DIR` (track_manifest), `STORAGE_MOUNT_POINT` (storage),
`PROV_AUDIO_DIR`/`PROV_MKDIR` (provision), `WEB_USERDATA_DIR`/`WEB_AUDIO_DIR`
(web), `SELFTEST_TMP_PATH` (selftest).

HIL по железу (нужна подключённая плата): `test/hil/run_hil.ps1` шлёт
`SELFTEST` через USB-Serial-JTAG/UART0 и парсит `TEST <name> PASS|FAIL|SKIP`;
с `-Actuate` проверяет AUX и звук, `-Sweep` — все F0..F28 и все AUX,
`-MotorSpeed N` — мотор. `test/hil/run_hil_web.ps1` дополнительно прогоняет
веб/REST-эндпоинты через SoftAP (при заданном пароле — параметр `-ApPass`).
Веб-HIL для мотора проверяет только `speed=0`. Ответ `HIL-MOTOR-OK`
подтверждает выполнение команды, а не измеренные обороты. PASS host/HIL
не доказывает физическое вращение и устойчивость BEMF на реальном двигателе.
См. §6 `selftest` и §16.

---

## 5. Структура проекта

```
firmware/
├─ idf_build.ps1             сборка/прошивка через idf.py
├─ partitions.csv            таблица разделов
├─ sdkconfig.defaults        базовые настройки IDF
├─ sdkconfig                 итоговый sdkconfig (генерируется)
├─ version.txt               версия для сборки (единственный источник)
├─ CMakeLists.txt            project(soft_decoder_v3)
├─ web_ui.html               исходник веб-страницы (single-file)
├─ ARCHITECTURE.md           референс-документ (этот файл)
├─ main/
│  ├─ CMakeLists.txt
│  └─ app_main.c             точка входа, колбэки DCC, safety-задача
├─ components/
│  ├─ pinmap/                карта выводов + валидация
│  ├─ settings/              NVS: конфиг, CV, треки, карты, AUX, BEMF + манифест метаданных
│  ├─ storage/               LittleFS: внешняя NOR (без внутреннего fallback)
│  ├─ dcc/                   разбор DCC, service/ops mode, consist
│  ├─ motor/                 DRV8870 ШИМ + BEMF-PID + калибровка
│  ├─ track/                 рельсовый ADC, DC-режим
│  ├─ audio/                 20-голосый микшер → I2S, управляемый rate/фейд
│  ├─ sound/                 графовый звуковой движок (JSON-схема, раннер, store)
│  ├─ auxio/                 9 световых выходов + эффекты
│  ├─ web/                   Wi-Fi AP, HTTP, REST API, журнал, веб-контент
│  ├─ provision/             UART-провижининг звуков, BEMF/HIL-консоль
│  ├─ selftest/              встроенный SELFTEST (консоль) для HIL по USB
│  └─ esp_littlefs/          сторонний компонент LittleFS
├─ docs/                     sound_scheme.md, sound_pack.md,
│                            sound_blocks_editor.md, cv_sound.md,
│                            known_issues.md
├─ sound_editor/             офлайн-редактор блоков: public/ + scripts/,
│                            dist/ (собранный бандл коммитится)
├─ tools/                    gen_web_html.py, gen_sound_editor.py,
│                            pack_sounds.py, release_artifacts.py,
│                            bump_version.ps1, gen_flash_readme.ps1
├─ test/                     нативные тесты: run_tests.ps1, coverage.ps1,
│                            test_web_ui.js, test_release_artifacts.py,
│                            test_sound_editor_assets.py, hil/
├─ test_libs/teststubs/      заглушки ESP-IDF для тестов
└─ *.bat / *.ps1             скрипты сборки/прошивки/провижининга/звуков
```

В **корне репозитория** (`Soft_Decoder_V3/`): `setup.ps1` (автонастройка
окружения), `.vscode/` (задачи и IntelliSense VS Code), `CHANGELOG.md`
(хронология; строка за коммит добавляется автоматически хуком), `.githooks/` +
`setup_git_hooks.bat` (git-хуки), `README.md`, `release/`,
`release/flash_download_tool/`, `SOUND/` (исходные WAV), `web_flasher/`
(веб-панель прошивки), `web_preview/` (mock-сервер для `web_ui.html`).

---

## 6. Компоненты прошивки

Каждый компонент — статическая библиотека ESP-IDF. Ниже: назначение, ключевые
файлы/API, зависимости (из `CMakeLists.txt`), создаваемые задачи.

### pinmap
- Файлы: `src/pinmap.c`, `include/pinmap.h`.
- Роль: все номера GPIO в одном месте + `pinmap_validate()`.
- Зависимости: нет. Задачи: нет.

### settings (`components/settings`)
- Файлы: `src/settings.c`, `src/track_manifest.c`, `include/settings.h`.
- Роль: NVS-хранилище: конфиг устройства, versioned CV record с CRC32,
  список треков, категории слотов, карта функций, конфиг AUX, калибровка BEMF и
  флаг включения BEMF. Отложенная запись (`settings_save_deferred` + фоновый
  `settings_pending_flush`) ставит изменения в RAM; NVS setters выполняет
  отдельный persistence worker. Ошибки сохраняют dirty и ограниченный retry.
  `track_manifest.c` дублирует список треков + карту F↔AUX в
  `/userdata/audio/tracks.txt`; manifest v3 различает missing и intentional
  empty stores, а незавершённый recovery повторяет все metadata keys.
- API: `settings_load/save`, `settings_cv_*`, `settings_tracks_*`,
  `settings_track_cats_*`, `settings_func_map_*`, `settings_aux_cfg_*`,
  `settings_bemf_cal_*`, `settings_bemf_use_*`, `settings_factory_reset`,
  `settings_manifest_sync/load`.
- Зависимости: `nvs_flash`, `esp_timer`. Задачи: нет (синхронно).

### storage (`components/storage`)
- Файлы: `src/storage.c`, `include/storage.h`.
- Роль: регистрация внешней SPI-NOR как `ext_userdata`, LittleFS-монтирование в
  `/userdata`, форматирование, бенчмарк, `storage_get_free_bytes()`. Внутреннего
  fallback нет: без внешней NOR `storage_mount()` возвращает ошибку, но не
  фатален (`STORAGE_BACKEND_NONE`), звук просто отключён.
- API: `storage_init/mount/format`, `storage_erase_chip`, `storage_get_backend`, `storage_get_free_bytes`.
- Зависимости: `spi_flash esp_partition esp_littlefs vfs esp_driver_spi nvs_flash pinmap esp_timer`.
- Задачи: нет.

### dcc (`components/dcc`)
- Файлы: `src/dcc.c`, `include/dcc.h`.
- Роль: разбор DCC из полупериодов. ISR level-3 на GPIO9 кладёт длительности
  полупериодов в очередь (256); задача `dcc_task` (CPU1, prio 10) собирает
  пакеты: адресация, скорость 14/28/128 (28 ступеней по S-9.2: коды 0–1 стоп,
  2–3 e-stop, 4–31 ступени 1–28), функции F0..F28, Service Mode
  (Direct/Bit), Ops Mode, consist CV19, broadcast reset/estop, таймаут по CV11.
  Наружу — колбэки (скорость, функция, запись/чтение CV, reset).
- API: `dcc_init`, `dcc_reload_config`,
  `dcc_register_*_cb`, `dcc_last_packet_us`, `dcc_service_ack`.
- Зависимости: `esp_driver_gpio esp_timer pinmap`.
- Задачи: **`dcc`**, стек 8192, prio 10, ядро 1; **`dcc_ack`**, стек 2048,
  prio 5 — выдаёт импульс service-mode ACK, чтобы задача разбора не блокировалась
  на 6 мс; пин ACK конфигурируется один раз в `dcc_init()`.

### motor (`components/motor`)
- Файлы: `src/motor.c`, `include/motor.h`, `include/bemf_cal_base.h`.
- Роль: ШИМ мотора, разгон/торможение CV3/CV4, кикстарт CV65, кривая скорости
  CV2/CV5/CV6 или таблица CV67..94. BEMF — **необязательный слой коррекции**:
  базовый ШИМ всегда считается open-loop, а измерение ЭДС лишь добавляет
  ограниченную поправку при наличии сохранённой калибровочной кривой.
  Нет кривой, нет rail или датчик молчит — мотор продолжает ехать по CV-кривой.
- API: `motor_init`, `motor_set_speed`, `motor_emergency_stop`, `motor_get_status`,
  `motor_set_rail_voltage_mv`, `motor_bemf_lock/unlock`,
  `motor_bemf_cal_*`, `motor_set/get_bemf_enabled`, `motor_bemf_diag`,
  `motor_bemf_adc_dump_checked`, `motor_bemf_coast_read`.
- Зависимости: `esp_driver_ledc esp_hal_ledc esp_driver_gpio esp_adc esp_timer pinmap settings`.
- Задачи: **`motor`** (стек 3072, prio 7, период 10 мс), **`bemf_cal`**
  (стек 4096, prio 6) — создаётся по запросу калибровки.
- Практическая диагностика и команды — в [BEMF_DIAGNOSTICS.md](BEMF_DIAGNOSTICS.md);
  host-тесты не подтверждают устойчивость на конкретном моторе. Output mux защищает bounded LL-записи каналов 0/1;
  emergency/inhibit не ждут control/ADC mutex. Отказ BEMF не является inhibit и не переводит мост в coast.

### track (`components/track`)
- Файлы: `src/track.c`, `include/track.h`.
- Роль: непрерывно читает `PIN_RAIL_SENSE` (ADC1), кормит `motor_set_rail_voltage_mv()`
  и, в DC-режиме с управлением «Рельсы», задаёт скорость/направление по
  напряжению и полярности рельсов.
- Зависимости: `esp_driver_gpio esp_timer settings motor web dcc`.
- Задачи: **`track_adc`**, стек 3072, prio 7, период 50 мс.

### audio (`components/audio`)
- Файлы: `src/audio.c`, `include/audio.h`.
- Роль: 20-голосый микшер. Один I2S-канал на фиксированной частоте 22050 Гц
  моно; голоса читают WAV (моно/стерео, любой sample rate), линейно
  ресемплируются, суммируются с громкостями и ограничиваются. Открытие/закрытие
  файлов — только в задаче микшера через очередь запросов под мьютексом.
- API: `audio_init`, `audio_voice_play/stop`, `audio_stop_all`,
  `audio_set/get_volume`, `audio_is_playing`, `audio_inspect_wav`,
  `audio_voice_alloc/play/release_owned`, `audio_voice_get_state/completion`,
  `audio_voice_set_rate_owned` (permille 500..3000). Голос 19 зарезервирован под
  звуковой движок, голос 18 — под SELFTEST/HIL; эффектам доступны голоса 0..17.
- Анти-щёлчок: линейный фейд 2 блока на старте/стопе (`s_fade_blocks`).
- Зависимости: `esp_driver_gpio esp_driver_i2s pinmap storage`.
- Задачи: **`audio_mix`**, стек 4096, prio 7, ядро 1 (блок 256 сэмплов ≈ 11.6 мс).

### sound (`components/sound`)
- Файлы: `src/sound.c`, `src/sound_graph.c`, `src/sound_graph_runner.c`,
  `src/sound_graph_store.c`; заголовки `sound.h`, `sound_graph.h`,
  `sound_graph_store.h`.
- Роль: графовый звуковой движок «ADDITIPUS AURA-X». JSON-схема v1
  (`states/transitions/effects/variables/assets/engine`) хранится ревизиями,
  парсится и валидируется `sound_graph.c`, исполняется поканальным раннером
  `sound_graph_runner.c`; выбор активного проекта — файл `selection` на внешней
  NOR. Двигатель, Fx-триггеры, скорость/направление и переменные — входы раннера;
  выходы/AUX остаются в `func_binding_t` и `/api/aux/cfg`. Прямая связь
  `Логика → Выход/Логический выход` переносит компактное условие в привязку
  (`FUNC_FLAG_COND`, до двух сравнений), значения переменных читает
  `func_eval_ex()` через `sound_variable_get()`.
- API: `sound_init`, `sound_stop_all`, `sound_request_stop`, `sound_set_inhibited`,
  `sound_set_speed`, `sound_function`, `sound_engine_power`,
  `sound_set_volumes`, `sound_graph_active/fail_closed/prepare/commit/install/
  deactivate/status_get`, `sound_graph_prime_functions`.
- Зависимости: `settings storage audio motor`.
- Задачи: **`sound`**, стек 4096, prio 6, ядро 1, период 20 мс (опрос
  `motor_get_applied_speed` → раннер → `audio_*`).
- Шкала `0..126` переводится в `0..255` с округлением
  (`sound_speed_from_dcc128`), поэтому 28-ступенчатый DCC попадает в те же
  процентные диапазоны, что и симулятор редактора.
- Подробности и модель данных — `docs/sound_scheme.md`, редактор —
  `docs/sound_blocks_editor.md`, CV — `docs/cv_sound.md`.

### auxio (`components/auxio`)
- Файлы: `src/auxio.c`, `include/auxio.h`.
- Роль: 9 выходов (F0F, F0R, AUX1..AUX7) на LEDC/MCPWM, 8-битная гамма-таблица,
  эффекты: steady, incandescent, Mars, ditch, beacon, strobe, firebox.
- API: `auxio_init`, `auxio_set_enabled`, `auxio_set_effect`,
  `auxio_config`, `auxio_get_enabled`.
- Зависимости: `esp_driver_ledc esp_driver_mcpwm pinmap`.
- Задачи: **`aux_fx`**, стек 3072, prio 6, период 20 мс.

### web (`components/web`)
- Файлы: `src/web.c` (HTTP-сервер, таблица маршрутов, admission),
  `src/web_wifi.c` (Wi-Fi/DNS/captive portal), `src/web_control.c` (источник
  управления, dead-man, maintenance), `src/web_func.c` + `web_func_api.c`
  (F→AUX/логика/привязки), `web_motor_api.c`, `web_bemf_api.c`,
  `web_settings_api.c`, `web_graph_api.c`, `web_audio_api.c`,
  `web_audio_lib.c`, `web_pack.c` + `web_pack_recovery.c`, `web_ota.c`,
  `web_upload.c`, `web_transfer.c`, `web_log.c`, `web_util.c`,
  `web_config.c`, `web_http.c`, `web_stream.c`, `audio_pack.c`;
  заголовки `include/web.h`, `web_util.h`, `audio_pack.h`, `web_internal.h`,
  `include/web_html.h` (генерируется).
- Роль: Wi-Fi в режиме точки доступа или клиента (скан сетей, TX power
  5..20 dBm, авто-выключение, резервная AP), два HTTP-сервера (80 —
  страница+API, 81 — прогресс загрузки), DNS-хайджек captive portal, 68 записей
  маршрутов REST API, журнал событий (`/api/log`), OTA, аплоад/удаление звуков
  и пакеты `.asp`, применение функций/AUX/звуков, громкости. Лимит
  `WEB_MAX_URI_HANDLERS = 96`.
- Зависимости: `esp_http_server esp_wifi esp_netif esp_event esp_timer app_update
  nvs_flash audio auxio motor settings storage dcc sound`.
- Задачи (создаются в `web_wifi.c`/`web_transfer.c`/`httpd`):
  - **`dns_hijack`** (стек 4096, prio 9) — `web_wifi.c`,
  - **`wifi_off`** (стек 3072, prio 4) — `web_wifi.c`, при `auto_off_min ≠ 0`,
  - **`web_tx_sup`** (стек 3072, prio 4) — `web_transfer.c`, супервизор transfer,
  - **`web_transfer`** (стек 16384, prio 6) — `web_transfer.c`, async upload/OTA,
  - HTTP-задачи создаёт `esp_http_server`: основной сервер (стек 16384) и
    progress-сервер (стек 4096).

### selftest (`components/selftest`)
- Файлы: `src/selftest.c`, `include/selftest.h`.
- Роль: встроенный самотест, запускаемый командой `SELFTEST` по UART/USB
  (обрабатывается консолью `provision`). Проверки **неразрушающие**: heap,
  pinmap, CV-хранилище (границы `settings_cv_read`), NVS (scratch-ключ),
  LittleFS (scratch-файл), ADC-путь, громкость аудио, состояние AUX, DCC-API.
  Мотор, звук и персистентные настройки не затрагиваются.
- API: `selftest_run()` (заполняет `selftest_report_t`), `selftest_state_name()`
  и act-команды `selftest_act_aux()/act_sound()/act_motor()/act_function()` плюс
  прогоны `selftest_act_fn_sweep()` (все F0..F28) и `selftest_act_aux_sweep()`
  (все 9 AUX). Активация ограничена по времени, по завершении возвращается
  прежнее состояние AUX / останавливаются звук и мотор.
- `selftest_act_function()` вызывает тот же `web_apply_function()`, что и кнопки
  F в веб-UI и DCC, поэтому прогон F проверяет реальную цепочку маппинга.
- Консольные команды: `SELFTEST` (read-only отчёт) и `HIL-AUX <ch> <ms>`,
  `HIL-SOUND <slot> <ms>`, `HIL-MOTOR <spd> <ms>`, `HIL-FN <fn> <0|1>`,
  `HIL-FN-SWEEP <ms>`, `HIL-AUX-SWEEP <ms>`, `HIL-ENGINE <0|1>`,
  `HIL-SCHEME-SPEED <spd> <fwd>` (ответы `HIL-*-OK` / `HIL-*-ERR`).
  Последние две управляют звуковым движком (`sound_engine_power`,
  `sound_set_speed`).
- Зависимости: `pinmap settings storage motor audio auxio dcc web nvs_flash esp_system`.
- Задачи: нет (выполняется в задаче `prov_listen`).
- Формат вывода и host-runner: `test/hil/run_hil.ps1` (см. §16).

### provision (`components/provision`)
- Файлы: `src/provision.c`, `include/provision.h`.
- Роль: (1) приём `PROV` по UART0/USB-JTAG в первые ~8 с после старта → стирание
  внешней NOR, приём WAV по протоколу `PUT <slot> <size> <label>` + ACK, перезагрузка;
  (2) UART-консоль BEMF: `BEMF?`, `BEMF-HDR`, `BEMF=…`, `BEMF-RAW`, `BEMF-ADC`,
   `BEMF-COAST`, `BEMF-TEST`, `BEMF-CAL`, `BEMF-CLR`, `BEMF-CVSET`.
- Роль (3): HIL-консоль `HIL-*` (в т.ч. `HIL-ENGINE`, `HIL-SCHEME-SPEED`).
- Зависимости: `esp_driver_uart esp_driver_usb_serial_jtag esp_timer esp_system app_update nvs_flash settings storage motor selftest sound web`.
- Задачи: **`prov_listen`**, стек 24576, prio 4.

### app_main (`main/app_main.c`)
- Порядок старта: `board_boot_safe` (motor coast + AUX/AMP/ACK low) →
  `pinmap_validate` → `storage_init/mount`
  (не фатально: без внешней NOR звук отключён) → `settings_init` → `provision_try` →
  `motor_init` (inhibited) → `audio_init` → `sound_init` → `dcc_init`
  (control disabled) → recovery метаданных → `web_init` (AUX/map readiness) →
  `track_init` → persistence worker → safety/WDT/heartbeat handshake →
  регистрация callbacks и reload DCC → actuation admission → listener.
  Отказ обязательного этапа запрещает движение и подтверждение OTA.
- Колбэки DCC: скорость → `motor_set_speed` + `web_motion_changed`; функции →
  `web_apply_function` (в режиме схемы — `sound_function`); CV write/read →
  `settings_cv_*`; reset/e-stop → немедленный coast. Hard Reset меняет только
  CV19/29/31/32. Service/long Ops writes подтверждаются по правилам NMRA.
  В режиме «Веб» колбэки скорости/функций игнорируются.
- Задача **`safety`**, стек 3072, prio 6, период 10 мс: heartbeat и CV11.
  CV11 не действует на DC, если он разрешён (CV29, бит 2) или если DCC после
  включения ещё не было; пропажа DCC при запрещённом DC останавливает мотор. Никаких NVS/FS операций. CONTROL, SAFETY,
  DCC_TIMEOUT и ESTOP имеют независимые inhibit-флаги; stall сохраняет запрет до restart.
- Задача **`settings`**, стек 4096, prio 3, период 100 мс: persistence и
  отложенное гашение функций. Threshold 200 мс не является аппаратной
  гарантией latency: нужны замеры планировщика и cache/flash пауз.

---

## 7. Многозадачность

| Задача | Стек, Б | Приоритет | Ядро | Период/событие | Источник |
|---|---|---|---|---|---|
| `dcc` | 8192 | 10 | 1 | очередь полупериодов | dcc.c |
| `dcc_ack` | 2048 | 5 | — | запрос на ACK (service mode) | dcc.c |
| `web_transfer` | 16384 | 6 | — | async upload/OTA (по запросу) | web_transfer.c |
| `dns_hijack` | 4096 | 9 | — | UDP :53 | web_wifi.c |
| `motor` | 3072 | 7 | — | 10 мс | motor.c |
| `track_adc` | 3072 | 7 | — | 50 мс | track.c |
| `audio_mix` | 4096 | 7 | 1 | блок 256 сэмплов | audio.c |
| `sound` | 4096 | 6 | 1 | 20 мс | sound.c |
| `safety` | 3072 | 6 | — | 10 мс | app_main.c |
| `settings` | 4096 | 3 | — | 100 мс | app_main.c |
| `aux_fx` | 3072 | 6 | — | 20 мс | auxio.c |
| `bemf_cal` | 4096 | 6 | — | по запросу | motor.c |
| `prov_listen` | 24576 | 4 | — | UART | provision.c |
| `web_tx_sup` | 3072 | 4 | — | события | web_transfer.c |
| `wifi_off` | 3072 | 4 | — | 10 с (опц.) | web_wifi.c |
| httpd (80) | 16384 | IDF | — | запросы | esp_http_server |
| httpd (81) | 4096 | IDF | — | запросы | esp_http_server |
| `main` | 16384 | 1 | — | — | IDF |
| Wi-Fi/lwIP/event | — | IDF | 0 | — | IDF |

Приоритеты выбраны так, чтобы DCC-обработчик (жёсткий тайминг) был выше мотора,
а мотор — выше инерционных задач. ISR DCC вешается на CPU1 (level 3), чтобы не
мешать Wi-Fi MAC на CPU0.

---

## 8. Взаимодействие модулей

```mermaid
flowchart TD
    RAIL[Рельсы DCC] -->|GPIO9 ISR level3| DCC[dcc]
    DCC -->|speed cb| MOTOR[motor: ШИМ + BEMF-PID]
    DCC -->|function cb| WEB[web: apply_function]
    DCC -->|cv read/write| SET[settings: NVS/CV]
    TRACK[track: ADC рельсов] -->|rail mV| MOTOR
    TRACK -->|DC-режим: speed| MOTOR
    WEB -->|/api/motor| MOTOR
    WEB -->|/api/function, /api/aux| AUX[auxio]
    WEB -->|звук| AUD[audio: 20 голосов]
    WEB -->|настройки/CV| SET
    MOTOR -->|BEMF ADC| ADC[(ADC1)]
    TRACK -->|rail ADC| ADC
    SET --> NVS[(NVS)]
    STOR[storage: LittleFS] --> NOR[(внешняя NOR 16МБ)]
    WEB --> STOR
    PROV[provision] --> STOR
    PROV -->|BEMF-консоль| MOTOR
    AUD --> I2S[(I2S0)] --> AMP[MAX98357A]
    AUX --> LEDC[(LEDC/MCPWM)]
    MOTOR --> DRV[(DRV8870)]
```

Ключевые точки:

- **Кто управляет мотором.** В режиме «Рельсы» — колбэк DCC (`on_dcc_speed` в
  `app_main.c`) или DC-логика `track`. В режиме «Веб» — `POST /api/motor`
  (`web_motor_api.c` → `motor_set_speed`). Развязка — `web_control_is_rails()`.
- **Функции/AUX/звук.** Единая точка `web_apply_function()` (`web_func.c`), её
  зовут и DCC-колбэк, и веб. Она выставляет AUX по карте/привязкам, исполняет
  логику, а при активном графе передаёт звук в `sound_function()` (иначе — в
  legacy-слоты).
- **Rail mV** пишется задачей `track` и читается мотором как база для целевой
  ЭДС PID.
- **ADC1** общий: доступ сериализуется мьютексом `motor_bemf_lock/unlock`.
- **Настройки** пишутся в NVS через `settings`; частые слайдеры — отложенно.

---

## 9. Настройки и хранилище

### 9.1 Ключи NVS (namespace `decoder`, `settings.c`)

| Ключ | Тип | Смысл |
|---|---|---|
| `wifi_mode` | u8 | 0=выкл, ≠0=Wi-Fi включён; роль задаёт `w_role` |
| `w_role` | u8 | 0=точка доступа, 1=клиент (STA + резервная AP) |
| `ap_ssid` / `ap_pass` / `ap_ip` | str | Точка доступа (по умолчанию `ADDITIPUS AURA-X`, `192.168.100.1`) |
| `auto_off` | u8 | автовыключение AP, мин (0=выкл) |
| `txp` | u8 | мощность передатчика Wi-Fi, 5..20 dBm (по умолчанию 10) |
| `sta_on` | u8 | STA включён (прежний ключ `sta_fb` больше не читается) |
| `sta_ssid` / `sta_pass` | str | параметры внешней сети |
| `mvol` / `evol` / `fvol` | u8 | громкости: общая/двигатель/эффекты, 0..100 % |
| `cv63x` | u8 | точное значение CV63 (0..255), синхронизируется с `mvol` |
| `slot` | u8 | активный звуковой слот |
| `csrc` | u8 | 0=рельсы, 1=веб |
| `rail_off` | u16 | поправка показываемого напряжения рельсов, мВ (0..5000) |
| `dev_name` | str | имя устройства, до 64 байт (32 русские буквы) |
| `cv_record` | blob 523 Б | versioned header + CV 1..512 + CRC32, одна запись |
| `cv` | blob 513 Б | legacy CV, чтение при миграции |
| `cv_crc` | u32 | legacy FNV-1a для `cv`, не CRC32 |
| `tracks` | blob | до 20 треков (`settings_track_t`) |
| `track_cat` | blob | категории слотов (двигатель/эффекты) |
| `func_map` | blob | карта F0..F28 (`settings_func_map_t`), legacy |
| `func_bind` | blob | канонические привязки F→цель (`func_binding_t[64]`) |
| `func_bind_ver` | u8 | маркер версии хранилища привязок (1) |
| `aux_cfg` | blob | уровни/эффекты 9 AUX |
| `bemf_cal` | blob | калибровочная кривая BEMF |
| `bemf_duty` | blob | feed-forward таблица duty по ступеням |
| `bemf_use` | u8 | 1=замкнутый контур BEMF (по умолчанию), 0=только ШИМ |
| `bemf_win` | u16 | settle-окно BEMF, 100..20000 мкс (по умолчанию 1000) |
| `recover` | u8 | незавершённое восстановление метаданных из манифеста |

Полный factory reset — `settings_factory_reset()` (стирает namespace и пишет
дефолты CV). Сброс только CV — запись 8 в CV8.

### 9.2 Заводские CV (после правок)

| CV | Значение | Смысл |
|---|---|---|
| 1 | 3 | короткий адрес |
| 2 | 23 | Vstart (измеренный порог страгивания, duty 92/1023 ≈ 9 %) |
| 3 / 4 | 0 | разгон / торможение (0 = мгновенно) |
| 5 | 255 | Vhigh (~100 % ШИМ на 126) |
| 6 | 128 | Vmid (50 % на 63) |
| 7 | 38 | версия декодера (минор из `version.txt`, при OTA мигрируется) |
| 8 | 0 | производитель; запись 8 = CV factory reset |
| 11 | 20 | таймаут DCC-пакетов (×0.5 с = 10 с, 0=выкл) |
| 30 | 0 | резерв (legacy `Skip StoD1`/`Skip D1toS`; графовый движок не читает) |
| 63 | 51 | алиас общей громкости (51/255 = 20 %), чтение/запись через CV |
| 66 / 95 | 128 | trim ШИМ вперёд / назад (128 = 100 %) |
| 17/18 | 0 | длинный адрес |
| 19 | 0 | consist (бит 7 = реверс) |
| 29 | 0x02 | bit0 direction invert; bit1 14/28; bit2 разрешает analog conversion, не принудительный DC; bit4 speed table |
| 54/55/56 | 128/60/32 | BEMF PID Kp/Ki/Kd |
| 65 | 0 | кикстарт при трогании (0=выкл) |
| 67..94 | линейно 0..255 | 28-точечная таблица скорости |
| 114 | 57 | резерв (legacy chuff/exhaust rate; графовый движок не читает) |
| 115 | 5 | резерв (legacy bell rate; графовый движок не читает) |
| 116 | 30 | резерв (legacy dynamic-brake rate; графовый движок не читает) |

Пространство CV: `SETTINGS_CV_COUNT = 512`, то есть CV1..CV512. Все они
читаются/пишутся как байты, но поведение реализовано только для перечисленных
выше (плюс CV15/16, CV17/18, CV19, CV21..24, CV29, CV54..56, CV63, CV65, CV66/95
и CV67..94). Веб-поле номера CV ограничено 512. Полный справочник CV с
значениями по умолчанию и разбором CV29 — в [docs/cv_list.md](docs/cv_list.md).

Реализованные стандартные CV вне основной таблицы:

- **CV15/CV16** — decoder lock: если значения не равны, запись всех CV кроме
  15/16 возвращает ошибку; запись CV16 = CV15 разблокирует декодер.
- **CV21/CV22** — разрешение F1..F12 при управлении по адресу состава (CV19).
- **CV23/CV24** — добавка к CV3/CV4 (разгон/торможение) в составе.
- **CV66/CV95** — подстройка ШИМ вперёд/назад, 128 = 100 %.
- **CV12..14, CV28, CV31/CV32, CV105/CV106** — хранятся, но не влияют на
  поведение (RailCom и индексированные CV257+ не реализованы).
- **CV33..CV46** — стандартный NMRA-маппинг функций не используется: в этом
  декодере F→AUX/логика задаётся через веб-редактор, а не CV.

Каждый `settings_cv_read()` — это чтение из RAM-массива `s_cv` (не NVS), поэтому
горячие пути (мотор каждые 10 мс) дешёвы. Запись CV не пишет flash до
`settings_cv_commit()`.

---

## 10. Веб-интерфейс и REST API

- Страница — единый `web_ui.html`, отдаётся на `GET /` (сгенерирована в
  `web_html.h`). Пользовательское руководство со скриншотами —
  [docs/web_interface.md](docs/web_interface.md).
- Wi-Fi: SSID/пароль/адрес точки доступа настраиваются, канал выбирается сканом;
  режим клиента (STA) подключается к внешней сети; без адреса в ней 30 с
  (или если сеть не задана) всегда включается AP; captive portal — DNS-хайджек (все имена → адрес AP)
  и 404→302.
- Опрос статуса страницей — раз в 3 с; журнал событий — `GET /api/log`.
- Звук: два пункта меню (`Миксы`, `Звуковые схемы`) открывают один редактор
  `sound-editor/blocks.html?mode=mix|scheme`; в каждом режиме видны только блоки
  своего раздела. В Mixes — входы/выходы/логика и блоки `Звук` со ссылкой на
  схему; в Sound schemes — `Старт/Простой/Цикл/Конец/Пауза` и общие
  `Логика/Переменная/Задержка`. Двигатель всегда активен и отдаёт только выходы
  ступеней; `Старт` имеет вход, поэтому схема может начинаться с `Паузы`.
  F-клавиши есть только у `Вход (Fx)`; матрица привязок и CV63 (общая
  громкость); CV30/114/115/116 — legacy-резерв без влияния на движок.
  Живой статус графа — `GET /api/sound/graph/state`. При сохранении хранятся
  последние `SG_STORE_KEEP_REVISIONS` ревизий проекта; выбранная ревизия не
  удаляется. Проверка ссылок на WAV смотрит latest и выбранную ревизию, а не всю
  историю, поэтому старые ревизии больше не блокируют замену ассетов.
  `save` с `draft=1` (кнопка «Сохранить» при ошибках проверки) пишет
  структурно корректную, но семантически невалидную ревизию как черновик:
  она читается и редактируется, но не выбирается и не применяется — boot и
  `apply` всегда перепроверяют `sg_validate`.

Маршруты (`start_http_server`, `web.c`; всего 68 записей, лимит `WEB_MAX_URI_HANDLERS = 96`):

| Метод | URI | Назначение |
|---|---|---|
| GET | `/` | веб-страница |
| GET | `/sound-editor`, `/sound-editor/*` | офлайн-конструктор блоков (gzip-ассеты) |
| GET/POST | `/api/control/source` | источник управления (рельсы/веб) |
| GET/POST | `/api/mode` | состояние DCC/DC и analog permission (CV29.bit2), не принудительный DC |
| GET | `/api/bemf/cal` | прогресс/параметры калибровки BEMF (+ `use`) |
| GET | `/api/bemf/base` | базовая кривая BEMF |
| GET | `/api/bemf/window` | захват сигнала BEMF после принудительного coast (стоящий мотор) |
| POST | `/api/bemf/calibrate` | старт калибровки (`start=1`, `apply_pid=1`) / `reset=1` — сброс кривой / `cancel=1` — отмена |
| GET/POST | `/api/bemf/use` | включение замкнутого контура BEMF |
| GET/POST | `/api/motor` | скорость/направление мотора |
| POST | `/api/motor/duty` | bench-тест сырого ШИМ на ограниченное время |
| POST | `/api/emergency` | аварийный останов; держится (`MOTOR_INHIBIT_ESTOP`), пока активный регулятор не поставят на 0 |
| GET | `/api/functions` | состояния F0..F28 |
| POST | `/api/function` | включить/выключить функцию |
| POST | `/api/aux/effect` | эффект/PWM AUX-выхода |
| GET | `/api/audio/status` | состояние аудио/громкостей |
| GET | `/api/audio/tracks` | список слотов |
| POST | `/api/audio/play` / `/api/audio/stop` | проиграть слот / стоп |
| POST | `/api/audio/volume` | громкости |
| POST | `/api/audio/upload` | async WAV upload через `web_transfer`, validated staging и canonical rename; `asset=1` — без привязки к legacy-слоту |
| POST | `/api/audio/delete` | удалить слот |
| GET | `/api/audio/library` | список установленных звуков + пофайловая громкость |
| POST | `/api/audio/library/volume` | пофайловая громкость (`name`,`vol`) |
| POST | `/api/audio/library/delete` | удалить неиспользуемый файл библиотеки |
| POST | `/api/audio/pack` | распаковка `.asp`-пакета (до 560 звуков), заменяет всю библиотеку |
| GET | `/api/audio/raw/<name>` | сырой WAV-payload (без RIFF-заголовка) |
| GET | `/api/sound-files` | список `*.wav` для конструктора блоков |
| GET | `/sound-files/<name>` | отдать звук браузеру (ADPCM→PCM16) |
| POST | `/api/track/category` | категория слота (двигатель/эффект) |
| GET/POST | `/api/func-map` | карта функций; `?view=bind\|matrix` — канонические привязки, `POST ?bind=1[&remove=1&idx=N]` — добавить/удалить привязку |
| GET | `/api/sound/graph/state` | статус активного графа (id, revision, armed, fault) |
| GET | `/api/sound/graph/projects` | список сохранённых проектов + ревизии |
| GET | `/api/sound/graph/project` | JSON проекта (`id`, `revision`); содержит `editor.project` |
| POST | `/api/sound/graph/validate` | проверка схемы v1 без применения |
| POST | `/api/sound/graph/save` | сохранить ревизию (`id`, `expectedRevision`; `draft=1` — сохранить с ошибками без применения) |
| POST | `/api/sound/graph/apply` | применить ревизию (`id`, `revision`; мотор должен стоять) |
| POST | `/api/sound/graph/delete` | удалить проект и все ревизии (`id`); выбор сбрасывается в legacy |
| POST | `/api/sound/graph/reference` | активировать встроенный эталонный проект |
| GET | `/api/sound/graph/asset` | метаданные WAV (`file`) для манифеста |
| GET | `/api/sound/graph/capabilities` | лимиты/возможности графа |
| GET/POST | `/api/aux/cfg` | уровни/эффекты AUX |
| GET | `/api/aux/state` | фактическое состояние 9 выходов (readback) |
| GET | `/api/dcc/status` | статус DCC: режим, нота, скорость, возраст пакета, overruns |
| GET | `/api/cv/read` / `/api/cv/all` | чтение CV |
| POST | `/api/cv/write` | запись CV (commit) |
| GET/POST | `/api/wifi` | параметры AP/клиента, TX power |
| GET | `/api/wifi/scan` | сканирование сетей |
| POST | `/api/wifi/tx` | мощность передатчика 5..20 dBm |
| POST | `/api/wifi/sta` | подключение/отключение внешней сети; если декодер уже в сети, ответ уходит до переключения |
| POST | `/api/wifi/reset` | сброс Wi-Fi |
| POST | `/api/reset` | полный заводской сброс |
| GET/POST | `/api/device` | имя/инфо устройства (имя, версия, аптайм) |
| GET | `/api/storage` | свободное место |
| POST | `/api/ota/update` | OTA (firmware или контейнер fw+звуки) |
| GET | `/api/task-inputs` | диагностика входов |
| GET | `/api/log` | журнал событий; `boot` — номер запуска, при его смене нумерация начинается заново |
| GET | `/api/clientlog` | лог клиента |
| GET | `/progress` (порт 81) | прогресс загрузки |

---

## 11. Мотор (алгоритм)

Частота ШИМ 20 кГц, разрешение 10 бит (0..1023). Номинальный период
управления — 10 мс; ожидание ADC-mutex и планирование задач могут его менять.
Ниже 84/1023 (8.2 %, 4.10 мкс при 20 кГц) непрерывный импульс не проходит
входной фильтр DRV8870 (порог включения ~4.05 мкс), поэтому тик выдаёт 10-мс
пачки по 84/1023 с плотностью, равной запрошенной средней скважности
(`lowPacket`). Запас всего 1–2 кода LEDC; значение сознательно зафиксировано
до стендовой проверки. Телеметрия `duty_avg` — эффективное среднее за ~1 с с
учётом окон coast и packet-gating; PID и проверка правдоподобия BEMF
используют отдельное запрошенное значение.

1. **Целевая скорость** задаётся `motor_set_speed()` (0..126).
2. **Разгон/торможение** CV3/CV4 (0 = мгновенно) — `s_ramp_acc`.
3. **Кривая ШИМ** `speed_duty()`; при валидной калибровочной таблице duty она
   используется как feed-forward. Предел CV5 (или CV94) и подстройка CV66/95
   действуют и поверх таблицы: предел сжимает всю шкалу скоростей, цель PID
   сдвигается вместе с duty. CV2 и CV6 после калибровки не действуют;
   таблица CV67..94 действует как задана, калибровка даёт для неё цель PID.
   Без таблицы цель PID (кривая `BEMF_CAL_BASE`) тоже масштабируется по CV5/CV94
   и CV66/95, `curve_target_scale()`.
   - если CV29 бит 4 — таблица CV67..94 (CV67 — ступень 1, CV94 — ступень 28,
     между ними линейная интерполяция), значения используются как заданы;
   - иначе Vstart/Vmid/Vhigh (CV2/CV5/CV6), порядок принудительно
     `Vstart ≤ Vmid ≤ Vhigh`; на ступенях 1..5 duty не ниже 40/1023
     (`MOTOR_CREEP_MIN_DUTY`), чтобы малые скорости реально трогали мотор.
4. **Кикстарт** CV65 — короткий буст (120 мс) при трогании.
5. **BEMF-коррекция** (необязательный слой поверх open-loop):
   - контур включается при `bemf_use=1` (по умолчанию), готовом ADC,
     `rail > 300 мВ`, applied > 1 и валидной кривой (сохранённой, а при её
     отсутствии — встроенной `BEMF_CAL_BASE`). Без валидной кривой окно выбега
     не выполняется и мотор едет чисто open-loop;
   - окно выбега: мост на `s_bemf_settle_us` переводится в Hi-Z, затем ADC1
     читает BEMF1/BEMF2 (3 пары с медианой в runtime, 41 пара в калибровке).
     Окно не форсируется на каждом тике при невалидном BEMF: каденция задаётся
     `sample_div` (по settle-окну), а потеря BEMF считается по 10-мс тикам;
   - аппаратно все три входа (`RAIL_SENSE`, `BEMF1`, `BEMF2`) делятся
     одинаково: 10.2 кОм последовательно + 1.62 кОм на GND (+1 нФ на GND),
     коэффициент 0.1371; поэтому доля `BEMF/rail` не зависит от делителя,
     а реальные напряжения пересчитываются как `pin_mv × 11820/1620`;
   - `bEMF = |V(BEMF1) − V(BEMF2)|`. Валидным считается только сигнал
     `rail/64 ≤ bEMF ≤ 0.90·rail` (и не ниже 8 мВ) при `rail` и обоих входах
     не выше 3000 мВ на пине (выше ~21.9 В реального rail АЦП насыщается —
     коррекция отключается, мотор едет open-loop). Ноль/равные входы — это
     «нет измеримой ЭДС», а не «нулевая скорость»: такая пара не валидна и не
     должна ничего разгонять;
   - валидный сигнал фильтруется IIR (α=0.05 при duty<400, иначе 0.08); контур
     считается захваченным после 3 валидных выборок подряд;
   - цель = `rail·s_cal_frac_table[speed]/1024`. Ошибка подаётся на PI(D)
     (Kp/Ki/Kd из CV54/55/56, новые значения действуют сразу), интервал тика нормируется (0.5…2 от 10 мс),
     интегратор ограничен, поправка ограничена 50 % базового duty в пределах
     32…260 отсчётов; есть зона нечувствительности с гистерезисом и прогрев
     400 тиков на малом ходу. Итог: `duty = duty_base + corr`;
   - потеря валидного сигнала: короткий пропуск удерживает последнюю коррекцию;
     после 20 тиков (200 мс) захват сбрасывается, и мотор **продолжает ехать
     open-loop** на `duty_base`. Потеря BEMF не взводит inhibit, не переводит
     мост в coast и не требует STOP;
   - `bemf_use=0` отключает окно и коррекцию; калибровка и диагностический
     `BEMF-COAST` вызывают окно отдельно.
6. **Калибровка BEMF** (без нагрузки).
   - Сначала измеряется подходящее settle-окно: на 20 % duty перебираются
     200/500/1000/2000/5000/10000/20000 мкс; выбирается кратчайшее окно,
     согласующееся с длинными кандидатами в пределах 5 %; runtime использует
     только 200/500/1000/2000 мкс.
   - Свип сырым ШИМ от 5 % до 95 % шагом 5 % (старт не ниже CV2): на каждом шаге
     2 с привода, затем 3 замера BEMF с интервалом 100 мс через калибровочное
     окно (41 пара, медиана). CV5, CV6 и таблица CV67..94 не учитываются: свип идёт до 95 %,
     точки раскладываются на полную шкалу `cal_reference_duty()`.
   - Первый шаг с валидным сигналом — нижняя опора (скорость 1); верхняя —
     сглаженный максимум (не ниже 85 % rail; потолок датчика 90 % rail).
     Точки сглаживаются и приводятся к монотонным, до 16 точек, скорость 1..126.
     Если сигнала нет, свип всё равно проходит до 95 % и завершается `NO_RISE`
     без сохранения.
   - Сохраняются кривая BEMF и таблица duty; требуется конечная доля ≥51/1024
     и рост ≥32/1024, иначе `NO_RISE`/`CURVE` без перезаписи старой кривой.
     Контрольное окно выбега отклоняет калибровку, если остаточная ЭДС > rail/32.
     Профиль содержит `pwmMin/pwmStart/pwmMax`, рекомендованные Kp/Ki/Kd; они
     пишутся в CV54/55/56 только с `apply_pid`.
**Безопасность:** stop/inhibit отменяют калибровку и не допускают stale PWM.
Сохранение авторизуется после settings lock: отмена до admission сохраняет
старый NVS. Ошибка или потеря BEMF больше не являются отказом движения:
базовый ШИМ всегда остаётся доступным. Чужие safety/timeout gates не снимаются.
Цель всё ещё доля rail, не постоянные RPM. Аппаратная достаточность gap,
ceiling и запаса 4.10 мкс не доказана. Статусы и стендовый порядок — в
[BEMF_DIAGNOSTICS.md](BEMF_DIAGNOSTICS.md).

Диагностика (UART): `BEMF-RAW` (rail, bemf1/2, фильтр, duty, error, integral,
corr, pid_ok, target), `BEMF-ADC`, `BEMF-COAST`, `BEMF-TEST <spd> [rev]`.
Для записи колебаний использовать `BEMF-RAW`: сериализованный `BEMF-COAST`
всё равно создаёт дополнительное окно и меняет исследуемое поведение.

---

## 12. Аудио

- Один I2S-канал, 22050 Гц, моно, 16 бит, DMA 6×512 кадров.
- 20 голосов (`AUDIO_MAX_VOICES`): голоса 0..17 динамические (до 18 FX),
  голос 18 зарезервирован под SELFTEST/HIL, голос 19 под двигатель.
  PCM16 WAV, 1–2 канала, sample rate 1..192000 Гц → линейный ресемплинг →
  сумма с громкостями → клиппинг. Максимальная комбинация требует замера throughput.
- `MIX_BLOCK = 256` сэмплов на блок.
- Слоты 1..20 и optional `slot_b` сохраняются в bindings; FX-голоса выделяются
  динамически, владение защищено generation handles. Фиксированных F→voice
  индексов и half-array offsets нет; stale stop не останавливает нового владельца.
- Громкость голоса = общая × (двигатель/эффекты) по категории слота.
- Скорость воспроизведения на голос — `audio_voice_set_rate_owned()` (permille,
  500..3000), сглаживается с ресемплером; на старте/стопе — анти-щёлчок фейд.
- Файлы: `/userdata/audio/*.wav`; поддержка PCM16 проверяет `audio_inspect_wav()`.

---

## 13. AUX и свет

- 9 каналов; 6 первых — LEDC (8 бит), 3 последних — MCPWM.
- Гамма-таблица ~2.2 для плавных переходов.
- Эффекты: steady, incandescent (нагрев/остывание), Mars, ditch (пара в
  противофазе), beacon (вспышка + затухание), strobe (двойная вспышка),
  firebox (случайное мерцание 40..100 %).
- Уровни (`aux_cfg`) и эффекты задаются из веба (`/api/aux/cfg`,
  `/api/aux/effect`) и применяются задачей `aux_fx` (20 мс).

---

## 14. DCC

- Вход GPIO9, прерывание по любому фронту, level-3 ISR на CPU1.
- Полупериоды классифицируются по длительности: «1» < 82 мкс, «0» до 10000 мкс,
  глитч < 35 мкс игнорируется.
- Очередь 256 полупериодов → задача `dcc`.
- Собираются пакеты MSB-first, проверяется checksum, поддерживаются:
  14/28/128 шагов, длинный/короткий адрес, consist CV19 (с реверсом),
  F0..F28 (групповые инструкции), Service Mode Direct/Bit + ACK, Ops Mode,
  broadcast reset/estop, таймаут CV11.
- Service Mode включается явно reset-пакетом с удлинённой преамбулой (≥20) и
  сбрасывается при валидном main-track пакете; до входа первые байты 112..126
  трактуются как короткие адреса, а не как сервисные инструкции.
- 28 шагов раскладываются линейно `1/28..28/28`
  (`dcc_speed_from_28step`), 14 шагов — `1/14..14/14`; это совпадает с
  процентными диапазонами звуковой схемы. `/api/dcc/status` и строка DCC в
  веб-панели показывают режим, ноту, скорость, направление, возраст пакета,
  applied speed мотора и speed/engine звукового раннера.
- Развязка режимов: в «Рельсы» колбэки управляют мотором/функциями; в «Веб» —
  нет. CV-программирование работает в обоих режимах.

---

## 15. Провижининг, OTA, звуки

- **Провижининг по UART** (`provision.c`): после старта ~8 с слушается UART0;
  команда `PROV` → in-place провижининг → стирание внешней NOR, приём WAV
  по протоколу `PUT <slot> <size> <label>` + ACK, запись списка треков, reboot.
  Для полной библиотеки есть пакетный путь `PACK <size>`: хост отдаёт `.asp`
  кадрами `PACK-DATA` по 32 КБ с ACK на кадр (без PUT на каждый звук),
  прошивка разбирает индекс и пишет WAV в `/userdata/audio` (до 560 звуков).
  Wi-Fi не используется.
  Поскольку вход в провижининг стирает внешнюю NOR, перед стиранием прошивка
  запрашивает подтверждение (`PROV-CONFIRM?` → хост отвечает `PROV-CONFIRM`),
   иначе отвечает `PROV-ABORT` и ничего не стирает.
  После подтверждения закрывается admission, ожидаются bounded quiescence
  и file leases. Timeout отменяет форматирование. Firmware boot выбирается
  только после `DONE`, WAV validation и успешной записи metadata.
  Скрипты: `provision_sounds.ps1` (PUT до 20 слотов, больше — PACK),
  `provision_pack.ps1` (PACK, полный `.asp`), обёртка
  `flash_firmware_and_sounds.bat`; общая сборка пакета —
  `tools/sound_pack_lib.ps1`.
- **Полное стирание чипов**: команда `WIPECHIP` (перед проверкой `WIPE`, у них
  общий префикс) вызывает `storage_erase_chip()` и стирает **все** блоки
  физической внешней NOR по 64 КиБ с `ERASE-PROGRESS` и кормлением task
  watchdog, затем LittleFS остаётся unmounted. Хост после `WIPECHIP-OK`
  стирает внутреннюю flash (`flash_esptool.ps1 -EraseOnly` /
  `flash_standalone.ps1 -EraseOnly`) и ничего не прошивает: на плате не
  остаётся ни загрузчика, ни NVS, ни приложения. Скрипт панели —
  `web_flasher\wipe_chips.ps1`.
- **OTA**: `POST /api/ota/update`. Поддерживается составной контейнер
  (`AURAOTA2`: заголовок + прошивка + список файлов) — прошивка и звуки одним
  файлом (`build_ota_with_sounds.ps1`). Размер одного аплоада ≤ 8 МБ.
- **Звуковой пакет** `POST /api/audio/pack`: контейнер `.asp` (до 560 звуков,
  по умолчанию IMA ADPCM ~4× меньше, `--pcm` для PCM16; собирается на ПК
  `tools/pack_sounds.py`; формат — `docs/sound_pack.md`). Прошивка стримит тело
  запроса через `web_transfer`, проверяет индекс до удаления, затем удаляет всю
  старую библиотеку и распаковывает новые `audio/<name>.wav` с пофайловыми
  громкостями в `audio/volumes.txt`. ADPCM декодируется в `audio.c`
  (`components/audio/src/ima_adpcm.c`) блочно в кэш на голос. Страница «Загрузка
  звуков» показывает компактный список (имя, ▶, громкость) через
  `GET /api/audio/library`; пофайловый WAV-аплоад, удаление файла и переключатель
  категории убраны из UI.
- **Воспроизведение на компьютере** (по умолчанию): страница «Загрузка звуков» и
  конструктор блоков играют звук в браузере ПК через `GET /sound-files/<name>`
  (для ADPCM прошивка декодирует в PCM16 на лету). У страницы звуков ключ
  `aura_sound_play`; редактор использует отдельный
  `aura_blocks_play_target` (по умолчанию ПК), чтобы выбор «На декодере» в
  библиотеке не уводил тест блока с ПК.
- **IMA ADPCM** также принимается валидатором и инспектором WAV (`audio.c`), так
  что графовые ассеты и `sound.c` работают с сжатыми файлами без изменений.
- **Восстановление метаданных** (`recover_tracks_from_storage`, `app_main.c`):
  если NVS пуст, сначала читается **манифест** `/userdata/audio/tracks.txt`
  (имена, категории, карта F↔AUX); если его нет — список пересобирается из имён
  файлов (`slotN.wav` → «Слот N»).
- Манифест пишется автоматически из `settings_tracks/cats/func_map_save`
  (`components/settings/src/track_manifest.c`) — при провижининге, веб-загрузке,
  OTA+звуки и смене категорий/карты.

> Таблицу разделов по OTA обновить нельзя — она прошивается только по USB
> (`idf_build.ps1 -Flash`); см. §18.

Контракт OTA/платформы: docs/OTA_COMPATIBILITY.md (layout v1, USB-required policy).

---

## 16. Диагностика

| Инструмент | Что даёт |
|---|---|
| Серийный лог 115200 | boot, backend хранилища, DCC-скорость, Wi-Fi события, BROWNOUT |
| `BEMF-RAW` | живое состояние BEMF-PID (duty/error/integral/corr/target/pid_ok) |
| `BEMF-ADC` / `BEMF-COAST` | сырые ADC / мВ на BEMF-делителях; `COAST` вмешивается в PWM |
| `BEMF-TEST <spd> [rev]` | прямой прогон мотора |
| `BEMF?` / `BEMF-HDR` / `BEMF=` | чтение/генерация/запись кривой BEMF |
| `SELFTEST` (UART/USB) | самотест подсистем: heap/pinmap/CV/NVS/LittleFS/ADC/audio/AUX/DCC; вывод `TEST <name> PASS|FAIL|SKIP` и `SELFTEST-END` |
| `HIL-AUX/HIL-SOUND/HIL-MOTOR` (UART/USB) | активирующие команды: вкл. AUX/проигрыш слота/прогон мотора на `ms`, затем возврат состояния или стоп |
| `HIL-FN/HIL-FN-SWEEP/HIL-AUX-SWEEP` (UART/USB) | нажатие функции F0..F28 (`web_apply_function`) и прогон 9 световых выходов (F0F/F0R + AUX1..7) |
| `HIL-ENGINE <0\|1>` / `HIL-SCHEME-SPEED <spd> <fwd>` (UART/USB) | вкл/выкл двигательный цикл схемы и подача скорости в звуковой движок |
| `test/hil/run_hil.ps1` | HIL по USB: `SELFTEST`+`BEMF?`; с `-Actuate` — AUX/звук, `-Sweep` — все F и все AUX, `-MotorSpeed N` — мотор; код выхода 0/1 |
| `test/hil/run_hil_web.ps1` | HIL по сети (SoftAP или `-BaseUrl`): проверяет REST-эндпоинты (F0..F28, AUX effect+cfg, звук, громкость, CV, func-map, остановка мотора `speed=0`, mode, control source, device, BEMF, log); настройки возвращает |
| `/api/log` + веб-журнал | события управления, ошибки, статусы |
| `/api/storage` | свободное место |
| core dump в разделе `coredump` | разбор падений |
| `esp_reset_reason()` в логе | причина рестарта (в т.ч. BROWNOUT) |

---

## 17. Использование ресурсов

### 17.1 Текущие размеры (0.39, `release/manifest.json`)

| Параметр | Значение |
|---|---|
| `bootloader.bin` | 21 200 Б |
| `partitions.bin` | 3 072 Б |
| `ota_data_initial.bin` | 8 192 Б |
| `firmware.bin` (`soft_decoder_v3.bin`, application) | 1 500 288 Б (`0x16E480`) |
| OTA-слот приложения | 1 966 080 Б (`0x1E0000`) |
| Свободно в слоте | 465 792 Б (23,7 %) |

Источник размеров — `release/manifest.json` (schema 1, version 0.39); таблица
не дублирует ручные значения. Детальная разбивка по компонентам, секциям и
стекам — в `build/soft_decoder_v3.map` после сборки и `idf.py size-components`.

Артефакты `release/` v0.39 проверены `release_artifacts.py verify`; размеры в
таблице соответствуют текущему `manifest.json`. Исправления версии — в
`docs/found_errors.md`.

### 17.2 Куда смотреть при росте ресурсов

- Flash: уменьшать веб-страницу; не тащить лишние компоненты IDF; проверять
  `idf.py size` и парсить `.map`.
- RAM: уменьшать `MIX_BLOCK`/число голосов, размеры JSON/буферов web, число
  HTTP-сокетов; не увеличивать стеки без нужды.
- CPU: 160 МГц; горячие периодические задачи — мотор (10 мс), aux (20 мс),
  audio (~11.6 мс блок). Тяжёлые вещи (flash-запись, сборка JSON) — вне
  тайминговых путей.

---

## 18. Точки расширения и ограничения

**Легко добавить:**

- Новая команда/маршрут REST — запись в таблице `routes[]` в `web.c`
  (68 записей, лимит `WEB_MAX_URI_HANDLERS = 96`; при новых следите за лимитом
  и `_Static_assert`).
- Новый эффект света — `auxio_effect_t` + `ch_duty()`/`ch_step()`.
- Новый CV — прочитать в нужном месте через `settings_cv_read()` (массив
  `s_cv` уже 512 записей).
- Новый звук — слоты 1..20; больше — поднять `SETTINGS_MAX_TRACKS` и
  `AUDIO_MAX_VOICES` (учтите RAM).
- Новое поле настройки — ключ NVS в `settings_load/store_locked`.

**Ограничения/риски:**

- Текущая опубликованная сборка v0.39 — 1 500 288 Б (76,3 % OTA-слота
  `0x1e0000`, свободно 465 792 Б / 23,7 %, см. §17.1). Рост кода и рабочих
  буферов требует повторного size/heap контроля; release-артефакты нужно
  пересобирать после изменений.
- **PSRAM включена** (2 МБ heap); крупные буферы могут уходить в неё, но не все
  (DMA-совместимость, `SPIRAM_MALLOC_ALWAYSINTERNAL`).
- Внешняя NOR не форматируется автоматически — при повреждении FS нужен
  провижининг/явный `storage_format()`; без неё звук отключён (fallback нет).
- **Смена таблицы разделов** (размеры/смещения `nvs`/`ota`/`coredump`) выполняется
  только по USB — OTA её не обновляет. Обычная прошивка по USB (`idf_build.ps1
  -Flash`) таблицу перезапишет; полная очистка (`-Erase`) нужна лишь раз при
  переходе со старой разметки.
- Wi-Fi — точка доступа или клиент (STA, при потере сети сама включается AP); один
  клиент AP, power management выключен, TX power 5..20 dBm.
- DCC ISR level-3 на CPU1 — при переносе задач с ядра 1 возможны конфликты по
  приоритету/латентности.
- Изменение веб-страницы только через `web_ui.html` (иначе перезапишется).
- Графовый движок: до 192 `states` (не более 144 звучащих и 96 тихих),
  250 `transitions`, 32 `effects` (одновременно звучат не более 18: голоса
  0..17; голос 18 — SELFTEST/HIL, 19 — двигатель), 128 `assets`; JSON-проект
  (до 128 КиБ) разбирается в heap, а не на стеке задач (главный стек — 16 КБ).
  При нехватке DRAM крупные буферы можно вынести в PSRAM. Loop-треки пока
  играются с перезапуском (бесшовность — задача предзагрузки P2).
- `sdkconfig` генерируется; править надо `sdkconfig.defaults`.

Актуальные ограничения и открытые дефекты: [docs/known_issues.md](docs/known_issues.md).

---

## 19. Быстрый чек-лист доработчика

1. Правки кода — в `components/<модуль>/`, публичный API — в `include/`.
2. Новые зависимости модуля — в его `CMakeLists.txt` (`REQUIRES`).
3. Веб — в `web_ui.html`, затем обычная сборка (заголовок сгенерируется).
4. Редактор блоков — в `sound_editor/public/blocks.html`; пересоберите
   `npm run build` в `sound_editor/` и закоммитьте `dist/` (иначе сборка
   отклонит устаревшие ассеты). Сам `dist/` вручную не редактируется.
5. Настройки/CV — через `settings_*`, не писать в NVS напрямую.
6. Прогнать `test\run_tests.ps1` (включая JS) и `idf_build.ps1`.
7. Проверить `idf.py size` (RAM/Flash) перед коммитом.
8. На железе — серийный лог 115200 и, для мотора, `BEMF-RAW`.
9. Версия проекта — в `firmware/version.txt` (единственный источник); инкремент — `bump_version.bat`.
10. Коммит — `CHANGELOG.md` пополняется автоматически (хук `.githooks/post-commit`).
    После клона включить хуки один раз: `setup_git_hooks.bat` (или
    `git config core.hooksPath .githooks`).
