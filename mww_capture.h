#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace mwwcap {

// 192 КБ исходных 32-bit стереофреймов = 3.072 с при 16 кГц.
static const size_t RING_BYTES = 192 * 1024;
static const size_t WAV_BYTES = 44 + RING_BYTES / 2;
static const uint8_t QUEUE_SIZE = 4;
static const uint8_t MAX_UPLOAD_ATTEMPTS = 3;
static const uint16_t CAP_RATE = 16000;
static const uint16_t CAP_CH = 1;
// Адрес коллектора задаётся из YAML (esphome.on_boot -> mwwcap::set_server):
// приватный адрес живёт в secrets.yaml (fp_collector_host), в репо его нет.
static char srv_ip[24] = {0};
static uint16_t srv_port = 0;

inline void set_server(const char *ip, uint16_t port) {
  strncpy(srv_ip, ip, sizeof(srv_ip) - 1);
  srv_ip[sizeof(srv_ip) - 1] = '\0';
  srv_port = port;
  ESP_LOGI("mwwcap", "collector set to %s:%u", srv_ip, (unsigned) srv_port);
}

static uint8_t *ring = nullptr;
static uint8_t *wav_buffers[QUEUE_SIZE] = {};
static size_t wav_lengths[QUEUE_SIZE] = {};
static size_t wpos = 0;
static size_t fill = 0;
static uint32_t last_rate_log = 0;
static uint32_t rate_accum = 0;
static QueueHandle_t upload_queue = nullptr;
static QueueHandle_t free_queue = nullptr;
static TaskHandle_t up_task = nullptr;

static void put16(uint8_t *p, uint16_t v) {
  p[0] = v & 0xff;
  p[1] = (v >> 8) & 0xff;
}
static void put32(uint8_t *p, uint32_t v) {
  p[0] = v & 0xff;
  p[1] = (v >> 8) & 0xff;
  p[2] = (v >> 16) & 0xff;
  p[3] = (v >> 24) & 0xff;
}

static bool upload_body(uint8_t slot) {
  const uint8_t *wavbuf = wav_buffers[slot];
  const size_t wav_len = wav_lengths[slot];
  int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) {
    ESP_LOGE("mwwcap", "socket failed errno=%d", errno);
    return false;
  }
  struct timeval tv;
  tv.tv_sec = 4;
  tv.tv_usec = 0;
  ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(srv_port);
  addr.sin_addr.s_addr = inet_addr(srv_ip);
  if (::connect(s, (struct sockaddr *) &addr, sizeof(addr)) != 0) {
    ESP_LOGE("mwwcap", "connect failed errno=%d", errno);
    ::shutdown(s, SHUT_RDWR);
    ::close(s);
    return false;
  }
  char hdr[160];
  int hl = snprintf(hdr, sizeof(hdr),
                    "POST /fp HTTP/1.1\r\nHost: %s:%u\r\nContent-Type: audio/wav\r\n"
                    "Content-Length: %u\r\nConnection: close\r\n\r\n",
                    srv_ip, (unsigned) srv_port, (unsigned) wav_len);
  bool ok = ::write(s, hdr, hl) == hl;
  const size_t CH = 8192;
  for (size_t off = 0; ok && off < wav_len; off += CH) {
    size_t len = wav_len - off < CH ? wav_len - off : CH;
    if (::write(s, wavbuf + off, len) != (ssize_t) len)
      ok = false;
    // Уступаем CPU аудиотракту и API ESPHome во время передачи.
    vTaskDelay(pdMS_TO_TICKS(3));
  }
  char resp[64];
  if (ok) {
    ::recv(s, resp, sizeof(resp), 0);
    ESP_LOGI("mwwcap", "slot %u uploaded %u bytes", (unsigned) slot, (unsigned) wav_len);
  } else {
    ESP_LOGE("mwwcap", "slot %u send failed errno=%d", (unsigned) slot, errno);
  }
  ::shutdown(s, SHUT_RDWR);
  ::close(s);
  return ok;
}

// Одна задача последовательно отправляет очередь, не блокируя loop() ESPHome.
static void upload_task_fn(void *) {
  for (;;) {
    uint8_t slot;
    if (xQueueReceive(upload_queue, &slot, portMAX_DELAY) != pdTRUE)
      continue;
    bool uploaded = false;
    for (uint8_t attempt = 1; attempt <= MAX_UPLOAD_ATTEMPTS && !uploaded; ++attempt) {
      uploaded = upload_body(slot);
      if (!uploaded && attempt < MAX_UPLOAD_ATTEMPTS)
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!uploaded)
      ESP_LOGE("mwwcap", "slot %u upload failed 3x, dropping wav", (unsigned) slot);
    wav_lengths[slot] = 0;
    xQueueSend(free_queue, &slot, portMAX_DELAY);
  }
}

static void ensure_init() {
  if (ring == nullptr)
    ring = (uint8_t *) heap_caps_malloc(RING_BYTES, MALLOC_CAP_SPIRAM);
  if (upload_queue == nullptr)
    upload_queue = xQueueCreate(QUEUE_SIZE, sizeof(uint8_t));
  if (free_queue == nullptr) {
    QueueHandle_t queue = xQueueCreate(QUEUE_SIZE, sizeof(uint8_t));
    if (queue != nullptr) {
      free_queue = queue;
      uint8_t allocated = 0;
      for (uint8_t slot = 0; slot < QUEUE_SIZE; ++slot) {
        wav_buffers[slot] = (uint8_t *) heap_caps_malloc(WAV_BYTES, MALLOC_CAP_SPIRAM);
        if (wav_buffers[slot] != nullptr) {
          xQueueSend(free_queue, &slot, 0);
          ++allocated;
        }
      }
      ESP_LOGI("mwwcap", "init ok: ring=%u, %u wav buffers x %u bytes, collector=%s:%u",
               (unsigned) RING_BYTES, (unsigned) allocated, (unsigned) WAV_BYTES,
               srv_ip, (unsigned) srv_port);
    }
  }
  if (up_task == nullptr && upload_queue != nullptr && free_queue != nullptr) {
    if (xTaskCreatePinnedToCore(upload_task_fn, "mww_upload", 4096, nullptr, 1, &up_task, 1) != pdPASS)
      ESP_LOGE("mwwcap", "failed to create upload task");
  }
}

static void assemble_wav(uint8_t slot) {
  uint8_t *wavbuf = wav_buffers[slot];
  const size_t total = fill;
  const size_t start = (wpos + RING_BYTES - fill) % RING_BYTES;
  const uint32_t data_len = (uint32_t) (total / 4 * 2);
  memcpy(wavbuf + 0, "RIFF", 4);
  put32(wavbuf + 4, 36 + data_len);
  memcpy(wavbuf + 8, "WAVE", 4);
  memcpy(wavbuf + 12, "fmt ", 4);
  put32(wavbuf + 16, 16);
  put16(wavbuf + 20, 1);
  put16(wavbuf + 22, CAP_CH);
  put32(wavbuf + 24, CAP_RATE);
  put32(wavbuf + 28, CAP_RATE * CAP_CH * 2);
  put16(wavbuf + 32, CAP_CH * 2);
  put16(wavbuf + 34, 16);
  memcpy(wavbuf + 36, "data", 4);
  put32(wavbuf + 40, data_len);
  size_t j = 44;
  for (size_t i = 0; i + 4 <= total; i += 4) {
    size_t p = (start + i) % RING_BYTES;
    const uint8_t *src4;
    uint8_t tmp[4];
    if (p + 4 <= RING_BYTES) {
      src4 = ring + p;
    } else {
      size_t n1 = RING_BYTES - p;
      memcpy(tmp, ring + p, n1);
      memcpy(tmp + n1, ring, 4 - n1);
      src4 = tmp;
    }
    // Из 32-bit стереофрейма микрофона берём старшие 16 бит одного канала.
    wavbuf[j++] = src4[2];
    wavbuf[j++] = src4[3];
  }
  wav_lengths[slot] = j;
}

inline void trigger() {
  if (srv_port == 0) {
    ESP_LOGW("mwwcap", "collector address not set (mwwcap::set_server), capture skipped");
    return;
  }
  ensure_init();
  if (ring == nullptr || upload_queue == nullptr || free_queue == nullptr)
    return;
  uint8_t slot;
  if (xQueueReceive(free_queue, &slot, 0) != pdTRUE) {
    ESP_LOGW("mwwcap", "capture queue full, trigger skipped");
    return;
  }
  const size_t pre_bytes = fill;
  assemble_wav(slot);
  if (xQueueSend(upload_queue, &slot, 0) != pdTRUE) {
    ESP_LOGE("mwwcap", "failed to queue capture");
    wav_lengths[slot] = 0;
    xQueueSend(free_queue, &slot, 0);
    return;
  }
  // Ring не сбрасывается: следующее срабатывание тоже получит последние 3 с.
  ESP_LOGI("mwwcap", "slot %u queued: pre=%u bytes, wav=%u bytes",
           (unsigned) slot, (unsigned) pre_bytes, (unsigned) wav_lengths[slot]);
}

inline void feed(const uint8_t *data, size_t n) {
  ensure_init();
  if (ring == nullptr)
    return;
  uint32_t now = esphome::millis();
  rate_accum += n;
  if (now - last_rate_log >= 10000) {
    if (last_rate_log != 0)
      ESP_LOGI("mwwcap", "rate=%u B/s", (unsigned) (rate_accum / 10));
    last_rate_log = now;
    rate_accum = 0;
  }
  // Запись предистории продолжается даже во время любых отправок.
  size_t n1 = (wpos + n <= RING_BYTES) ? n : (RING_BYTES - wpos);
  memcpy(ring + wpos, data, n1);
  if (n1 < n)
    memcpy(ring, data + n1, n - n1);
  wpos = (wpos + n) % RING_BYTES;
  fill += n;
  if (fill > RING_BYTES)
    fill = RING_BYTES;
}

// Совместимость со старыми сгенерированными YAML: очередь стартует без polling.
inline void upload_if_ready() {}

}  // namespace mwwcap
