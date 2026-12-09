# ESP32-S3 Voice Assistant с 4-канальным TDM микрофоном (ES7210)

Кастомная плата голосового ассистента на базе ESP32-S3 с Ethernet (W5500), 4 микрофонами через ES7210 (TDM), спикером через ES8311, LED-кольцом WS2812 и реле.

> **09.12.2026**: тег `preroll-7` (драйверы пре-ролла/АРУ) влит в `master` — раньше master держал драйвер ДО порта пре-ролла. Единый источник компонентов для ec4 и gg-voice — форк [esphome-cx-audio-2026.10.2](https://github.com/arturgadelshin/esphome-cx-audio-2026.10.2) (тег `preroll-2`): основной yaml тянет оттуда `es7210_tdm`, `i2s_tdm_audio` и `speaker_tap`; `components/` этого репо — то же состояние байт-в-байт.

> **09.12.2026 (стенд ec4)**: `ec4-test-board.yaml` (классический ESP32 + CX20921) и `partitions.csv` теперь в репо. Его компоненты `cx_audio`/`cx_i2s`/`speaker_tap`/`micro_wake_word` тянутся из того же форка по тегу **`preroll-4`**: `preroll-2` + yield в цикле инференса `micro_wake_word` (на классическом ESP32 инференс душит idle-задачу, task watchdog роняет плату) + предсобранные объектники Synaptics SDK для `cx_audio` (в `preroll-1`–`preroll-3` их не было из-за `.gitignore` стока, сборка ec4 из git падала на configure). Для сборки нужен локальный `secrets.yaml` (ключи: `wifi_ssid`, `wifi_password`, `ap_password`, `fp_collector_host`; адрес OTA — `use_address` в yaml).

## Аппаратная часть

### Компоненты
| Компонент | Чип | Назначение |
|-----------|-----|------------|
| MCU | ESP32-S3 N16R8 (16MB Flash, 8MB PSRAM) | Основной контроллер |
| ADC | ES7210 (4-канальный) | 4 микрофона через TDM |
| DAC | ES8311 | Спикер/динамик |
| Ethernet | W5500 | Сетевое подключение (нет WiFi) |
| LED | WS2812 (24 светодиода) | Кольцевая индикация |
| Реле | GPIO15 | Управление нагрузкой |

### Распиновка

```
I2C шина:        SDA=GPIO8,  SCL=GPIO18

ES7210 (микрофоны, TDM):
  I2S LRCLK = GPIO45
  I2S BCLK  = GPIO17
  I2S MCLK  = GPIO2
  I2S DIN   = GPIO16 (SDOUT1)

ES8311 (спикер):
  I2S LRCLK = GPIO41
  I2S BCLK  = GPIO40
  I2S MCLK  = GPIO42
  I2S DOUT  = GPIO39

W5500 (Ethernet):
  SPI CLK = GPIO13
  SPI MOSI = GPIO11
  SPI MISO = GPIO12
  SPI CS   = GPIO14
  IRQ      = GPIO10
  RST      = GPIO9

LED кольцо = GPIO38 (WS2812)
Реле       = GPIO15
```

## Программная архитектура

### Кастомные ESPHome компоненты

Проект использует два кастомных компонента для ESPHome:

#### 1. `es7210_tdm` — ES7210 с TDM режимом
- Регистр 0x12 = 0x02 включает TDM — все 4 ADC мультиплексируются на SDOUT1
- Инициализация по последовательности от ESP-BSP драйвера Espressif
- НЕ пишет в CLOCK_OFF_REG01 (в отличие от стандартного ESPHome драйвера)
- Gain настраивается напрямую в регистры 0x43-0x46 (без манипуляций с clock register)

#### 2. `i2s_tdm_audio` — I2S TDM аудио для ESP32-S3
- Использует `i2s_channel_init_tdm_mode()` из ESP-IDF
- Конфигурация: 8 слотов × 16 бит = 128 бит/фрейм (лимит ESP32-S3 TDM)
- ES7210 отправляет 32 бит/канал → каждый канал разбивается на два 16-бит слота
- **I2S порт 1** (порт 0 занят спикером через стандартный i2s_audio)

### TDM слот маппинг

С конфигурацией `total_slot=8, slot_bit_width=16, stereo mode, skip_mask=true`:

```
Буфер (8 × 16 бит):
[S0] [S1] [S2] [S3] [S4] [S5] [S6] [S7]

S0 = MIC1 MSB (16 бит)    S1 = MIC1 LSB
S2 = MIC3 MSB (16 бит)    S3 = MIC3 LSB
S4 = MIC2 MSB (16 бит)    S5 = MIC2 LSB
S6 = MIC4 MSB (16 бит)    S7 = MIC4 LSB
```

ES7210 TDM отправляет в WS LOW фазе: MIC1(32bit) + MIC3(32bit), в WS HIGH: MIC2(32bit) + MIC4(32bit).

### Алгоритм выбора микрофона

ESPHome voice_assistant и micro_wake_word строго моно (max_channels=1, захардкожено). Поэтому из 4 каналов выбирается один лучший и маршрутизируется в slot 0:

```
┌─────────────────────────────────────────────────────────┐
│ 1. КАЛИБРОВКА (опционально, calibration: true)          │
│    3 сек при старте мика                                │
│    Накапливает энергию каждого канала в тишине          │
│    cal_gain[m] = avg_energy / energy[m]                 │
│    → выравнивает разную чувствительность капсюлей       │
├─────────────────────────────────────────────────────────┤
│ 2. КАЖДЫЙ КАДР                                         │
│    apply_gain_(буфер, cal_gain) → калиброванные сэмплы  │
│    (только при calibration: true)                       │
├─────────────────────────────────────────────────────────┤
│ 3. КАЖДЫЕ ~1 СЕК (60 кадров)                           │
│    e_norm[m] = energy[m] / baseline[m]                  │
│    baseline — адаптивный (fast decay 0.5, slow grow     │
│    0.005), отслеживает уровень тишины каждого мика      │
│                                                         │
│    best = argmax(e_norm)                                │
│    Если max_norm > 2.0 (речь обнаружена)                │
│       И best != current                                 │
│       И max_norm > current_norm * 1.03                  │
│       И cooldown == 0                                   │
│    → переключиться на best, cooldown = 15 сек           │
├─────────────────────────────────────────────────────────┤
│ 4. REMAP                                               │
│    Данные 4 миков усредняются в slot 0 (моно)           │
│    → voice_assistant и micro_wake_word получают 1 канал │
└─────────────────────────────────────────────────────────┘
```

### YAML параметры микрофона

| Параметр | По умолчанию | Описание |
|----------|-------------|----------|
| `calibration` | `false` | Включить автокалибровку gain при старте и по кнопке |
| `correct_dc_offset` | `false` | DC offset фильтрация |
| `debug` | `false` | Лог нормализованной энергии миков |
| `preroll` | `0ms` | Кольцевой буфер до детекта; взводится `id(<mic>).arm_preroll()` перед `voice_assistant.start`, затем реплеится в стрим (тег `preroll-7`) |
| `run_gain_auto` | `false` | Автоматическая АРУ live-усиления (лечит слепоту silero VAD и пустые транскрипты GigaAM на тихом входе; при `true` параметр `run_gain` игнорируется) |
| `run_gain` | `1.0` | Фиксированное усиление live-потока, если АРУ выключена |

**Ручная калибровка**: кнопка "Calibrate Mics" в Home Assistant запускает перекалибровку (работает только при `calibration: true`).

## Решённые проблемы

### 1. MIC3 и MIC4 не работали
**Причина**: Стандартный ESPHome драйвер ES7210 писал `0x3f` в CLOCK_OFF_REG01 (выключал все часы), затем `configure_mic_gain_()` с маской `0x0b` пропускал bit 2 (ADC3 clock).

**Решение**: Убрать запись в CLOCK_OFF_REG01 полностью (как в ESP-BSP драйвере Espressif) и упростить настройку gain — писать `gain | 0x10` напрямую в регистры 0x43-0x46.

### 2. DMA зависал после остановки спикера
**Причина**: Оба I2S (mic TDM и speaker) использовали I2S порт 0 — одну аппаратную периферию ESP32-S3. Когда спикер останавливался, DMA микрофона "зависал" (читал статичные данные).

**Решение**: Перенести mic TDM на I2S порт 1 (`i2s_tdm_audio.h`: `port_{0}` → `port_{1}`). ESP32-S3 имеет 2 независимых I2S периферии — теперь они не конфликтуют.

### 3. Peak calculation баг
**Причина**: Код использовал `bits_per_sample_` из YAML (32) вместо реальных 16 бит для расчёта stride в буфере.

**Решение**: Захардкодить 16-бит stride и `frame_sz = 2 * 8 = 16` байт.

### 4. MIC2 доминировал (3-5x выше чувствительность)
**Причина**: Разная чувствительность капсюлей/каналов. MIC2 показывал ~900k в тишине, остальные ~280k.

**Решение**: Автокалибровка при старте — `apply_gain_()` умножает сэмплы на `avg_energy / energy[m]`, выравнивая все каналы.

### 5. Noise floor раздувался после voice assistant
**Причина**: Per-mic noise floor (SNR подход) рос во время стриминга и медленно восстанавливался (α=0.002), SNR падал до ~1.0 для всех.

**Решение**: Per-mic baseline нормализация + сравнение лучшего мика с текущим выбранным (не со средним). Baseline адаптируется быстро (α=0.5 на спад).

### 6. Оригинальный ESPHome — только 1 канал
**Открытие**: Стандартный ES7210 в ESPHome НЕ поддерживает TDM. SDOUT1 = MIC1+MIC2 (стерео I2S), SDOUT2 = MIC3+MIC4. По умолчанию I2S mic читает только RIGHT канал = MIC2. voice_assistant и micro_wake_word захардкожены на `max_channels=1`.

**Решение**: Кастомные TDM компоненты — единственный способ получить все 4 канала.

## Сборка и прошивка

### Требования
- Docker-контейнер ESPHome 2026.10+ (каталог репо примонтирован как `/config`)
- `secrets.yaml` рядом с yaml (в git не входит): ключи `ota_pass`, `fp_collector_host`
- Устройство доступно по сети для OTA (порт 3232)

### Команды

```bash
# Валидация конфига (заодно подтянет external_components с GitHub)
docker exec esphome esphome config /config/gg-voice-tdm-speed-stt.yaml

# Сборка
docker exec esphome esphome compile /config/gg-voice-tdm-speed-stt.yaml

# Прошивка по OTA (адрес и пароль — из yaml / secrets.yaml)
docker exec esphome esphome upload /config/gg-voice-tdm-speed-stt.yaml

# Логи устройства
docker exec esphome esphome logs /config/gg-voice-tdm-speed-stt.yaml
```

Первая прошивка «с нуля» — esptool по USB: `factory.bin` лежит в `/build/gg-voice-tdm-speed-stt/build/` контейнера.

## Файловая структура

```
├── gg-voice-tdm-speed-stt.yaml          # Основной конфиг устройства (пре-ролл, АРУ, кольцо)
├── gg-voice-tdm.yaml                    # Базовый конфиг (предыдущая итерация)
├── gg-voice-tdm-test.yaml               # Тестовый конфиг
├── mww_capture.h                        # Сбор wake-сэмплов на коллектор (адрес — из yaml/secrets)
├── components/
│   ├── es7210_tdm/                      # ES7210 TDM (состояние тега preroll-7, влито в master)
│   ├── i2s_tdm_audio/                   # I2S TDM аудио (состояние тега preroll-7)
│   └── speaker_tap/                     # Прозрачный отвод PCM ответа (пульсация кольца)
├── tdm_mic.cpp                          # Исходник TDM микрофона (история разработки)
├── SESSION.md                           # История сессии разработки
├── README.md                            # Этот файл
└── secrets.yaml                         # Локально, в git не входит (ota_pass, fp_collector_url)
```

## Home Assistant интеграция

- Voice Assistant pipeline через Wyoming протокол
- microWakeWord для локального wake word ("милый дом 2")
- STT/TTS через HA Assist
- Noise suppression level: 0 (тишину держат пре-ролл + АРУ)
- Пре-ролл-синк: после подключения к API прошивка дважды (5 с / 65 с) вызывает `assist_satellite.set_preroll_seconds`; VAD на стороне HA пропускает реплей пре-ролла (нужен форк core с этой механикой)
- Media player с announcement и media pipeline
- Кнопка "Calibrate Mics" для ручной перекалибровки микрофонов
- Select "Sensitivity" для настройки чувствительности wake word

## Статус

- [x] ES7210 4-канальный TDM — все 4 микрофона работают
- [x] I2S TDM на порту 1 — нет конфликта со спикером
- [x] ES8311 спикер — работает
- [x] W5500 Ethernet — работает
- [x] Wake word обнаружение — работает
- [x] Voice assistant pipeline (STT → Intent → TTS) — работает
- [x] LED кольцо — работает
- [x] Реле — работает
- [x] Автокалибровка каналов (gain correction) — работает
- [x] Ручная калибровка через кнопку в HA — работает
- [x] VAD-фильтр выбора лучшего микрофона — работает
- [x] Debug logging через YAML параметр — работает
- [x] Пре-ролл микрофона (2 с) + АРУ — wake-слово целиком попадает в STT
- [x] Кольцо-шумометр (комета) + бирюзовая пульсация ответа (speaker_tap)
- [x] VAD-скип пре-ролла на стороне HA + синк preroll_seconds в DB
- [ ] Delay-and-sum beamforming (2-3 дня)
- [ ] AEC (Acoustic Echo Cancellation) — wake word во время музыки
- [ ] Полный beamforming с DOA (Direction of Arrival)

## gg-voice-tdm-speed-stt — актуальная конфигурация устройства

Основной конфиг — `gg-voice-tdm-speed-stt.yaml`; сборка и прошивка — раздел «Сборка и прошивка» выше. Отличия от базового `gg-voice-tdm.yaml`: пре-ролл микрофона + АРУ (`preroll: 2000ms`, `run_gain_auto: true`), кольцо-индикация (шумомер-комета + бирюзовая пульсация ответа), `components/speaker_tap` (отвод PCM ответа), сбор wake-сэмплов на коллектор (`mww_capture.h`; адрес задаётся в yaml — `fp_collector_host` из `secrets.yaml`, порт — подстановка `fp_collector_port`).

Пре-ролл согласован с Home Assistant: после коннекта к API прошивка дважды (5 с и 65 с) вызывает `assist_satellite.set_preroll_seconds`, VAD форка HA пропускает реплей пре-ролла — STT получает всё аудио вместе с wake-словом. Компоненты `es7210_tdm`/`i2s_tdm_audio`/`speaker_tap` подтягиваются из единого репозитория [esphome-cx-audio-2026.10.2](https://github.com/arturgadelshin/esphome-cx-audio-2026.10.2) по тегу `preroll-2` (то же состояние — в `components/` этого репо).
