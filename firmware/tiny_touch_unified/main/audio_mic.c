#include "audio_mic.h"

#include <stdint.h>
#include <stdio.h>

#include "config_console.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tusb.h"

// INMP441 wiring for the ESP32-S3 Super Mini. The fingerprint sensor keeps
// GPIO2 (TouchOut), GPIO43 (TX) and GPIO44 (RX), so the microphone uses three
// otherwise-unused pins. L/R must be tied to GND to select the left channel.
#define MIC_I2S_PORT I2S_NUM_0
#define MIC_BCLK_GPIO GPIO_NUM_4
#define MIC_WS_GPIO GPIO_NUM_5
#define MIC_DIN_GPIO GPIO_NUM_6

#define MIC_SAMPLE_RATE 48000
#define MIC_FRAMES_PER_MS (MIC_SAMPLE_RATE / 1000)
#define MIC_BYTES_PER_SAMPLE 2

static const char *TAG = "audio_mic";

static i2s_chan_handle_t s_rx;
static volatile bool s_streaming;
static volatile bool s_test_tone;
static volatile uint32_t s_tx_calls;
static volatile uint32_t s_tx_bytes;
static volatile uint32_t s_tx_zero;
static volatile uint32_t s_tx_skipped;
static volatile int16_t s_pcm_last[8];
static volatile uint16_t s_ff_min = 0xFFFF;
static volatile uint16_t s_ff_max;
static volatile uint16_t s_ff_now;

// Raw I2S diagnostics. Updated by the capture task, consumed by MIC RAW.
// Index 0 is the left slot, index 1 is the right slot.
typedef struct {
  uint32_t count;
  uint32_t nonzero;
  int32_t min;
  int32_t max;
  int32_t last[8];
} mic_channel_stats_t;

static mic_channel_stats_t s_raw[2] = {
    {.min = INT32_MAX, .max = INT32_MIN},
    {.min = INT32_MAX, .max = INT32_MIN},
};

// UAC2 control state. The clock-source GET_CUR(SAM_FREQ) reply is also how the
// TinyUSB audio driver learns the sample rate used by its flow control.
static uint32_t s_sample_rate = MIC_SAMPLE_RATE;
static uint8_t s_clock_valid = 1;
static bool s_mute;
static uint16_t s_volume;

// UAC2 host opened alternate setting 1: the IN endpoint is live.
bool tud_audio_set_itf_cb(uint8_t rhport,
                          tusb_control_request_t const *p_request) {
  (void)rhport;
  uint8_t alt = (uint8_t)tu_u16_low(p_request->wValue);
  s_streaming = alt != 0;
  if (!s_streaming) tud_audio_clear_ep_in_ff();
  return true;
}

bool tud_audio_set_req_entity_cb(uint8_t rhport,
                                 tusb_control_request_t const *p_request,
                                 uint8_t *pBuff) {
  (void)rhport;
  uint8_t ctrl_sel = (uint8_t)tu_u16_high(p_request->wValue);
  uint8_t entity_id = (uint8_t)tu_u16_high(p_request->wIndex);
  if (p_request->bRequest != AUDIO_CS_REQ_CUR) return false;

  if (entity_id == 0x02) {  // Feature unit: mute/volume.
    if (ctrl_sel == AUDIO_FU_CTRL_MUTE &&
        p_request->wLength == sizeof(audio_control_cur_1_t)) {
      s_mute = ((audio_control_cur_1_t *)pBuff)->bCur;
      return true;
    }
    if (ctrl_sel == AUDIO_FU_CTRL_VOLUME &&
        p_request->wLength == sizeof(audio_control_cur_2_t)) {
      s_volume = (uint16_t)((audio_control_cur_2_t *)pBuff)->bCur;
      return true;
    }
  }
  return false;
}

bool tud_audio_get_req_entity_cb(uint8_t rhport,
                                 tusb_control_request_t const *p_request) {
  uint8_t ctrl_sel = (uint8_t)tu_u16_high(p_request->wValue);
  uint8_t entity_id = (uint8_t)tu_u16_high(p_request->wIndex);

  if (entity_id == 0x01 && ctrl_sel == AUDIO_TE_CTRL_CONNECTOR) {
    audio_desc_channel_cluster_t connector = {
        .bNrChannels = 1,
        .bmChannelConfig = (audio_channel_config_t)0,
        .iChannelNames = 0,
    };
    return tud_audio_buffer_and_schedule_control_xfer(
        rhport, p_request, &connector, sizeof(connector));
  }

  if (entity_id == 0x02) {  // Feature unit.
    if (ctrl_sel == AUDIO_FU_CTRL_MUTE) {
      return tud_control_xfer(rhport, p_request, &s_mute, sizeof(s_mute));
    }
    if (ctrl_sel == AUDIO_FU_CTRL_VOLUME) {
      if (p_request->bRequest == AUDIO_CS_REQ_CUR) {
        return tud_control_xfer(rhport, p_request, &s_volume,
                                sizeof(s_volume));
      }
      if (p_request->bRequest == AUDIO_CS_REQ_RANGE) {
        audio_control_range_2_n_t(1) range = {0};
        range.wNumSubRanges = 1;
        range.subrange[0].bMin = -90 * 256;
        range.subrange[0].bMax = 90 * 256;
        range.subrange[0].bRes = 256;
        return tud_audio_buffer_and_schedule_control_xfer(
            rhport, p_request, &range, sizeof(range));
      }
    }
  }

  if (entity_id == 0x04) {  // Clock source.
    if (ctrl_sel == AUDIO_CS_CTRL_SAM_FREQ) {
      if (p_request->bRequest == AUDIO_CS_REQ_CUR) {
        return tud_audio_buffer_and_schedule_control_xfer(
            rhport, p_request, &s_sample_rate, sizeof(s_sample_rate));
      }
      if (p_request->bRequest == AUDIO_CS_REQ_RANGE) {
        audio_control_range_4_n_t(1) range = {0};
        range.wNumSubRanges = 1;
        range.subrange[0].bMin = MIC_SAMPLE_RATE;
        range.subrange[0].bMax = MIC_SAMPLE_RATE;
        range.subrange[0].bRes = 0;
        return tud_audio_buffer_and_schedule_control_xfer(
            rhport, p_request, &range, sizeof(range));
      }
    }
    if (ctrl_sel == AUDIO_CS_CTRL_CLK_VALID) {
      return tud_control_xfer(rhport, p_request, &s_clock_valid,
                              sizeof(s_clock_valid));
    }
  }

  return false;
}

// UAC2 host closed the streaming interface (alternate setting 0).
bool tud_audio_set_itf_close_ep_cb(uint8_t rhport,
                                   tusb_control_request_t const *p_request) {
  (void)rhport;
  (void)p_request;
  s_streaming = false;
  return true;
}

void audio_mic_debug_report(void) {
  if (!s_rx) {
    config_console_send_line("MIC RAW no_channel");
    return;
  }
  char line[192];
  for (int ch = 0; ch < 2; ch++) {
    mic_channel_stats_t *s = &s_raw[ch];
    snprintf(line, sizeof(line),
             "MIC RAW %c n=%lu nz=%lu min=%ld max=%ld last=%08lx %08lx %08lx"
             " %08lx %08lx %08lx %08lx %08lx",
             ch == 0 ? 'L' : 'R', (unsigned long)s->count,
             (unsigned long)s->nonzero, (long)s->min, (long)s->max,
             (unsigned long)(uint32_t)s->last[0],
             (unsigned long)(uint32_t)s->last[1],
             (unsigned long)(uint32_t)s->last[2],
             (unsigned long)(uint32_t)s->last[3],
             (unsigned long)(uint32_t)s->last[4],
             (unsigned long)(uint32_t)s->last[5],
             (unsigned long)(uint32_t)s->last[6],
             (unsigned long)(uint32_t)s->last[7]);
    config_console_send_line(line);
    s->count = 0;
    s->nonzero = 0;
    s->min = INT32_MAX;
    s->max = INT32_MIN;
  }
  snprintf(line, sizeof(line),
           "MIC USB stream=%d tone=%d calls=%lu bytes=%lu zero=%lu skip=%lu"
           " ff=%u/%u/%u pcm=%d %d %d %d",
           s_streaming ? 1 : 0, s_test_tone ? 1 : 0,
           (unsigned long)s_tx_calls, (unsigned long)s_tx_bytes,
           (unsigned long)s_tx_zero, (unsigned long)s_tx_skipped,
           s_ff_min, s_ff_max, s_ff_now, s_pcm_last[0], s_pcm_last[1],
           s_pcm_last[2], s_pcm_last[3]);
  config_console_send_line(line);
  s_tx_calls = 0;
  s_tx_bytes = 0;
  s_tx_zero = 0;
  s_tx_skipped = 0;
  s_ff_min = 0xFFFF;
  s_ff_max = 0;
  s_ff_now = 0;
}

void audio_mic_toggle_test_tone(void) {
  s_test_tone = !s_test_tone;
  config_console_send_line(s_test_tone ? "OK MIC TONE on" : "OK MIC TONE off");
}

// ESP-IDF packs 24-bit I2S samples as three little-endian bytes per slot when
// data_bit_width is 24-bit, so read bytes and sign-extend explicitly.
#define MIC_SAMPLE_BYTES 3
#define MIC_FRAME_BYTES (MIC_SAMPLE_BYTES * 2)

static int32_t mic_unpack_sample(const uint8_t *p) {
  int32_t value = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                            ((uint32_t)p[2] << 16));
  if (value & 0x800000) value |= (int32_t)0xFF000000;
  return value;
}

static void mic_task(void *arg) {
  (void)arg;
  // Stereo capture so both I2S slots are inspected: the INMP441 drives only
  // the slot selected by its L/R pin.
  uint8_t raw[MIC_FRAMES_PER_MS * MIC_FRAME_BYTES];
  int16_t pcm[MIC_FRAMES_PER_MS];

  while (true) {
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_rx, raw, sizeof(raw), &bytes_read,
                                     portMAX_DELAY);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "I2S read failed: %s", esp_err_to_name(err));
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    size_t frames = bytes_read / MIC_FRAME_BYTES;
    static uint32_t last_idx[2];
    for (size_t i = 0; i < frames; i++) {
      for (int ch = 0; ch < 2; ch++) {
        int32_t value = mic_unpack_sample(
            &raw[(i * 2 + ch) * MIC_SAMPLE_BYTES]);
        mic_channel_stats_t *s = &s_raw[ch];
        s->count++;
        if (value != 0) s->nonzero++;
        if (value < s->min) s->min = value;
        if (value > s->max) s->max = value;
        s->last[last_idx[ch]++ & 7] = value;
      }
    }
    if (!tud_mounted() || !tud_audio_mounted()) {
      s_tx_skipped++;
      continue;
    }

    static uint32_t tone_phase;
    for (size_t i = 0; i < frames; i++) {
      int32_t sample;
      if (s_test_tone) {
        sample = (tone_phase < 55) ? 8000 : -8000;
        tone_phase = (tone_phase + 1) % 110;  // ~436 Hz at 48 kHz
      } else {
        // Mix both slots to mono so a mis-strapped L/R pin still produces
        // audible audio while diagnosing the wiring.
        int32_t left =
            mic_unpack_sample(&raw[i * 2 * MIC_SAMPLE_BYTES]) >> 8;
        int32_t right =
            mic_unpack_sample(&raw[(i * 2 + 1) * MIC_SAMPLE_BYTES]) >> 8;
        sample = left + right;
      }
      if (sample > INT16_MAX) sample = INT16_MAX;
      if (sample < INT16_MIN) sample = INT16_MIN;
      pcm[i] = (int16_t)sample;
    }
    if (frames > 0) {
      tu_fifo_t *ff = tud_audio_get_ep_in_ff();
      uint16_t before = ff ? (uint16_t)tu_fifo_count(ff) : 0;
      uint16_t written =
          tud_audio_write(pcm, (uint16_t)(frames * MIC_BYTES_PER_SAMPLE));
      uint16_t after = ff ? (uint16_t)tu_fifo_count(ff) : 0;
      s_tx_calls++;
      s_tx_bytes += written;
      if (written == 0) s_tx_zero++;
      s_ff_now = after;
      uint16_t low = before < after ? before : after;
      uint16_t high = before > after ? before : after;
      if (low < s_ff_min) s_ff_min = low;
      if (high > s_ff_max) s_ff_max = high;
      for (size_t i = 0; i < 4 && i < frames; i++) s_pcm_last[i] = pcm[i];
    }
  }
}

esp_err_t audio_mic_start(void) {
  if (s_rx) return ESP_OK;

  i2s_chan_config_t chan_cfg =
      I2S_CHANNEL_DEFAULT_CONFIG(MIC_I2S_PORT, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = 4;
  chan_cfg.dma_frame_num = MIC_FRAMES_PER_MS * 4;
  esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
    return err;
  }

  i2s_std_config_t std_cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
          I2S_DATA_BIT_WIDTH_24BIT, I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              .mclk = I2S_GPIO_UNUSED,
              .bclk = MIC_BCLK_GPIO,
              .ws = MIC_WS_GPIO,
              .dout = I2S_GPIO_UNUSED,
              .din = MIC_DIN_GPIO,
              .invert_flags =
                  {
                      .mclk_inv = false,
                      .bclk_inv = false,
                      .ws_inv = false,
                  },
          },
  };
  // INMP441 is a 24-bit part on a 32-bit slot. Capture both slots while
  // diagnosing wiring, and keep WS 32 clocks wide to match the slot length.
  // ESP-IDF requires a multiple of 3 for mclk_multiple with 24-bit data.
  std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_384;
  std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
  std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
  std_cfg.slot_cfg.ws_width = 32;

  err = i2s_channel_init_std_mode(s_rx, &std_cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "i2s_channel_init_std_mode failed: %s", esp_err_to_name(err));
    i2s_del_channel(s_rx);
    s_rx = NULL;
    return err;
  }
  err = i2s_channel_enable(s_rx);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "i2s_channel_enable failed: %s", esp_err_to_name(err));
    i2s_del_channel(s_rx);
    s_rx = NULL;
    return err;
  }

  if (xTaskCreate(mic_task, "usb_mic", 4096, NULL, 3, NULL) != pdPASS) {
    ESP_LOGE(TAG, "failed to create microphone task");
    i2s_channel_disable(s_rx);
    i2s_del_channel(s_rx);
    s_rx = NULL;
    return ESP_ERR_NO_MEM;
  }

  ESP_LOGI(TAG, "USB microphone ready (BCLK=GPIO%d WS=GPIO%d DIN=GPIO%d, %d Hz)",
           MIC_BCLK_GPIO, MIC_WS_GPIO, MIC_DIN_GPIO, MIC_SAMPLE_RATE);
  return ESP_OK;
}
