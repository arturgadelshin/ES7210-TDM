#pragma once

#ifdef USE_ESP32

#include "esphome/components/speaker/speaker.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

#include <freertos/FreeRTOS.h>

namespace esphome::speaker_tap {

/// Прозрачный «отвод» (tap) в speaker-цепочке: все вызовы Speaker
/// пробрасываются в output_speaker, а PCM-данные дополнительно
/// анализируются (RMS по int16) — уровень доступен эффектам кольца
/// через get_level()/is_active(). Ставится между resampler'ом и
/// mixer-входом (announcement_pipeline), поэтому видит ровно то аудио,
/// которое устройство играет в ответ (announce/TTS), независимо от
/// физического динамика.
class SpeakerTap : public speaker::Speaker, public Component {
 public:
  void setup() override;
  void dump_config() override;

  size_t play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) override;
  size_t play(const uint8_t *data, size_t length) override { return this->play(data, length, 0); }

  void start() override;
  void stop() override;
  void finish() override;

  bool has_buffered_data() const override;

  /// Громкость/мьют прокидываются в выход (как у mixer-входов)
  void set_volume(float volume) override;
  float get_volume() override;
  void set_mute_state(bool mute_state) override;
  bool get_mute_state() override;

  void set_pause_state(bool pause_state) override { this->pause_state_ = pause_state; }
  bool get_pause_state() const override { return this->pause_state_; }

  void set_output_speaker(speaker::Speaker *output) { this->output_speaker_ = output; }

  /// RMS последнего PCM-чанка в единицах int16 (0..32768)
  float get_level() const { return this->level_; }
  /// Свежие данные были за последние ~350 мс?
  bool is_active() const {
    return (this->last_data_ms_ != 0) && ((millis() - this->last_data_ms_) < 350);
  }

 protected:
  speaker::Speaker *output_speaker_{nullptr};

  float level_{0.0f};
  uint32_t last_data_ms_{0};
  bool pause_state_{false};
  bool warned_bad_format_{false};
};

}  // namespace esphome::speaker_tap

#endif  // USE_ESP32
