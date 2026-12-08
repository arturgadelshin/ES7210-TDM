#include "speaker_tap.h"

#ifdef USE_ESP32

#include "esphome/core/log.h"

#include <cmath>

namespace esphome::speaker_tap {

static const char *const TAG = "speaker_tap";

void SpeakerTap::setup() {
  if (this->output_speaker_ != nullptr) {
    // Пробрасываем коллбеки «фреймы проиграны» от выхода вверх по цепочке
    // (resampler/media_player подписываются уже на тап, а не на выход).
    this->output_speaker_->add_audio_output_callback([this](uint32_t new_frames, int64_t write_timestamp) {
      this->audio_output_callback_(new_frames, write_timestamp);
    });
  }
}

void SpeakerTap::dump_config() {
  ESP_LOGCONFIG(TAG, "SpeakerTap: announcement PCM level tap");
  ESP_LOGCONFIG(TAG, "  Output speaker: %s", this->output_speaker_ != nullptr ? "configured" : "NONE");
}

size_t SpeakerTap::play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) {
  if (this->output_speaker_ == nullptr) {
    return 0;
  }

  // Формат, который upstream (resampler) установил на тап — пробрасываем
  // выходу, как это делал сам resampler до появления тапа.
  this->output_speaker_->set_audio_stream_info(this->audio_stream_info_);

  // --- RMS уровня: PCM int16 (announcement/media декодер всегда 16 бит) ---
  if ((data != nullptr) && (length >= 2)) {
    const uint8_t bits = this->audio_stream_info_.get_bits_per_sample();
    if (bits == 16) {
      const int16_t *samples = reinterpret_cast<const int16_t *>(data);
      const size_t n = length / 2;
      float sum_sq = 0.0f;
      for (size_t i = 0; i < n; i++) {
        const float s = (float) samples[i];
        sum_sq += s * s;
      }
      this->level_ = sqrtf(sum_sq / (float) n);
      this->last_data_ms_ = millis();
      static uint32_t last_log_ms = 0;
      if (millis() - last_log_ms >= 400) {
        last_log_ms = millis();
        ESP_LOGD(TAG, "announce RMS=%.0f dBFS=%.1f", this->level_,
                 20.0f * log10f(this->level_ / 32768.0f + 0.000001f));
      }
    } else if (!this->warned_bad_format_) {
      this->warned_bad_format_ = true;
      ESP_LOGW(TAG, "Unexpected PCM format: %u bits per sample — level not computed", bits);
    }
  }

  return this->output_speaker_->play(data, length, ticks_to_wait);
}

void SpeakerTap::start() {
  this->state_ = speaker::STATE_RUNNING;
  this->output_speaker_->start();
}

void SpeakerTap::stop() {
  this->state_ = speaker::STATE_STOPPED;
  this->level_ = 0.0f;
  this->last_data_ms_ = 0;
  this->output_speaker_->stop();
}

void SpeakerTap::finish() {
  this->state_ = speaker::STATE_STOPPED;
  this->output_speaker_->finish();
}

bool SpeakerTap::has_buffered_data() const {
  return (this->output_speaker_ != nullptr) && this->output_speaker_->has_buffered_data();
}

void SpeakerTap::set_volume(float volume) {
  this->volume_ = volume;
  if (this->output_speaker_ != nullptr) {
    this->output_speaker_->set_volume(volume);
  }
}

float SpeakerTap::get_volume() {
  if (this->output_speaker_ != nullptr) {
    return this->output_speaker_->get_volume();
  }
  return this->volume_;
}

void SpeakerTap::set_mute_state(bool mute_state) {
  this->mute_state_ = mute_state;
  if (this->output_speaker_ != nullptr) {
    this->output_speaker_->set_mute_state(mute_state);
  }
}

bool SpeakerTap::get_mute_state() {
  if (this->output_speaker_ != nullptr) {
    return this->output_speaker_->get_mute_state();
  }
  return this->mute_state_;
}

}  // namespace esphome::speaker_tap

#endif  // USE_ESP32
