#include "i2s_tdm_audio_microphone.h"

#ifdef USE_ESP32

#include <driver/i2s_tdm.h>

#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/components/audio/audio.h"

#include <algorithm>
#include <cmath>
#include <esp_heap_caps.h>

namespace esphome {
namespace i2s_tdm_audio {

static const UBaseType_t MAX_LISTENERS = 16;
static const uint32_t READ_DURATION_MS = 16;
static const size_t TASK_STACK_SIZE = 4096;
static const ssize_t TASK_PRIORITY = 23;

static const char *const TAG = "i2s_tdm_audio.microphone";

static const uint32_t NUM_CHANNELS = 8;
static const size_t FRAME_SZ = 2 * NUM_CHANNELS;

static const uint8_t MIC_SLOTS[4] = {0, 4, 2, 6};

// === Пре-ролл ===
// Темп "догона": сколько чанков (по READ_DURATION_MS каждый) отправлять за один
// 16-мс цикл задачи, пока позади живого звука. 8 = ~8х реального времени:
// 2 секунды пре-ролла уходят в HA примерно за 300 мс. I2S при этом читается как
// обычно (реальный темп), поэтому DMA не переполняется, а кольцевой буфер VA
// (512 мс) не успевает затереть начало пре-ролла.
static const size_t PREROLL_MAX_CHUNKS_PER_CYCLE = 8;
// Если после взведения (wake word) микрофон не стартовал за это время —
// реплей отменяется (иначе отложенный старт mww получил бы реплей wake-слова).
static const uint32_t PREROLL_ARM_EXPIRE_MS = 1500;
// Тишина, отправляемая ПЕРЕД реплеем: тракт HA (SPEEX AGC + VAD) рассчитан на
// поток, начинающийся с тишины. Речь сразу в первом чанке (×13 volume) —
// и SPEEX AGC роняет усиление, и VAD не успевает «остыть»: реплей без
// тишины-префикса распознаётся STT, но не проходит VAD. 500 мс шлются темпом
// 8× (~62 мс реального времени) — на задержку почти не влияет.
static const uint32_t PREROLL_SILENCE_PREFIX_MS = 500;

// === Усиление потока во время рана (для HA-контура) ===
// АРУ: целевой RMS усиленного сигнала (из 32768). Сырой поток после усреднения
// 4 микрофонов тихий (RMS 35-90): silero VAD в HA почти не видит речь, а
// GigaAM-rnnt на длинном входе с «шумным хвостом» выдаёт пустой транскрипт.
// RMS ~600 — зона уверенной работы обоих (проверено на слотах: x8 давало
// RMS 280-700 и VAD/STT читали всё), при этом пики даже с gain x20 (~6000)
// далеки от софт-лимита ±24000.
static const float PREROLL_AGC_TARGET_RMS = 600.0f;
// Симметричная зона АРУ на live-потоке (окно 256 мс, по усиленным данным):
// цель 600, рост при RMS < 0.7x цели, спад при RMS > 1.4x цели. В глубокой
// тишине (RMS < 20) коэффициент замораживается, чтобы АРУ не «раздувала» фон.
static const size_t PREROLL_AGC_WINDOW_SAMPLES = 4096;
static const float PREROLL_AGC_MAX_GAIN = 20.0f;
// Мягкий лимит сэмпла: запас до полной шкалы, чтобы SPEEX AGC в HA не
// встретил уже «выжженный» сигнал.
static const int32_t PREROLL_AGC_SAMPLE_LIMIT = 24000;

enum MicrophoneEventGroupBits : uint32_t {
  COMMAND_STOP = (1 << 0),
  TASK_STARTING = (1 << 10),
  TASK_RUNNING = (1 << 11),
  TASK_STOPPED = (1 << 13),
  ALL_BITS = 0x00FFFFFF,
};

void I2STDMAudioMicrophone::setup() {
  this->active_listeners_semaphore_ = xSemaphoreCreateCounting(MAX_LISTENERS, MAX_LISTENERS);
  if (this->active_listeners_semaphore_ == nullptr) {
    ESP_LOGE(TAG, "Creating semaphore failed");
    this->mark_failed();
    return;
  }

  this->event_group_ = xEventGroupCreate();
  if (this->event_group_ == nullptr) {
    ESP_LOGE(TAG, "Creating event group failed");
    this->mark_failed();
    return;
  }

  this->audio_stream_info_ = audio::AudioStreamInfo(16, NUM_CHANNELS, this->sample_rate_);
  ESP_LOGI(TAG, "TDM Microphone setup: 16 bits, %d slots, %d Hz",
           NUM_CHANNELS, this->sample_rate_);

  this->preroll_allocate_();
}

void I2STDMAudioMicrophone::dump_config() {
  ESP_LOGCONFIG(TAG,
                "TDM Microphone (4-channel):\n"
                "  DIN Pin: %d\n"
                "  Bits Per Sample: %d\n"
                "  Channels: %d\n"
                "  Sample Rate: %d\n"
                "  DC offset correction: %s\n"
                "  Pre-roll: %u ms (%s)\n"
                "  Run gain: %.1fx%s",
                static_cast<int8_t>(this->din_pin_), this->bits_per_sample_,
                NUM_CHANNELS, this->sample_rate_, YESNO(this->correct_dc_offset_),
                (unsigned) this->preroll_ms_,
                (this->preroll_buf_ != nullptr) ? "PSRAM ring buffer" : "disabled",
                (double) this->run_gain_, this->run_gain_auto_ ? " (auto)" : "");
}

bool I2STDMAudioMicrophone::start_driver_() {
  if (!this->parent_->try_lock()) {
    return false;
  }
  this->locked_driver_ = true;
  esp_err_t err;

  i2s_chan_config_t chan_cfg = {
      .id = this->parent_->get_port(),
      .role = I2S_ROLE_MASTER,
      .dma_desc_num = 8,
      .dma_frame_num = 256,
      .auto_clear = false,
  };

  err = i2s_new_channel(&chan_cfg, NULL, &this->rx_handle_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Error creating TDM channel: %s", esp_err_to_name(err));
    return false;
  }

  i2s_tdm_clk_config_t tdm_clk_cfg = {
      .sample_rate_hz = this->sample_rate_,
      .clk_src = I2S_CLK_SRC_DEFAULT,
      .mclk_multiple = this->mclk_multiple_,
      .bclk_div = 8,
  };

  i2s_tdm_slot_config_t tdm_slot_cfg = {
      .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
      .slot_bit_width = I2S_SLOT_BIT_WIDTH_16BIT,
      .slot_mode = I2S_SLOT_MODE_STEREO,
      .slot_mask = (i2s_tdm_slot_mask_t)(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3 |
                                          I2S_TDM_SLOT4 | I2S_TDM_SLOT5 | I2S_TDM_SLOT6 | I2S_TDM_SLOT7),
      .ws_width = I2S_TDM_AUTO_WS_WIDTH,
      .ws_pol = false,
      .bit_shift = true,
      .left_align = false,
      .big_endian = false,
      .bit_order_lsb = false,
      .skip_mask = true,
      .total_slot = 8,
  };

  i2s_tdm_gpio_config_t gpio_cfg = this->parent_->get_pin_config();
  gpio_cfg.din = this->din_pin_;

  i2s_tdm_config_t tdm_cfg = {
      .clk_cfg = tdm_clk_cfg,
      .slot_cfg = tdm_slot_cfg,
      .gpio_cfg = gpio_cfg,
  };

  err = i2s_channel_init_tdm_mode(this->rx_handle_, &tdm_cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Error initializing TDM channel: %s", esp_err_to_name(err));
    return false;
  }

  err = i2s_channel_enable(this->rx_handle_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Enabling TDM channel failed: %s", esp_err_to_name(err));
    return false;
  }

  this->audio_stream_info_ = audio::AudioStreamInfo(16, NUM_CHANNELS, this->sample_rate_);
  this->best_mic_ = 0;
  this->energy_counter_ = 0;
  memset(this->mic_energy_, 0, sizeof(this->mic_energy_));
  ESP_LOGI(TAG, "TDM driver started on I2S port %d", (int)this->parent_->get_port());

  return true;
}

void I2STDMAudioMicrophone::start() {
  if (this->is_failed())
    return;
  xSemaphoreTake(this->active_listeners_semaphore_, 0);
  // Пре-ролл: новый слушатель (voice_assistant) подключился после взвода.
  // Перезапуск задачи драйвера здесь НЕ используется: start()/stop() — это
  // семафор-счётчик слушателей, и при смене потребителя micro_wake_word ->
  // voice_assistant счётчик не опускается до нуля, задача продолжает работать.
  if (this->preroll_armed_.load()) {
    this->preroll_take_since_arm_.store(true);
  }
}

void I2STDMAudioMicrophone::stop() {
  if (this->state_ == microphone::STATE_STOPPED || this->is_failed())
    return;
  xSemaphoreGive(this->active_listeners_semaphore_);
  // Конец рана (voice_assistant отключился, взвода нет): отключаем усиление
  // потока — дальше микрофон снова слушает micro_wake_word, которому нужен
  // сырой уровень. НО: пока реплей не доставлен, гейн не трогаем — между
  // consume и первой публикацией может случиться лишний stop/start
  // (голосовой ассистент рестартит микрофон при открытии сессии), и усиление
  // обязано пережить эти рестарты.
  if (!this->preroll_armed_.load() && !this->preroll_replay_active_ &&
      this->run_gain_active_.exchange(false)) {
    ESP_LOGD(TAG, "Run gain off (last listener stopped)");
  }
  // Пре-ролл: смена потребителя — по уходу слушателя при взводе, БЕЗ привязки
  // к порядку start()/stop(). Отключающийся источник уже выключил свой колбэк
  // (MicrophoneSource::stop() ставит enabled_=false ДО вызова stop()), поэтому
  // реплей достанется только оставшемуся слушателю и micro_wake_word не увидит
  // собственное wake-слово второй раз. Два пути:
  //  (а) take_since_arm: новый слушатель уже успел вызвать start() — классика;
  //  (б) свежего start() не было, но микрофон держит другой слушатель. Так
  //      бывает после успешного рана: voice_assistant порой проходит переход в
  //      STREAMING_RESPONSE мимо STOPPING_MICROPHONE и не останавливает свой
  //      источник; в следующем ране его mic_source_->start() — no-op (enabled_
  //      и так true), драйвера start() нет вообще и take_since_arm не взводится.
  //      Тогда уход wake-слушателя — единственный сигнал смены караула, и без
  //      этой ветки взвод протухал (arm expired): публикация оставалась
  //      замороженной и съедала команду, реплея и усиления не было.
  if (this->preroll_armed_.load()) {
    const bool take_since_arm = this->preroll_take_since_arm_.exchange(false);
    const bool others_listening = uxSemaphoreGetCount(this->active_listeners_semaphore_) < MAX_LISTENERS;
    if (take_since_arm || others_listening) {
      if (!take_since_arm) {
        ESP_LOGD(TAG, "Pre-roll: consumer swap without a fresh start (listener left)");
      }
      this->preroll_consume_request_.store(true);
    }
    // Если это был последний слушатель — задача драйвера остановится, и взвод
    // потребляет путь перезапуска задачи в mic_task (consume при новом старте).
  }
}

void I2STDMAudioMicrophone::stop_driver_() {
  esp_err_t err;
  if (this->rx_handle_ != nullptr) {
    err = i2s_channel_disable(this->rx_handle_);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Error stopping: %s", esp_err_to_name(err));
    }
    err = i2s_del_channel(this->rx_handle_);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Error deleting: %s", esp_err_to_name(err));
    }
    this->rx_handle_ = nullptr;
  }
  if (this->locked_driver_) {
    this->parent_->unlock();
    this->locked_driver_ = false;
  }
}

static void average_mics_(uint8_t *buf, size_t len) {
  size_t num_frames = len / FRAME_SZ;
  for (size_t f = 0; f < num_frames; f++) {
    size_t base = f * FRAME_SZ;
    int32_t sum = 0;
    for (int m = 0; m < 4; m++) {
      size_t idx = base + MIC_SLOTS[m] * 2;
      int16_t s;
      memcpy(&s, &buf[idx], 2);
      sum += s;
    }
    int16_t avg = (int16_t)(sum / 4);
    memcpy(&buf[base], &avg, 2);
  }
}

static void accumulate_energy_(const uint8_t *buf, size_t len, uint64_t energy[4]) {
  size_t num_frames = len / FRAME_SZ;
  for (size_t f = 0; f < num_frames; f++) {
    size_t base = f * FRAME_SZ;
    for (int m = 0; m < 4; m++) {
      size_t idx = base + MIC_SLOTS[m] * 2;
      int16_t s;
      memcpy(&s, &buf[idx], 2);
      energy[m] += (uint32_t)(s > 0 ? s : -s);
    }
  }
}

static void apply_gain_(uint8_t *buf, size_t len, const float gain[4]) {
  size_t num_frames = len / FRAME_SZ;
  for (size_t f = 0; f < num_frames; f++) {
    size_t base = f * FRAME_SZ;
    for (int m = 0; m < 4; m++) {
      size_t idx = base + MIC_SLOTS[m] * 2;
      int16_t s;
      memcpy(&s, &buf[idx], 2);
      int32_t scaled = (int32_t)(s * gain[m]);
      if (scaled > 32767) scaled = 32767;
      if (scaled < -32768) scaled = -32768;
      s = (int16_t) scaled;
      memcpy(&buf[idx], &s, 2);
    }
  }
}

// === Пре-ролл: кольцевой буфер ===

void I2STDMAudioMicrophone::preroll_allocate_() {
  if (this->preroll_ms_ == 0)
    return;

  // Ёмкость = пре-ролл + запас: пока позиция чтения догоняет запись (реплей),
  // в кольце параллельно накапливается живой звук, который тоже должен дойти
  // до подписчиков без потери. Запас = половина пре-ролла, но не меньше 500 мс.
  const uint32_t margin_ms = std::max(this->preroll_ms_ / 2, (uint32_t) 500);
  const uint32_t capacity_ms = this->preroll_ms_ + margin_ms;
  this->preroll_capacity_ = (size_t) capacity_ms * this->sample_rate_ / 1000;
  this->preroll_chunk_samples_ = (size_t) READ_DURATION_MS * this->sample_rate_ / 1000;
  const size_t bytes = this->preroll_capacity_ * sizeof(int16_t);

  this->preroll_buf_ = (int16_t *) heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
  if (this->preroll_buf_ == nullptr) {
    ESP_LOGW(TAG, "Pre-roll: PSRAM alloc of %u bytes failed, pre-roll disabled", (unsigned) bytes);
    this->preroll_ms_ = 0;
    this->preroll_capacity_ = 0;
    return;
  }
  ESP_LOGI(TAG, "Pre-roll buffer: %u ms (%u samples, %u KB in PSRAM), replay pace %u chunks/cycle",
           (unsigned) capacity_ms, (unsigned) this->preroll_capacity_, (unsigned) (bytes / 1024),
           (unsigned) PREROLL_MAX_CHUNKS_PER_CYCLE);
}

void I2STDMAudioMicrophone::arm_preroll() {
  if (this->preroll_buf_ == nullptr)
    return;
  this->preroll_take_since_arm_.store(false);
  this->preroll_consume_request_.store(false);
  this->preroll_armed_ms_.store(millis());
  this->preroll_armed_.store(true);
  ESP_LOGD(TAG, "Pre-roll armed");
}

void I2STDMAudioMicrophone::preroll_append_(const uint8_t *data, size_t len) {
  if (this->preroll_buf_ == nullptr)
    return;
  const size_t frames = len / FRAME_SZ;
  for (size_t f = 0; f < frames; f++) {
    int16_t s;
    memcpy(&s, &data[f * FRAME_SZ], 2);
    this->preroll_buf_[this->preroll_head_] = s;
    this->preroll_head_ = (this->preroll_head_ + 1) % this->preroll_capacity_;
    this->preroll_total_++;
  }
}

void I2STDMAudioMicrophone::preroll_consume_arm_() {
  if (this->preroll_buf_ == nullptr)
    return;
  if (!this->preroll_armed_.exchange(false))
    return;

  this->preroll_take_since_arm_.store(false);

  const uint32_t armed_ms = this->preroll_armed_ms_.load();
  const uint32_t age = millis() - armed_ms;
  if (age > PREROLL_ARM_EXPIRE_MS) {
    ESP_LOGW(TAG, "Pre-roll armed but the consumer change happened %u ms later, replay skipped", (unsigned) age);
    // Публикация была заморожена с момента взвода — пропускаем накопленный
    // backlog, чтобы «задержанный» звук не вылился пачкой после разморозки.
    this->preroll_read_idx_ = this->preroll_head_;
    this->preroll_read_counter_ = this->preroll_total_;
    return;
  }

  const size_t preroll_samples = (size_t) this->preroll_ms_ * this->sample_rate_ / 1000;
  // В кольце валидны только последние min(total, capacity) сэмплов.
  // Отматываемся от ТЕКУЩЕЙ позиции записи (consume выполняется в контексте
  // mic_task — единственного писателя): реплей = [сейчас-2с .. сейчас], а за
  // ним сразу живой звук — без дубля хвоста wake-слова между реплеем и live.
  const uint64_t total_now = this->preroll_total_;
  const size_t valid = (size_t) std::min<uint64_t>(total_now, this->preroll_capacity_);
  // Кламп на сэмплы, записанные с последнего старта задачи: если задача стояла
  // (микрофон был полностью остановлен), в кольце за позицией записи лежат
  // хвосты прошлых ранов — их в реплей не берём, реплей укорачивается.
  const uint64_t recorded_since_task_start = total_now - this->preroll_total_at_task_start_;
  const size_t avail = (size_t) std::min<uint64_t>(valid, recorded_since_task_start);
  const size_t want = std::min(avail, preroll_samples);
  if (want == 0)
    return;

  this->preroll_read_idx_ = (this->preroll_head_ + this->preroll_capacity_ - want) % this->preroll_capacity_;
  this->preroll_read_counter_ = total_now - want;
  this->preroll_silence_left_ = (size_t) PREROLL_SILENCE_PREFIX_MS * this->sample_rate_ / 1000;
  this->preroll_replay_active_ = true;
  this->preroll_replay_started_ms_ = millis();
  // Усиление потока для HA-контура (VAD/STT): включено ровно на ран — с
  // реплея до конца рана. Выключается только новым mww-циклом (старт задачи
  // без взвода и без реплея) или уходом последнего слушателя после реплея —
  // рестарты задачи в середине рана усиление переживают.
  if (this->run_gain_auto_ || this->run_gain_ > 1.0f) {
    this->run_gain_active_.store(true);
    if (this->run_gain_auto_) {
      // АРУ: стартовый коэффициент — по RMS реплейных сэмплов (кольцо),
      // дальше подстраивается по live-потоку в preroll_publish_.
      float energy = 0.0f;
      for (size_t i = 0; i < want; i++) {
        int16_t s;
        memcpy(&s, &this->preroll_buf_[(this->preroll_read_idx_ + i) % this->preroll_capacity_], 2);
        energy += (float) s * (float) s;
      }
      const float rms = sqrtf(energy / (float) want);
      float gain = (rms > 1.0f) ? (PREROLL_AGC_TARGET_RMS / rms) : PREROLL_AGC_MAX_GAIN;
      if (gain < 1.0f)
        gain = 1.0f;
      if (gain > PREROLL_AGC_MAX_GAIN)
        gain = PREROLL_AGC_MAX_GAIN;
      this->agc_gain_ = gain;
      this->agc_energy_ = 0.0f;
      this->agc_samples_ = 0;
    } else {
      this->agc_gain_ = this->run_gain_;
    }
    ESP_LOGI(TAG, "Pre-roll: run gain on (%s, x%.1f)", this->run_gain_auto_ ? "auto" : "fixed", this->agc_gain_);
  }
  ESP_LOGI(TAG, "Pre-roll: replaying %u ms of audio recorded before the wake word",
           (unsigned) (want * 1000 / this->sample_rate_));
}

void I2STDMAudioMicrophone::preroll_task_cycle_() {
  if (!this->preroll_armed_.load())
    return;
  if (this->preroll_consume_request_.exchange(false)) {
    this->preroll_consume_arm_();
    return;
  }
  if ((uint32_t) (millis() - this->preroll_armed_ms_.load()) > PREROLL_ARM_EXPIRE_MS) {
    this->preroll_armed_.store(false);
    this->preroll_take_since_arm_.store(false);
    if (this->run_gain_active_.exchange(false)) {
      ESP_LOGD(TAG, "Run gain off (arm expired)");
    }
    // Публикация была заморожена с момента взвода: пропускаем накопленный
    // backlog и продолжаем живым потоком, не выливая «задержанный» звук.
    this->preroll_read_idx_ = this->preroll_head_;
    this->preroll_read_counter_ = this->preroll_total_;
    ESP_LOGD(TAG, "Pre-roll arm expired without a consumer change");
  }
}

void I2STDMAudioMicrophone::preroll_publish_(std::vector<uint8_t> &chunk) {
  // Публикация из кольца: сначала реплей пре-ролла, затем накопленный живой звук,
  // затем — обычный режим (по одному свежему чанку за цикл). Чанки собираются как
  // TDM-фреймы (int16 в слоте 0, остальные слоты нулевые) — формат идентичен
  // живому потоку: voice_assistant и micro_wake_word читают только канал 0.
  //
  // Пока взвод не потреблён (между wake-детектом и сменой потребителя) публикация
  // ЗАМОРОЖЕНА: живой хвост wake-слова не должен уходить в HA до отмотки — иначе
  // он дублируется в начале реплея, а его громкий первый чанк «встревоживает»
  // SPEEX AGC в HA (тот роняет усиление, и VAD перестаёт видеть речь).
  if (this->preroll_armed_.load() && !this->preroll_replay_active_) {
    return;
  }

  size_t published_chunks = 0;

  // Префикс-тишина перед реплеем: HA-тракт (SPEEX AGC + silero VAD) настроен на
  // поток, начинающийся с тишины — так жила система до пре-ролла.
  if (this->preroll_replay_active_ && (this->preroll_silence_left_ > 0)) {
    while ((published_chunks < PREROLL_MAX_CHUNKS_PER_CYCLE) && (this->preroll_silence_left_ > 0)) {
      const size_t k = std::min(this->preroll_chunk_samples_, this->preroll_silence_left_);
      chunk.resize(k * FRAME_SZ);
      memset(chunk.data(), 0, k * FRAME_SZ);
      this->data_callbacks_.call(chunk);
      this->preroll_silence_left_ -= k;
      published_chunks++;
    }
    if (this->preroll_silence_left_ > 0) {
      // Тишину ещё не дослали — реплей начнётся в следующем цикле
      this->preroll_replaying_.store(true);
      return;
    }
  }

  while (published_chunks < PREROLL_MAX_CHUNKS_PER_CYCLE) {
    const size_t backlog = (size_t) (this->preroll_total_ - this->preroll_read_counter_);
    if (backlog == 0)
      break;
    const size_t k = std::min(this->preroll_chunk_samples_, backlog);
    // Если после этого чанка ещё остался запас — это реплей, а не свежий звук
    this->preroll_replaying_.store(backlog > k);
    chunk.resize(k * FRAME_SZ);
    // Усиление для HA-контура (включено ровно на время рана): исходный поток
    // после усреднения 4 микрофонов тихий, из-за чего silero VAD в HA не
    // видит речь, а GigaAM-rnnt на длинном входе выдаёт пустой транскрипт.
    const bool amplify =
        this->run_gain_active_.load() && (this->run_gain_auto_ || this->run_gain_ > 1.0f);
    // Реплей усиляем, live-чанки ещё и измеряем (для подстройки АРУ).
    const bool live_chunk = !this->preroll_replaying_.load();
    const float gain = this->agc_gain_;
    for (size_t i = 0; i < k; i++) {
      int16_t s;
      memcpy(&s, &this->preroll_buf_[(this->preroll_read_idx_ + i) % this->preroll_capacity_], 2);
      if (amplify) {
        const int32_t v = (int32_t) lroundf((float) s * gain);
        s = (int16_t) std::min(std::max(v, -PREROLL_AGC_SAMPLE_LIMIT), PREROLL_AGC_SAMPLE_LIMIT);
      }
      memcpy(&chunk[i * FRAME_SZ], &s, 2);
      if (amplify && live_chunk) {
        this->agc_energy_ += (float) s * (float) s;
      }
    }
    if (amplify && live_chunk) {
      this->agc_samples_ += k;
      if (this->agc_samples_ >= PREROLL_AGC_WINDOW_SAMPLES) {  // 256 мс live
        const float rms = sqrtf(this->agc_energy_ / (float) this->agc_samples_);
        // Симметричная зона вокруг цели 600: рост до 0.7x цели, спад от 1.4x
        // цели. Прежний гистерезис [250..3200] был «мёртвой зоной»: тихая
        // live-речь (RMS 210-300 после усиления) застревала без подстройки.
        if (rms > 20.0f && rms < PREROLL_AGC_TARGET_RMS * 0.7f) {
          const float ng = std::min(this->agc_gain_ * 1.4f, PREROLL_AGC_MAX_GAIN);
          ESP_LOGI(TAG, "AGC window: rms=%.0f gain %.2f -> %.2f (up)", rms, this->agc_gain_, ng);
          this->agc_gain_ = ng;
        } else if (rms > PREROLL_AGC_TARGET_RMS * 1.4f) {
          const float ng = std::max(this->agc_gain_ / 1.4f, 1.0f);
          ESP_LOGI(TAG, "AGC window: rms=%.0f gain %.2f -> %.2f (down)", rms, this->agc_gain_, ng);
          this->agc_gain_ = ng;
        }
        this->agc_energy_ = 0.0f;
        this->agc_samples_ = 0;
      }
    }
    this->data_callbacks_.call(chunk);
    this->preroll_read_idx_ = (this->preroll_read_idx_ + k) % this->preroll_capacity_;
    this->preroll_read_counter_ += k;
    published_chunks++;

    if (this->preroll_replay_active_ && (this->preroll_read_counter_ == this->preroll_total_)) {
      this->preroll_replay_active_ = false;
      ESP_LOGI(TAG, "Pre-roll replay sent in %u ms (%u chunks), live audio resumed",
               (unsigned) (millis() - this->preroll_replay_started_ms_), (unsigned) published_chunks);
    }
  }
  this->preroll_replaying_.store(false);
}

void I2STDMAudioMicrophone::mic_task(void *params) {
  I2STDMAudioMicrophone *mic = (I2STDMAudioMicrophone *) params;
  xEventGroupSetBits(mic->event_group_, MicrophoneEventGroupBits::TASK_STARTING);

  {
    const size_t bytes_to_read = mic->audio_stream_info_.ms_to_bytes(READ_DURATION_MS);
    std::vector<uint8_t> samples;
    samples.reserve(bytes_to_read);
    std::vector<uint8_t> preroll_chunk;
    if (mic->preroll_buf_ != nullptr) {
      preroll_chunk.resize(mic->preroll_chunk_samples_ * FRAME_SZ);
    }

    xEventGroupSetBits(mic->event_group_, MicrophoneEventGroupBits::TASK_RUNNING);
    ESP_LOGD(TAG, "Mic task started (armed=%d replay=%d gain=%d)",
             mic->preroll_armed_.load() ? 1 : 0, mic->preroll_replay_active_ ? 1 : 0,
             mic->run_gain_active_.load() ? 1 : 0);

    // Новый цикл wake-детекта: усиление потока выключено (его включит только
    // consume при взведённом пре-ролле). НО если реплей в пути — рестарт
    // задачи СЕРЕДИНА рана: гейн не трогаем (иначе реплей уйдёт неусиленным:
    // consume уже погасил взвод и не сработает повторно). Фиксируем счётчик
    // кольца: отмотка не должна уходить в данные, записанные до старта задачи.
    if (!mic->preroll_armed_.load() && !mic->preroll_replay_active_ && mic->preroll_silence_left_ == 0) {
      mic->run_gain_active_.store(false);
    }
    mic->preroll_total_at_task_start_ = mic->preroll_total_;

    // Взведённый пре-ролл (wake word), путь ПЕРЕЗАПУСКА задачи: потребители
    // разошлись по времени (mww успел полностью остановить микрофон до старта
    // voice_assistant). Отматываем чтение назад ДО первой публикации.
    if (mic->preroll_buf_ != nullptr) {
      mic->preroll_consume_arm_();
    }

    const uint32_t CALIBRATION_FRAMES = 180;
    uint64_t cal_energy[4] = {0};
    uint32_t cal_frames = 0;
    float cal_gain[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    bool calibrated = false;

    uint32_t log_counter = 0;
    uint64_t energy_accum[4] = {0};
    float baseline[4] = {0};
    uint32_t energy_frames = 0;
    int switch_cooldown = 0;
    const float ACTIVITY_THRESHOLD = 2.0f;
    const int SWITCH_COOLDOWN_MAX = 15;
    const float BL_DECAY = 0.5f;
    const float BL_GROW = 0.005f;
    const float IMPROVE_THRESHOLD = 1.03f;

    while (!(xEventGroupGetBits(mic->event_group_) & MicrophoneEventGroupBits::COMMAND_STOP)) {
      if (mic->data_callbacks_.size() > 0) {
        // Пре-ролл, основной путь (задача НЕ перезапускается): ждём отмотки
        // по факту смены потребителя (флаг ставит stop() от micro_wake_word),
        // до этого публикация в preroll_publish_ заморожена.
        if (mic->preroll_buf_ != nullptr) {
          mic->preroll_task_cycle_();
        }

        if (mic->needs_calibration_ && mic->calibration_) {
          mic->needs_calibration_ = false;
          memset(cal_energy, 0, sizeof(cal_energy));
          cal_frames = 0;
          calibrated = false;
          memset(baseline, 0, sizeof(baseline));
          memset(energy_accum, 0, sizeof(energy_accum));
          energy_frames = 0;
          mic->best_mic_ = 0;
          switch_cooldown = 0;
          ESP_LOGI(TAG, "Manual calibration requested");
        }

        samples.resize(bytes_to_read);
        size_t bytes_read = mic->read_(samples.data(), bytes_to_read, 2 * pdMS_TO_TICKS(READ_DURATION_MS));
        samples.resize(bytes_read);

        if (bytes_read == 0) {
          continue;
        }

        if (!calibrated && mic->calibration_) {
          accumulate_energy_(samples.data(), bytes_read, cal_energy);
          cal_frames++;
          if (cal_frames >= CALIBRATION_FRAMES) {
            float avg = 0;
            for (int m = 0; m < 4; m++) avg += (float) cal_energy[m];
            avg /= 4.0f;
            for (int m = 0; m < 4; m++) {
              if (cal_energy[m] > 0)
                cal_gain[m] = avg / (float) cal_energy[m];
            }
            calibrated = true;
            ESP_LOGI(TAG, "Calibrated gains: %.2f/%.2f/%.2f/%.2f",
                     cal_gain[0], cal_gain[1], cal_gain[2], cal_gain[3]);
          }
        }

        if (mic->calibration_) {
          apply_gain_(samples.data(), bytes_read, cal_gain);
        }

        accumulate_energy_(samples.data(), bytes_read, energy_accum);
        energy_frames++;

        if (energy_frames >= 60 && calibrated) {
          float e[4];
          for (int m = 0; m < 4; m++) {
            e[m] = (float) energy_accum[m];
          }

          for (int m = 0; m < 4; m++) {
            if (baseline[m] < 1.0f) {
              baseline[m] = e[m];
            } else if (e[m] < baseline[m]) {
              baseline[m] = baseline[m] * (1.0f - BL_DECAY) + e[m] * BL_DECAY;
            } else {
              baseline[m] = baseline[m] * (1.0f - BL_GROW) + e[m] * BL_GROW;
            }
          }

          float e_norm[4];
          for (int m = 0; m < 4; m++) {
            e_norm[m] = (baseline[m] > 0) ? e[m] / baseline[m] : 1.0f;
          }

          uint8_t best = 0;
          float max_norm = e_norm[0];
          for (int m = 1; m < 4; m++) {
            if (e_norm[m] > max_norm) {
              max_norm = e_norm[m];
              best = m;
            }
          }

          bool has_activity = (max_norm > ACTIVITY_THRESHOLD);

          if (switch_cooldown > 0)
            switch_cooldown--;

          if (has_activity && best != mic->best_mic_ && switch_cooldown == 0) {
            float current_norm = e_norm[mic->best_mic_];
            if (max_norm > current_norm * IMPROVE_THRESHOLD) {
              ESP_LOGI(TAG, "Best mic: MIC%d -> MIC%d (n:%.1f/%.1f)",
                       mic->best_mic_ + 1, best + 1, current_norm, max_norm);
              mic->best_mic_ = best;
              switch_cooldown = SWITCH_COOLDOWN_MAX;
            }
          }

          if (mic->debug_) {
            log_counter++;
            if (log_counter % 2 == 0) {
              ESP_LOGI(TAG, "n:%.1f/%.1f/%.1f/%.1f avg%s",
                       e_norm[0], e_norm[1], e_norm[2], e_norm[3],
                       has_activity ? " *" : "");
            }
          }

          memset(energy_accum, 0, sizeof(energy_accum));
          energy_frames = 0;
        }

        average_mics_(samples.data(), bytes_read);

        if (mic->correct_dc_offset_) {
          mic->fix_dc_offset_(samples);
        }

        // === Пре-ролл ===
        // Каждый обработанный чанк сначала пишется в кольцо (данные переживают
        // остановку задачи драйвера между mww и voice_assistant), а публикуется
        // из позиции чтения: обычно это только что записанный чанк, а после
        // взведения — сначала записанный ранее пре-ролл, темпом до 8 чанков
        // за цикл.
        mic->preroll_append_(samples.data(), bytes_read);
        if (mic->preroll_buf_ == nullptr) {
          mic->data_callbacks_.call(samples);
        } else {
          mic->preroll_publish_(preroll_chunk);
        }
      } else {
        vTaskDelay(pdMS_TO_TICKS(READ_DURATION_MS));
      }
    }
  }

  xEventGroupSetBits(mic->event_group_, MicrophoneEventGroupBits::TASK_STOPPED);
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void I2STDMAudioMicrophone::fix_dc_offset_(std::vector<uint8_t> &data) {
  const uint8_t dc_filter_shift = 10;
  const size_t bytes_per_sample = this->audio_stream_info_.samples_to_bytes(1);
  const uint32_t total_samples = this->audio_stream_info_.bytes_to_samples(data.size());
  for (uint32_t sample_index = 0; sample_index < total_samples; ++sample_index) {
    const uint32_t byte_index = sample_index * bytes_per_sample;
    int32_t input = audio::unpack_audio_sample_to_q31(&data[byte_index], bytes_per_sample);
    int32_t output = input - this->dc_offset_prev_input_ +
                     (this->dc_offset_prev_output_ - (this->dc_offset_prev_output_ >> dc_filter_shift));
    this->dc_offset_prev_input_ = input;
    this->dc_offset_prev_output_ = output;
    audio::pack_q31_as_audio_sample(output, &data[byte_index], bytes_per_sample);
  }
}

size_t I2STDMAudioMicrophone::read_(uint8_t *buf, size_t len, TickType_t ticks_to_wait) {
  size_t bytes_read = 0;
  esp_err_t err = i2s_channel_read(this->rx_handle_, buf, len, &bytes_read, pdTICKS_TO_MS(ticks_to_wait));
  if ((err != ESP_OK) && ((err != ESP_ERR_TIMEOUT) || (ticks_to_wait != 0))) {
    if (!this->status_has_warning()) {
      ESP_LOGW(TAG, "Read error: %s", esp_err_to_name(err));
    }
    this->status_set_warning();
    return 0;
  }
  if ((bytes_read == 0) && (ticks_to_wait > 0)) {
    this->status_set_warning();
    return 0;
  }
  this->status_clear_warning();
  return bytes_read;
}

void I2STDMAudioMicrophone::loop() {
  uint32_t event_group_bits = xEventGroupGetBits(this->event_group_);

  if (event_group_bits & MicrophoneEventGroupBits::TASK_STARTING) {
    ESP_LOGV(TAG, "Task started");
    xEventGroupClearBits(this->event_group_, MicrophoneEventGroupBits::TASK_STARTING);
  }

  if (event_group_bits & MicrophoneEventGroupBits::TASK_RUNNING) {
    ESP_LOGV(TAG, "Task running");
    xEventGroupClearBits(this->event_group_, MicrophoneEventGroupBits::TASK_RUNNING);
    this->state_ = microphone::STATE_RUNNING;
  }

  if (event_group_bits & MicrophoneEventGroupBits::TASK_STOPPED) {
    ESP_LOGV(TAG, "Task stopped");
    vTaskDelete(this->task_handle_);
    this->task_handle_ = nullptr;
    this->stop_driver_();
    xEventGroupClearBits(this->event_group_, ALL_BITS);
    this->status_clear_error();
    this->state_ = microphone::STATE_STOPPED;
  }

  if ((uxSemaphoreGetCount(this->active_listeners_semaphore_) < MAX_LISTENERS) &&
      (this->state_ == microphone::STATE_STOPPED)) {
    this->state_ = microphone::STATE_STARTING;
  }

  if ((uxSemaphoreGetCount(this->active_listeners_semaphore_) == MAX_LISTENERS) &&
      (this->state_ == microphone::STATE_RUNNING)) {
    this->state_ = microphone::STATE_STOPPING;
  }

  switch (this->state_) {
    case microphone::STATE_STARTING:
      if (this->status_has_error()) {
        break;
      }
      if (!this->start_driver_()) {
        ESP_LOGE(TAG, "TDM driver failed to start; retrying in 1 second");
        this->status_momentary_error("driver_fail", 1000);
        this->stop_driver_();
        break;
      }
      if (this->task_handle_ == nullptr) {
        xTaskCreate(I2STDMAudioMicrophone::mic_task, "tdm_mic_task", TASK_STACK_SIZE,
                    (void *) this, TASK_PRIORITY, &this->task_handle_);
        if (this->task_handle_ == nullptr) {
          ESP_LOGE(TAG, "Task failed to start, retrying");
          this->status_momentary_error("task_fail", 1000);
          this->stop_driver_();
        }
      }
      break;
    case microphone::STATE_RUNNING:
      break;
    case microphone::STATE_STOPPING:
      xEventGroupSetBits(this->event_group_, MicrophoneEventGroupBits::COMMAND_STOP);
      break;
    case microphone::STATE_STOPPED:
      break;
  }
}

}  // namespace i2s_tdm_audio
}  // namespace esphome

#endif  // USE_ESP32
