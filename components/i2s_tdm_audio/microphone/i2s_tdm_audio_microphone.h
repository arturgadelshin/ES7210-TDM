#pragma once

#ifdef USE_ESP32

#include "../i2s_tdm_audio.h"

#include "esphome/components/microphone/microphone.h"
#include "esphome/core/component.h"

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace esphome {
namespace i2s_tdm_audio {

class I2STDMAudioMicrophone : public I2STDMAudioIn, public microphone::Microphone, public Component {
 public:
  void setup() override;
  void dump_config() override;
  void start() override;
  void stop() override;
  void loop() override;

  void set_din_pin(int8_t pin) { this->din_pin_ = (gpio_num_t) pin; }
  void set_bits_per_sample(uint8_t bits) { this->bits_per_sample_ = bits; }
  void set_calibration(bool calibration) { this->calibration_ = calibration; }
  void set_correct_dc_offset(bool correct_dc_offset) { this->correct_dc_offset_ = correct_dc_offset; }
  void set_debug(bool debug) { this->debug_ = debug; }
  void request_calibration() { this->needs_calibration_ = true; }

  /// Коэффициент усиления потока, отправляемого подписчикам ВО ВРЕМЯ РАНА
  /// (реплей пре-ролла + живой звук после него, т.е. ровно то, что ест HA:
  /// SPEEX AGC -> silero VAD -> STT). 1.0 = без усиления.
  /// Живой поток ВНЕ рана (его слушает micro_wake_word) не усиливается:
  /// усиленный сигнал может сломать калибровку wake-модели.
  /// Мотивировка: сырой поток после усреднения 4 микрофонов тихий (RMS ~40,
  /// пики ~300): silero VAD в HA почти не видит в нём речь (ран висит до
  /// before_command_timeout и STT получает длинный вход с «шумным хвостом»),
  /// а GigaAM-rnnt на таком входе выдаёт пустой транскрипт. При gain ~8
  /// (пики ~2400 из 32767, клиппинга нет) и VAD, и STT работают стабильно.
  void set_run_gain(float gain) { this->run_gain_ = gain; }
  /// АРУ вместо фиксированного коэффициента: устройство само держит нужный
  /// уровень потока во время рана (цель RMS ~600 из 32768, предел x20,
  /// мягкий лимит сэмпла ±24000). run_gain при этом игнорируется.
  void set_run_gain_auto(bool auto_gain) { this->run_gain_auto_ = auto_gain; }


  /// Пре-ролл: сколько миллисекунд аудио, записанного ДО активации, отправить
  /// подписчикам при следующем старте микрофона. 0 = выключено.
  /// Буфер пишется уже после всей обработки драйвера (калибровка усиления,
  /// усреднение 4 микрофонов, DC-фильтр) и хранится в PSRAM.
  void set_preroll(uint32_t preroll_ms) { this->preroll_ms_ = preroll_ms; }
  /// Взвести пре-ролл: при смене потребителя микрофона (micro_wake_word уходит,
  /// voice_assistant подключается — задача драйвера может при этом как
  /// перезапуститься, так и продолжить работу) сначала будет отправлено
  /// preroll_ms аудио, записанного ДО детекта, а затем живой звук.
  /// Вызывать из автоматизации on_wake_word_detected, ДО voice_assistant.start.
  /// Если смена потребителя не происходит в течение ~1.5 с — взведение само отменяется.
  void arm_preroll();
  /// true, пока отправляется записанный ранее (реплицируемый) звук, а не живой.
  /// Используется в on_data, чтобы не кормить дубликатами сборщик датасета wake-слова.
  bool is_replaying_preroll() const { return this->preroll_replaying_.load(); }

 protected:
  bool start_driver_();
  void stop_driver_();
  void fix_dc_offset_(std::vector<uint8_t> &data);

  size_t read_(uint8_t *buf, size_t len, TickType_t ticks_to_wait);

  static void mic_task(void *params);

  // === Пре-ролл: кольцевой буфер моно int16 (PSRAM) ===
  void preroll_allocate_();
  void preroll_append_(const uint8_t *data, size_t len);
  void preroll_consume_arm_();
  void preroll_publish_(std::vector<uint8_t> &chunk);
  /// Каждый цикл задачи: отмотка по факту смены потребителя -> истечение взвода.
  void preroll_task_cycle_();

  SemaphoreHandle_t active_listeners_semaphore_{nullptr};
  EventGroupHandle_t event_group_{nullptr};
  TaskHandle_t task_handle_{nullptr};

  gpio_num_t din_pin_;
  i2s_chan_handle_t rx_handle_;
  bool calibration_{false};
  bool correct_dc_offset_;
  bool debug_{false};
  volatile bool needs_calibration_{false};
  bool locked_driver_{false};
  int32_t dc_offset_prev_input_{0};
  int32_t dc_offset_prev_output_{0};
  uint8_t bits_per_sample_{32};
  uint8_t best_mic_{0};
  uint32_t energy_counter_{0};
  uint64_t mic_energy_[4]{0};

  // --- Пре-ролл ---
  uint32_t preroll_ms_{0};
  int16_t *preroll_buf_{nullptr};
  size_t preroll_capacity_{0};       // ёмкость кольца в сэмплах (preroll + запас на догон)
  size_t preroll_chunk_samples_{0};  // сэмплов в одном READ_DURATION_MS-чанке
  size_t preroll_head_{0};           // физический индекс записи
  uint64_t preroll_total_{0};        // всего записано сэмплов с загрузки (не сбрасывается при рестарте задачи)
  size_t preroll_read_idx_{0};       // физический индекс чтения
  uint64_t preroll_read_counter_{0}; // всего отправлено сэмплов подписчикам
  std::atomic<bool> preroll_armed_{false};
  std::atomic<uint32_t> preroll_armed_ms_{0};
  std::atomic<bool> preroll_replaying_{false};
  bool preroll_replay_active_{false};
  uint32_t preroll_replay_started_ms_{0};
  // Смена потребителя: start()/stop() — семафор-счётчик слушателей, задача
  // драйвера при смене micro_wake_word -> voice_assistant НЕ перезапускается.
  // Поэтому взвод потребляется по факту ухода старого слушателя ПОСЛЕ прихода
  // нового: start() ставит take_since_arm, stop() (mww) — consume_request.
  std::atomic<bool> preroll_take_since_arm_{false};
  std::atomic<bool> preroll_consume_request_{false};
  // Тишина (сэмплов), отправляемая перед реплеем: тракт HA (SPEEX AGC + VAD)
  // рассчитан на поток, начинающийся с тишины.
  size_t preroll_silence_left_{0};
  // --- Усиление потока во время рана (для HA-контура) ---
  float run_gain_{1.0f};
  // АРУ: усиление выбирается автоматически (по RMS реплея) и подстраивается
  // по live-потоку. При true параметр run_gain игнорируется.
  bool run_gain_auto_{false};
  std::atomic<bool> run_gain_active_{false};
  // Текущий коэффициент усиления (при АРУ — обновляется на границах окна).
  float agc_gain_{1.0f};
  // Окно АРУ live-потока: сумма квадратов и число сэмплов УСИЛЕННЫХ данных.
  float agc_energy_{0.0f};
  size_t agc_samples_{0};
  // Счётчик кольца на момент старта mic_task: отмотка реплея не уходит
  // глубже, чем записано с последнего старта задачи (защита от хвостов
  // прошлых ранов в кольце, когда задача стояла).
  uint64_t preroll_total_at_task_start_{0};
};

}  // namespace i2s_tdm_audio
}  // namespace esphome

#endif  // USE_ESP32
