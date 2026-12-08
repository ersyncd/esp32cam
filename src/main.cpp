#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "svelteesp32.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <PsychicHttp.h>
#include <WiFi.h>
#include <lwip/sockets.h>
#include <stdarg.h>

namespace Pins {
constexpr int PWDN = 32, RESET = -1, XCLK = 0, SIOD = 26, SIOC = 27;
constexpr int Y9 = 35, Y8 = 34, Y7 = 39, Y6 = 36, Y5 = 21, Y4 = 19, Y3 = 18,
              Y2 = 5;
constexpr int VSYNC = 25, HREF = 23, PCLK = 22;
// AI-Thinker extras: the white flash LED sits on GPIO 4 and the small red
// status LED on GPIO 33 (wired active LOW).
constexpr int FLASH = 4, STATUS_LED = 33;
} // namespace Pins

// Hotspot credentials live in src/secrets.h, which is git-ignored; copy
// src/secrets.h.example to create it. A clone without that file builds against
// the placeholder below, which keeps the repository free of real passwords.
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef ECHOCAM_AP_SSID
#define ECHOCAM_AP_SSID "ESP32-CAM"
#endif
#ifndef ECHOCAM_AP_PASS
#define ECHOCAM_AP_PASS "change-me-8"
#endif
static constexpr char AP_SSID[] = ECHOCAM_AP_SSID;
static constexpr char AP_PASS[] = ECHOCAM_AP_PASS;
static constexpr char MDNS_NAME[] = "echocam";
// Camera master clock (XCLK) presets. Higher clock raises the capture ceiling
// and the power/heat draw; lower clock lowers both. The OV2640 tops out around
// 24 MHz, and below ~8 MHz the sensor can fail to lock. Values outside this set
// are snapped to the nearest option so the UI can offer a short list.
static constexpr uint32_t XCLK_OPTIONS_HZ[] = {8000000, 10000000, 15000000,
                                               20000000, 24000000};
static constexpr uint8_t XCLK_OPTION_COUNT =
    sizeof(XCLK_OPTIONS_HZ) / sizeof(XCLK_OPTIONS_HZ[0]);
// 24 MHz lifts the QVGA capture ceiling from ~50 to the 60 FPS pacing limit and
// roughly halves per-frame capture time, measured on this board. A marginal
// board can fail to lock there, so init falls back to this clock.
static constexpr uint32_t CAMERA_XCLK_DEFAULT_HZ = 24000000;
static constexpr uint32_t CAMERA_XCLK_FALLBACK_HZ = 20000000;
// The clock the sensor actually locked at; differs from cfg.xclkHz only after a
// fallback, and is what the UI should show as the running clock.
static uint32_t effectiveXclkHz = CAMERA_XCLK_DEFAULT_HZ;
static constexpr uint8_t FPS_MIN = 1;
static constexpr uint8_t FPS_MAX = 60;
static constexpr uint8_t QUALITY_MIN = 0;
static constexpr uint8_t QUALITY_MAX = 63;
static constexpr uint8_t RESOLUTION_MAX = 11;
static constexpr uint8_t METRIC_BATCH_MAX = 10;
static constexpr uint8_t METRIC_BATCH_DEFAULT = 10;
static constexpr int LOG_RING_SIZE = 128;
static constexpr int LOG_MAX_RETURN = 48;
static constexpr uint32_t FRAME_MAGIC = 0x4543484F;
static constexpr uint8_t STREAM_QUEUE_MAX = 8;
// Measured sweet spot for a 320x240 stream over the ESP32-CAM AP: 60 FPS pacing,
// JPEG quality 12 (~4 KB frames) and a full 8-frame ACK window. See the defaults
// below, which mirror this.
static constexpr uint8_t TARGET_FPS_DEFAULT = 60;
static constexpr uint8_t JPEG_QUALITY_DEFAULT = 12;
static constexpr uint8_t RESOLUTION_DEFAULT = 3;
static constexpr uint8_t PENDING_CAP_DEFAULT = 8;

// Gain ceiling is the AGC's upper bound on sensor gain. The driver default is
// 2X, which leaves a dim room dark; the reference firmware pins 32X and looks
// much brighter there. Everything from 8X up costs noise and JPEG bytes.
static constexpr gainceiling_t GAIN_CEILING_OPTIONS[] = {
    GAINCEILING_2X,  GAINCEILING_4X,  GAINCEILING_8X, GAINCEILING_16X,
    GAINCEILING_32X, GAINCEILING_64X, GAINCEILING_128X};
static constexpr uint8_t GAIN_CEILING_COUNT =
    sizeof(GAIN_CEILING_OPTIONS) / sizeof(GAIN_CEILING_OPTIONS[0]);
static constexpr uint8_t GAIN_CEILING_DEFAULT = 4; // 32X
// set_ae_level accepts -2..2 on this sensor (NUM_AE_LEVELS = 5).
static constexpr int8_t AE_LEVEL_MIN = -2, AE_LEVEL_MAX = 2;

// Flash LED is dimmed through LEDC. In low-speed mode channels 0/1 belong to
// timer 0, which the camera driver already owns for XCLK, so the flash uses
// channel 2 with its own timer 1.
static constexpr uint8_t FLASH_LEDC_CHANNEL = 2;
static constexpr ledc_timer_t FLASH_LEDC_TIMER = LEDC_TIMER_1;
static constexpr uint32_t FLASH_PWM_FREQ_HZ = 5000;
static constexpr uint8_t FLASH_PWM_BITS = 8;
static constexpr uint16_t FLASH_DUTY_MAX = 255;

// A preset is one coherent camera setup: sensor size, JPEG quality, pacing and
// the exposure knobs that decide how bright the picture is. The device owns
// this table and applies a preset server-side, so the values land even when the
// browser is busy decoding frames.
struct Preset {
  const char *id;
  const char *label;
  uint8_t resolution;
  uint8_t quality;
  uint8_t fps;
  uint8_t pendingCap;
  uint8_t gainCeiling;
  int8_t aeLevel;
  int8_t brightness;
  bool aec2;
  bool flash;
};
// Frame rates in the comments were measured on this board over the isolated
// network at roughly -70 dBm. That link tops out near 1.8 Mbit/s, so the frame
// size, not the FPS target, is what decides how many frames actually arrive.
static const Preset PRESETS[] = {
    // QVGA at quality 20 sends about 26 FPS of 5.1 KB frames.
    {"smooth", "QVGA smooth", 3, 20, 60, 8, 4, 0, 0, false, false},
    // QQVGA is the only size that keeps up with a 60 FPS target: 49 FPS sent.
    {"tiny", "QQVGA tiny", 0, 12, 60, 8, 4, 0, 0, false, false},
    // HVGA is the most detail the link carries while staying live: 19 FPS.
    {"middle", "HVGA middle", 5, 20, 30, 8, 4, 0, 0, false, false},
    // Brightness is driven by ae_level, not by the gain ceiling: ae_level +2
    // measured a mean luma of 98 against 70 at 0.
    {"bright", "Bright room", 3, 20, 60, 8, 4, 2, 0, false, false},
    {"dim", "Dim room", 3, 20, 60, 8, 4, -2, 0, false, false},
    // ae_level +2 with AEC2 measured 129, the brightest this sensor goes
    // before highlights start to clip.
    {"night", "Dark + flash", 3, 20, 60, 8, 4, 2, 0, true, true},
    // VGA only manages 1 to 6 FPS here; kept for detail, not for live view.
    {"sharp", "VGA detail", 6, 20, 30, 8, 4, 0, 0, false, false},
};
static constexpr uint8_t PRESET_COUNT = sizeof(PRESETS) / sizeof(PRESETS[0]);

PsychicHttpServer httpServer;
PsychicHttpServer wsServer;
PsychicWebSocketHandler wsHandler;
Preferences prefs;

struct DeviceConfig {
  uint8_t fps = TARGET_FPS_DEFAULT;
  uint8_t quality = JPEG_QUALITY_DEFAULT;
  uint8_t resolution = RESOLUTION_DEFAULT;
  bool bootAP = true;
  uint8_t streamMode = 1;
  uint8_t pendingCap = PENDING_CAP_DEFAULT;
  bool metricLogging = false;
  uint8_t metricBatch = METRIC_BATCH_DEFAULT;
  uint32_t xclkHz = CAMERA_XCLK_DEFAULT_HZ;
  int8_t brightness = 0;
  int8_t contrast = 0;
  int8_t saturation = 0;
  uint8_t gainCeiling = GAIN_CEILING_DEFAULT;
  int8_t aeLevel = 0;
  bool aec2 = false;
  bool hmirror = false;
  bool vflip = false;
  bool awb = true;
  bool agc = true;
  bool aec = true;
  // Index into PRESETS of the last preset applied, or -1 after a manual edit.
  // Keeping it here lets the UI show which preset is actually running.
  int8_t activePreset = -1;
  String wifiSsid;
  String wifiPass;
};

DeviceConfig cfg;
volatile int activeSocket = -1;
// Bumped by the stream task each loop. A stale value means the task is parked
// inside esp_camera_fb_get(), which no amount of reconnecting will clear.
volatile uint32_t streamHeartbeatMs = 0;
TaskHandle_t streamTask = nullptr;
static void streamTaskFn(void *);
volatile bool detailedLogging = false;
volatile bool rebootRequested = false;
volatile bool factoryResetRequested = false;
volatile bool wifiConnectRequested = false;
String pendingSsid, pendingPass;

struct RuntimeStats {
  uint32_t frames = 0;
  uint32_t capturedFrames = 0;
  uint32_t sendErrors = 0;
  uint32_t sendNoMemErrors = 0;
  uint32_t queueAllocErrors = 0;
  uint32_t captureErrors = 0;
  uint32_t droppedFrames = 0;
  uint32_t droppedLatestReplaced = 0;
  uint32_t droppedFifoFull = 0;
  uint32_t droppedSendRejected = 0;
  uint32_t droppedAlloc = 0;
  uint32_t ackTimeouts = 0;
  uint32_t pendingFrames = 0;
  uint32_t queuedFrames = 0;
  uint32_t lastJpegBytes = 0;
  uint32_t lastCaptureMs = 0;
  uint32_t lastCaptureUs = 0;
  uint32_t lastSendCallUs = 0;
  uint32_t lastSendQueueMs = 0;
  uint32_t fpsMilli = 0;
  uint32_t captureFpsMilli = 0;
  uint32_t uptimeSec = 0;
};
RuntimeStats stats;
portMUX_TYPE statsMux = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE streamMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t wsAckSeq = 0;
volatile uint32_t wsLastSentSeq = 0;
volatile uint32_t wsAckAtMs = 0;

// The stream task restarts its own sequence numbers. When we resume streaming on
// an already-open socket the browser's ACKs refer to the new numbering, so the
// shared ACK window has to start over too or flow control silently disables.
static void resetStreamAckState() {
  portENTER_CRITICAL(&streamMux);
  wsAckSeq = 0;
  wsLastSentSeq = 0;
  wsAckAtMs = millis();
  portEXIT_CRITICAL(&streamMux);
}

// Flash state is runtime only. Booting with the LED lit would be a surprise and
// a drain, so the flash always starts off and the UI toggle drives it.
volatile bool flashOn = false;
volatile uint8_t flashPercent = 100;

struct LogEntry {
  uint32_t id;
  uint32_t ms;
  uint32_t bootId;
  char level[6];
  char message[96];
};
static LogEntry logRing[LOG_RING_SIZE];
static volatile uint32_t logNextId = 1;
static volatile int logHead = 0;
static volatile int logCount = 0;
static portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t bootId = 1;

static void logEventSilent(const char *level, const char *fmt, ...) {
  LogEntry e;
  e.bootId = bootId;
  e.ms = millis();
  strncpy(e.level, level, sizeof(e.level) - 1);
  e.level[sizeof(e.level) - 1] = 0;
  va_list args;
  va_start(args, fmt);
  vsnprintf(e.message, sizeof(e.message), fmt, args);
  va_end(args);
  portENTER_CRITICAL(&logMux);
  e.id = logNextId++;
  int idx = (logHead + logCount) % LOG_RING_SIZE;
  logRing[idx] = e;
  if (logCount < LOG_RING_SIZE)
    logCount++;
  else
    logHead = (logHead + 1) % LOG_RING_SIZE;
  portEXIT_CRITICAL(&logMux);
}

static void logEvent(const char *level, const char *fmt, ...) {
  LogEntry e;
  e.bootId = bootId;
  e.ms = millis();
  strncpy(e.level, level, sizeof(e.level) - 1);
  e.level[sizeof(e.level) - 1] = 0;
  va_list args;
  va_start(args, fmt);
  vsnprintf(e.message, sizeof(e.message), fmt, args);
  va_end(args);
  portENTER_CRITICAL(&logMux);
  e.id = logNextId++;
  int idx = (logHead + logCount) % LOG_RING_SIZE;
  logRing[idx] = e;
  if (logCount < LOG_RING_SIZE)
    logCount++;
  else
    logHead = (logHead + 1) % LOG_RING_SIZE;
  portEXIT_CRITICAL(&logMux);
  Serial.printf("[%s] %s\n", level, e.message);
}

// Flash LED on GPIO 4, driven by LEDC so the brightness is a real setting. The
// LED is rated for flash use; holding it at 100% for minutes warms the board
// and drains the supply, which the UI warns about.
static void writeFlashDuty(uint8_t percent) {
  const uint16_t duty = (uint16_t)((uint32_t)percent * FLASH_DUTY_MAX / 100);
  ledc_set_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)FLASH_LEDC_CHANNEL, duty);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)FLASH_LEDC_CHANNEL);
}

static void initFlashLed() {
  ledc_timer_config_t timer = {};
  timer.speed_mode = LEDC_LOW_SPEED_MODE;
  timer.duty_resolution = (ledc_timer_bit_t)FLASH_PWM_BITS;
  timer.timer_num = FLASH_LEDC_TIMER;
  timer.freq_hz = FLASH_PWM_FREQ_HZ;
  timer.clk_cfg = LEDC_AUTO_CLK;
  ledc_timer_config(&timer);
  ledc_channel_config_t channel = {};
  channel.gpio_num = Pins::FLASH;
  channel.speed_mode = LEDC_LOW_SPEED_MODE;
  channel.channel = (ledc_channel_t)FLASH_LEDC_CHANNEL;
  channel.intr_type = LEDC_INTR_DISABLE;
  channel.timer_sel = FLASH_LEDC_TIMER;
  channel.duty = 0;
  channel.hpoint = 0;
  if (ledc_channel_config(&channel) != ESP_OK) {
    logEvent("ERROR", "flash_ledc_config_failed gpio=%d", Pins::FLASH);
    return;
  }
  writeFlashDuty(0);
}

static void setFlash(bool on, uint8_t percent) {
  if (percent > 100)
    percent = 100;
  flashPercent = percent;
  flashOn = on;
  writeFlashDuty(on ? percent : 0);
}

static int findPresetIndex(const char *id) {
  if (!id || !*id)
    return -1;
  for (uint8_t i = 0; i < PRESET_COUNT; ++i) {
    if (strcmp(PRESETS[i].id, id) == 0)
      return (int)i;
  }
  return -1;
}

// Copy one preset row into the live config. The sensor write happens later, in
// applyCameraConfig(), so the stream task can be stopped around both.
static void applyPresetToConfig(uint8_t index) {
  const Preset &p = PRESETS[index];
  cfg.resolution = constrain((int)p.resolution, 0, (int)RESOLUTION_MAX);
  cfg.quality = constrain((int)p.quality, (int)QUALITY_MIN, (int)QUALITY_MAX);
  cfg.fps = constrain((int)p.fps, (int)FPS_MIN, (int)FPS_MAX);
  cfg.pendingCap = p.pendingCap;
  cfg.gainCeiling =
      constrain((int)p.gainCeiling, 0, (int)GAIN_CEILING_COUNT - 1);
  cfg.aeLevel =
      (int8_t)constrain((int)p.aeLevel, (int)AE_LEVEL_MIN, (int)AE_LEVEL_MAX);
  cfg.brightness = (int8_t)constrain((int)p.brightness, -2, 2);
  cfg.aec2 = p.aec2;
  // Measured on this board: with auto gain, auto exposure and auto white balance
  // off the same scene reads a mean luma of 22 and a third of the pixels sit
  // near black; with them on it reads 65. Every preset wants them on.
  cfg.awb = cfg.agc = cfg.aec = true;
  cfg.activePreset = (int8_t)index;
  setFlash(p.flash, flashPercent);
}

static void initStatusLed() {
  pinMode(Pins::STATUS_LED, OUTPUT);
  digitalWrite(Pins::STATUS_LED, HIGH); // active LOW
}

// Red LED mirrors the Wi-Fi state: solid while a browser is streaming, a slow
// blink while the AP waits for a client. Cheap enough to run from loop().
static void updateStatusLed() {
  static bool lit = false;
  bool want;
  if (activeSocket >= 0)
    want = true;
  else
    want = (millis() / 1000) % 2 == 0;
  if (want != lit) {
    lit = want;
    digitalWrite(Pins::STATUS_LED, want ? LOW : HIGH);
  }
}

static framesize_t frameSizeFromIndex(uint8_t i) {
  switch (i) {
  case 0:
    return FRAMESIZE_QQVGA;
  case 1:
    return FRAMESIZE_QCIF;
  case 2:
    return FRAMESIZE_HQVGA;
  case 3:
    return FRAMESIZE_QVGA;
  case 4:
    return FRAMESIZE_CIF;
  case 5:
    return FRAMESIZE_HVGA;
  case 6:
    return FRAMESIZE_VGA;
  case 7:
    return FRAMESIZE_SVGA;
  case 8:
    return FRAMESIZE_XGA;
  case 9:
    return FRAMESIZE_HD;
  case 10:
    return FRAMESIZE_SXGA;
  case 11:
    return FRAMESIZE_UXGA;
  default:
    return FRAMESIZE_QQVGA;
  }
}

static const char *resolutionName(uint8_t i) {
  switch (i) {
  case 0:
    return "QQVGA";
  case 1:
    return "QCIF";
  case 2:
    return "HQVGA";
  case 3:
    return "QVGA";
  case 4:
    return "CIF";
  case 5:
    return "HVGA";
  case 6:
    return "VGA";
  case 7:
    return "SVGA";
  case 8:
    return "XGA";
  case 9:
    return "HD";
  case 10:
    return "SXGA";
  case 11:
    return "UXGA";
  default:
    return "QQVGA";
  }
}

static uint32_t nearestXclkHz(uint32_t hz) {
  uint32_t best = XCLK_OPTIONS_HZ[0];
  uint32_t bestDelta = 0xFFFFFFFFu;
  for (uint8_t i = 0; i < XCLK_OPTION_COUNT; ++i) {
    const uint32_t opt = XCLK_OPTIONS_HZ[i];
    const uint32_t delta = hz > opt ? hz - opt : opt - hz;
    if (delta < bestDelta) {
      bestDelta = delta;
      best = opt;
    }
  }
  return best;
}

static void loadConfig() {
  prefs.begin("echocam", false);
  cfg.fps = constrain((int)prefs.getUChar("fps", TARGET_FPS_DEFAULT),
                      (int)FPS_MIN, (int)FPS_MAX);
  cfg.quality = constrain((int)prefs.getUChar("quality", JPEG_QUALITY_DEFAULT),
                          (int)QUALITY_MIN, (int)QUALITY_MAX);
  cfg.resolution =
      constrain((int)prefs.getUChar("resolution", RESOLUTION_DEFAULT), 0,
                (int)RESOLUTION_MAX);
  cfg.bootAP = prefs.getBool("bootAP", true);
  cfg.streamMode = constrain((int)prefs.getUChar("streamMode", 1), 0, 1);
  cfg.pendingCap = prefs.getUChar("pendingCap", PENDING_CAP_DEFAULT);
  if (cfg.pendingCap != 1 && cfg.pendingCap != 2 && cfg.pendingCap != 4 &&
      cfg.pendingCap != 8)
    cfg.pendingCap = PENDING_CAP_DEFAULT;
  cfg.metricLogging = prefs.getBool("metricLog", false);
  cfg.metricBatch = constrain(
      (int)prefs.getUChar("metricBatch", METRIC_BATCH_DEFAULT), 1,
      (int)METRIC_BATCH_MAX);
  cfg.xclkHz =
      nearestXclkHz(prefs.getUInt("xclk", CAMERA_XCLK_DEFAULT_HZ));
  cfg.brightness =
      (int8_t)constrain((int)prefs.getChar("brightness", 0), -2, 2);
  cfg.contrast = (int8_t)constrain((int)prefs.getChar("contrast", 0), -2, 2);
  cfg.saturation =
      (int8_t)constrain((int)prefs.getChar("saturation", 0), -2, 2);
  cfg.gainCeiling = constrain(
      (int)prefs.getUChar("gainCeiling", GAIN_CEILING_DEFAULT), 0,
      (int)GAIN_CEILING_COUNT - 1);
  cfg.aeLevel = (int8_t)constrain((int)prefs.getChar("aeLevel", 0),
                                  (int)AE_LEVEL_MIN, (int)AE_LEVEL_MAX);
  cfg.aec2 = prefs.getBool("aec2", false);
  cfg.hmirror = prefs.getBool("hmirror", false);
  cfg.vflip = prefs.getBool("vflip", false);
  cfg.awb = prefs.getBool("awb", true);
  cfg.agc = prefs.getBool("agc", true);
  cfg.aec = prefs.getBool("aec", true);
  cfg.activePreset = (int8_t)constrain((int)prefs.getChar("preset", -1), -1,
                                      (int)PRESET_COUNT - 1);
  detailedLogging = prefs.getBool("detailLog", false);
  cfg.wifiSsid = prefs.getString("ssid", "");
  cfg.wifiPass = prefs.getString("pass", "");
}

static void saveConfig() {
  prefs.putUChar("fps", cfg.fps);
  prefs.putUChar("quality", cfg.quality);
  prefs.putUChar("resolution", cfg.resolution);
  prefs.putBool("bootAP", cfg.bootAP);
  prefs.putUChar("streamMode", cfg.streamMode);
  prefs.putUChar("pendingCap", cfg.pendingCap);
  prefs.putBool("metricLog", cfg.metricLogging);
  prefs.putUChar("metricBatch", cfg.metricBatch);
  prefs.putUInt("xclk", cfg.xclkHz);
  prefs.putChar("brightness", cfg.brightness);
  prefs.putChar("contrast", cfg.contrast);
  prefs.putChar("saturation", cfg.saturation);
  prefs.putUChar("gainCeiling", cfg.gainCeiling);
  prefs.putChar("aeLevel", cfg.aeLevel);
  prefs.putBool("aec2", cfg.aec2);
  prefs.putBool("hmirror", cfg.hmirror);
  prefs.putBool("vflip", cfg.vflip);
  prefs.putBool("awb", cfg.awb);
  prefs.putBool("agc", cfg.agc);
  prefs.putBool("aec", cfg.aec);
  prefs.putChar("preset", cfg.activePreset);
}

static void logConfigChange(const char *source, const DeviceConfig &old) {
  Serial.printf("[CFG] source=%s\n", source);
  bool changed = false;
  if (old.fps != cfg.fps) {
    Serial.printf("  fps: %u -> %u\n", old.fps, cfg.fps);
    changed = true;
  }
  if (old.quality != cfg.quality) {
    Serial.printf("  quality: %u -> %u\n", old.quality, cfg.quality);
    changed = true;
  }
  if (old.resolution != cfg.resolution) {
    Serial.printf("  resolution: %s -> %s\n", resolutionName(old.resolution),
                  resolutionName(cfg.resolution));
    changed = true;
  }
  if (old.streamMode != cfg.streamMode) {
    Serial.printf("  streamMode: %s -> %s\n",
                  old.streamMode == 0 ? "fifo" : "latest",
                  cfg.streamMode == 0 ? "fifo" : "latest");
    changed = true;
  }
  if (old.pendingCap != cfg.pendingCap) {
    Serial.printf("  pendingCap: %u -> %u\n", old.pendingCap, cfg.pendingCap);
    changed = true;
  }
  if (old.bootAP != cfg.bootAP) {
    Serial.printf("  bootMode: %s -> %s\n", old.bootAP ? "AP" : "STA",
                  cfg.bootAP ? "AP" : "STA");
    changed = true;
  }
  if (old.metricLogging != cfg.metricLogging) {
    Serial.printf("  metricLogging: %s -> %s\n",
                  old.metricLogging ? "on" : "off",
                  cfg.metricLogging ? "on" : "off");
    changed = true;
  }
  if (old.metricBatch != cfg.metricBatch) {
    Serial.printf("  metricBatch: %u -> %u\n", old.metricBatch,
                  cfg.metricBatch);
    changed = true;
  }
  if (old.xclkHz != cfg.xclkHz) {
    Serial.printf("  xclk: %lu -> %lu Hz\n", (unsigned long)old.xclkHz,
                  (unsigned long)cfg.xclkHz);
    changed = true;
  }
  if (old.brightness != cfg.brightness) {
    Serial.printf("  brightness: %d -> %d\n", old.brightness, cfg.brightness);
    changed = true;
  }
  if (old.contrast != cfg.contrast) {
    Serial.printf("  contrast: %d -> %d\n", old.contrast, cfg.contrast);
    changed = true;
  }
  if (old.saturation != cfg.saturation) {
    Serial.printf("  saturation: %d -> %d\n", old.saturation, cfg.saturation);
    changed = true;
  }
  if (old.gainCeiling != cfg.gainCeiling) {
    Serial.printf("  gainCeiling: %u -> %u\n", old.gainCeiling,
                  cfg.gainCeiling);
    changed = true;
  }
  if (old.aeLevel != cfg.aeLevel) {
    Serial.printf("  aeLevel: %d -> %d\n", old.aeLevel, cfg.aeLevel);
    changed = true;
  }
  if (old.aec2 != cfg.aec2) {
    Serial.printf("  aec2: %d -> %d\n", old.aec2, cfg.aec2);
    changed = true;
  }
  if (old.hmirror != cfg.hmirror) {
    Serial.printf("  hmirror: %d -> %d\n", old.hmirror, cfg.hmirror);
    changed = true;
  }
  if (old.vflip != cfg.vflip) {
    Serial.printf("  vflip: %d -> %d\n", old.vflip, cfg.vflip);
    changed = true;
  }
  if (old.awb != cfg.awb) {
    Serial.printf("  awb: %d -> %d\n", old.awb, cfg.awb);
    changed = true;
  }
  if (old.agc != cfg.agc) {
    Serial.printf("  agc: %d -> %d\n", old.agc, cfg.agc);
    changed = true;
  }
  if (old.aec != cfg.aec) {
    Serial.printf("  aec: %d -> %d\n", old.aec, cfg.aec);
    changed = true;
  }
  if (old.activePreset != cfg.activePreset) {
    Serial.printf("  preset: %s -> %s\n",
                  old.activePreset < 0 ? "none" : PRESETS[old.activePreset].id,
                  cfg.activePreset < 0 ? "none" : PRESETS[cfg.activePreset].id);
    changed = true;
  }
  if (!changed)
    Serial.println("  no changes");
}

static bool startCamera();
static bool restartCamera();

// Push the saved sensor settings into a live driver. The frame size is checked
// by applyCameraConfig() before this runs, so nothing here reallocates buffers.
static bool applySensorSettings() {
  sensor_t *sensor = esp_camera_sensor_get();
  if (!sensor)
    return false;
  bool ok = true;
  if (sensor->set_framesize(sensor, frameSizeFromIndex(cfg.resolution)) != 0)
    ok = false;
  if (sensor->set_quality(sensor, cfg.quality) != 0)
    ok = false;
  if (sensor->set_brightness)
    sensor->set_brightness(sensor, cfg.brightness);
  if (sensor->set_contrast)
    sensor->set_contrast(sensor, cfg.contrast);
  if (sensor->set_saturation)
    sensor->set_saturation(sensor, cfg.saturation);
  if (sensor->set_gainceiling)
    sensor->set_gainceiling(sensor, GAIN_CEILING_OPTIONS[cfg.gainCeiling]);
  if (sensor->set_ae_level)
    sensor->set_ae_level(sensor, cfg.aeLevel);
  if (sensor->set_aec2)
    sensor->set_aec2(sensor, cfg.aec2 ? 1 : 0);
  if (sensor->set_hmirror)
    sensor->set_hmirror(sensor, cfg.hmirror ? 1 : 0);
  if (sensor->set_vflip)
    sensor->set_vflip(sensor, cfg.vflip ? 1 : 0);
  if (sensor->set_whitebal)
    sensor->set_whitebal(sensor, cfg.awb ? 1 : 0);
  if (sensor->set_gain_ctrl)
    sensor->set_gain_ctrl(sensor, cfg.agc ? 1 : 0);
  if (sensor->set_exposure_ctrl)
    sensor->set_exposure_ctrl(sensor, cfg.aec ? 1 : 0);
  return ok;
}

// The OV2640 driver reallocates its DMA frame buffers inside set_framesize, and
// with two buffers in PSRAM a runtime size change has been leaving
// esp_camera_fb_get() blocked forever, which kills the stream until reboot. A
// size change therefore goes through a full driver restart at the new size.
static bool applyCameraConfig() {
  sensor_t *sensor = esp_camera_sensor_get();
  if (!sensor)
    return false;
  if (sensor->status.framesize != frameSizeFromIndex(cfg.resolution))
    return restartCamera();
  return applySensorSettings();
}

static bool startCameraAt(uint32_t xclkHz) {
  camera_config_t c{};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = Pins::Y2;
  c.pin_d1 = Pins::Y3;
  c.pin_d2 = Pins::Y4;
  c.pin_d3 = Pins::Y5;
  c.pin_d4 = Pins::Y6;
  c.pin_d5 = Pins::Y7;
  c.pin_d6 = Pins::Y8;
  c.pin_d7 = Pins::Y9;
  c.pin_xclk = Pins::XCLK;
  c.pin_pclk = Pins::PCLK;
  c.pin_vsync = Pins::VSYNC;
  c.pin_href = Pins::HREF;
  c.pin_sccb_sda = Pins::SIOD;
  c.pin_sccb_scl = Pins::SIOC;
  c.pin_pwdn = Pins::PWDN;
  c.pin_reset = Pins::RESET;
  c.xclk_freq_hz = xclkHz;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = frameSizeFromIndex(cfg.resolution);
  c.jpeg_quality = cfg.quality;
  c.fb_count = psramFound() ? 2 : 1;
  c.fb_location = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  c.grab_mode = CAMERA_GRAB_LATEST;
  esp_err_t e = esp_camera_init(&c);
  if (e != ESP_OK) {
    logEvent("ERROR", "camera_init_failed xclk=%lu err=0x%X psram=%d heap=%u",
             (unsigned long)xclkHz, (unsigned)e, psramFound(),
             ESP.getFreeHeap());
    return false;
  }
  effectiveXclkHz = xclkHz;
  applySensorSettings();
  logEvent("INFO", "camera_ready res=%s quality=%u xclk=%lu fb=%u psram=%u",
           resolutionName(cfg.resolution), cfg.quality, (unsigned long)xclkHz,
           c.fb_count, ESP.getFreePsram());
  return true;
}

static bool startCamera() {
  if (startCameraAt(cfg.xclkHz))
    return true;
  if (cfg.xclkHz != CAMERA_XCLK_FALLBACK_HZ) {
    logEvent("WARN", "camera_init_retry requested=%lu fallback=%lu",
             (unsigned long)cfg.xclkHz, (unsigned long)CAMERA_XCLK_FALLBACK_HZ);
    if (startCameraAt(CAMERA_XCLK_FALLBACK_HZ))
      return true;
  }
  return false;
}

// XCLK is latched when the sensor driver starts, so a clock change needs a full
// driver teardown and re-init rather than a sensor register update.
static bool restartCamera() {
  esp_camera_deinit();
  const bool ok = startCamera();
  // The driver owns its own LEDC channel for XCLK; re-assert ours so the white
  // LED keeps the duty the UI is showing.
  writeFlashDuty(flashOn ? flashPercent : 0);
  return ok;
}

static void startAP() {
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  bool ok = WiFi.softAP(AP_SSID, AP_PASS);
  logEvent(ok ? "INFO" : "ERROR", "wifi_ap start=%s ssid=%s ip=%s",
           ok ? "ok" : "failed", AP_SSID, WiFi.softAPIP().toString().c_str());
}

static bool startSTA(uint32_t timeoutMs = 12000) {
  if (cfg.wifiSsid.length() == 0)
    return false;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());
  const uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < timeoutMs)
    delay(100);
  if (WiFi.status() == WL_CONNECTED) {
    logEvent("INFO", "wifi_sta connected ssid=%s ip=%s rssi=%d",
             cfg.wifiSsid.c_str(), WiFi.localIP().toString().c_str(),
             WiFi.RSSI());
    return true;
  }
  logEvent("WARN", "wifi_sta timeout status=%d", (int)WiFi.status());
  WiFi.disconnect(true);
  return false;
}

static void startMDNS() {
  MDNS.end();
  if (MDNS.begin(MDNS_NAME)) {
    MDNS.addService("http", "tcp", 80);
    logEvent("INFO", "mdns ready http://%s.local", MDNS_NAME);
  } else
    logEvent("WARN", "mdns start_failed");
}

static esp_err_t sendJson(PsychicResponse *response, DynamicJsonDocument &doc,
                          int code = 200) {
  String out;
  serializeJson(doc, out);
  response->setCode(code);
  response->setContentType("application/json; charset=utf-8");
  response->setContent(out.c_str());
  return response->send();
}

static uint32_t getAfterParam(PsychicRequest *request) {
  String u = request->uri();
  int p = u.indexOf("after=");
  if (p < 0)
    return 0;
  return strtoul(u.c_str() + p + 6, nullptr, 10);
}

static void addPresets(JsonArray list) {
  for (uint8_t i = 0; i < PRESET_COUNT; ++i) {
    JsonObject p = list.add<JsonObject>();
    p["id"] = PRESETS[i].id;
    p["label"] = PRESETS[i].label;
    p["resolution"] = PRESETS[i].resolution;
    p["resolutionName"] = resolutionName(PRESETS[i].resolution);
    p["quality"] = PRESETS[i].quality;
    p["fps"] = PRESETS[i].fps;
    p["pendingCap"] = PRESETS[i].pendingCap;
    p["gainCeiling"] = PRESETS[i].gainCeiling;
    p["aeLevel"] = PRESETS[i].aeLevel;
    p["brightness"] = PRESETS[i].brightness;
    p["aec2"] = PRESETS[i].aec2;
    p["flash"] = PRESETS[i].flash;
  }
}

// A sensor register write while the capture loop is mid-frame can wedge the
// driver, so every camera change stops the stream task, applies the change and
// resumes the same socket. The browser never sees the socket drop.
struct StreamPauseOutcome {
  bool paused;
  bool applied;
};

template <typename ApplyFn>
static StreamPauseOutcome withStreamPaused(ApplyFn apply) {
  StreamPauseOutcome outcome{false, false};
  const int resumeSocket = activeSocket;
  if (streamTask != nullptr) {
    activeSocket = -1;
    const uint32_t start = millis();
    while (streamTask != nullptr && millis() - start < 5000)
      delay(10);
    outcome.paused = (streamTask == nullptr);
  } else {
    outcome.paused = true;
  }
  if (outcome.paused)
    outcome.applied = apply();
  if (resumeSocket >= 0 && wsHandler.getClient(resumeSocket) != nullptr &&
      streamTask == nullptr) {
    activeSocket = resumeSocket;
    resetStreamAckState();
    if (xTaskCreatePinnedToCore(
            [](void *) { streamTaskFn(nullptr); }, "camera_stream", 6144,
            nullptr, 2, &streamTask, 1) != pdPASS) {
      streamTask = nullptr;
      logEvent("ERROR", "stream_task_recreate_failed");
    }
  }
  return outcome;
}

static esp_err_t apiConfigGet(PsychicRequest *, PsychicResponse *response) {
  DynamicJsonDocument d(4096);
  d["fps"] = cfg.fps;
  d["quality"] = cfg.quality;
  d["resolution"] = cfg.resolution;
  d["resolutionName"] = resolutionName(cfg.resolution);
  d["mode"] = WiFi.getMode() == WIFI_AP
                  ? "AP"
                  : (WiFi.getMode() == WIFI_STA ? "STA" : "AP+STA");
  d["bootMode"] = cfg.bootAP ? "AP" : "STA";
  d["streamMode"] = cfg.streamMode == 0 ? "fifo" : "latest";
  d["pendingCap"] = cfg.pendingCap;
  d["metricLogging"] = cfg.metricLogging;
  d["metricBatch"] = cfg.metricBatch;
  d["brightness"] = cfg.brightness;
  d["contrast"] = cfg.contrast;
  d["saturation"] = cfg.saturation;
  d["hmirror"] = cfg.hmirror;
  d["vflip"] = cfg.vflip;
  d["awb"] = cfg.awb;
  d["agc"] = cfg.agc;
  d["aec"] = cfg.aec;
  d["gainCeiling"] = cfg.gainCeiling;
  d["aeLevel"] = cfg.aeLevel;
  d["aec2"] = cfg.aec2;
  d["flash"] = flashOn;
  d["flashLevel"] = flashPercent;
  d["activePreset"] = cfg.activePreset >= 0 ? PRESETS[cfg.activePreset].id : "";
  JsonArray gc = d["gainCeilingOptions"].to<JsonArray>();
  for (uint8_t i = 0; i < GAIN_CEILING_COUNT; ++i) {
    char label[8];
    snprintf(label, sizeof(label), "%uX", 2u << i);
    gc.add(label);
  }
  d["aeLevelMin"] = AE_LEVEL_MIN;
  d["aeLevelMax"] = AE_LEVEL_MAX;
  JsonArray presets = d["presets"].to<JsonArray>();
  addPresets(presets);
  d["xclkHz"] = cfg.xclkHz;
  d["effectiveXclkHz"] = effectiveXclkHz;
  JsonArray xo = d["xclkOptions"].to<JsonArray>();
  for (uint8_t i = 0; i < XCLK_OPTION_COUNT; ++i)
    xo.add(XCLK_OPTIONS_HZ[i]);
  d["detailedLogging"] = detailedLogging;
  d["flowControl"] = "render_ack";
  JsonObject r = d["ranges"].to<JsonObject>();
  r["fpsMin"] = FPS_MIN;
  r["fpsMax"] = FPS_MAX;
  r["qualityMin"] = QUALITY_MIN;
  r["qualityMax"] = QUALITY_MAX;
  r["resolutionMax"] = RESOLUTION_MAX;
  return sendJson(response, d);
}

static esp_err_t apiConfigPost(PsychicRequest *request,
                               PsychicResponse *response) {
  DynamicJsonDocument in(2048), out(2048);
  if (deserializeJson(in, request->body())) {
    out["ok"] = false;
    out["error"] = "invalid_json";
    return sendJson(response, out, 400);
  }
  DeviceConfig old = cfg;
  bool cameraChanged = false;
  bool xclkChanged = false;
  if (in["fps"].is<int>()) {
    uint8_t v = constrain(in["fps"].as<int>(), (int)FPS_MIN, (int)FPS_MAX);
    if (v != cfg.fps)
      cfg.fps = v;
  }
  if (in["quality"].is<int>()) {
    uint8_t v =
        constrain(in["quality"].as<int>(), (int)QUALITY_MIN, (int)QUALITY_MAX);
    if (v != cfg.quality) {
      cfg.quality = v;
      cameraChanged = true;
    }
  }
  if (in["resolution"].is<int>()) {
    uint8_t v = constrain(in["resolution"].as<int>(), 0, (int)RESOLUTION_MAX);
    if (v != cfg.resolution) {
      cfg.resolution = v;
      cameraChanged = true;
    }
  }
  if (in["xclkHz"].is<long>() || in["xclkHz"].is<int>()) {
    uint32_t v = nearestXclkHz((uint32_t)in["xclkHz"].as<long>());
    if (v != cfg.xclkHz) {
      cfg.xclkHz = v;
      cameraChanged = true;
      xclkChanged = true;
    }
  }
  if (in["bootMode"].is<const char *>())
    cfg.bootAP = String((const char *)in["bootMode"]) != "STA";
  else if (in["mode"].is<const char *>())
    cfg.bootAP = String((const char *)in["mode"]) != "STA";
  if (in["streamMode"].is<const char *>())
    cfg.streamMode = String((const char *)in["streamMode"]) == "fifo" ? 0 : 1;
  if (in["pendingCap"].is<int>()) {
    int req = in["pendingCap"].as<int>();
    cfg.pendingCap = (req == 2 || req == 4 || req == 8) ? req : 1;
  }
  if (in["metricLogging"].is<bool>())
    cfg.metricLogging = in["metricLogging"].as<bool>();
  if (in["metricBatch"].is<int>())
    cfg.metricBatch =
        constrain(in["metricBatch"].as<int>(), 1, (int)METRIC_BATCH_MAX);
  // The flash is runtime state, not a saved sensor setting, so it is applied
  // here without stopping the camera.
  if (in["flash"].is<bool>() || in["flashLevel"].is<int>()) {
    const bool on = in["flash"].is<bool>() ? in["flash"].as<bool>() : flashOn;
    const uint8_t level = in["flashLevel"].is<int>()
                              ? (uint8_t)constrain(in["flashLevel"].as<int>(),
                                                   0, 100)
                              : flashPercent;
    setFlash(on, level);
    logEvent("INFO", "flash on=%d level=%u", on ? 1 : 0, level);
  }
  if (in["brightness"].is<int>()) {
    int8_t v = (int8_t)constrain(in["brightness"].as<int>(), -2, 2);
    if (v != cfg.brightness) {
      cfg.brightness = v;
      cameraChanged = true;
    }
  }
  if (in["contrast"].is<int>()) {
    int8_t v = (int8_t)constrain(in["contrast"].as<int>(), -2, 2);
    if (v != cfg.contrast) {
      cfg.contrast = v;
      cameraChanged = true;
    }
  }
  if (in["saturation"].is<int>()) {
    int8_t v = (int8_t)constrain(in["saturation"].as<int>(), -2, 2);
    if (v != cfg.saturation) {
      cfg.saturation = v;
      cameraChanged = true;
    }
  }
  if (in["gainCeiling"].is<int>()) {
    uint8_t v = (uint8_t)constrain(in["gainCeiling"].as<int>(), 0,
                                   (int)GAIN_CEILING_COUNT - 1);
    if (v != cfg.gainCeiling) {
      cfg.gainCeiling = v;
      cameraChanged = true;
    }
  }
  if (in["aeLevel"].is<int>()) {
    int8_t v = (int8_t)constrain(in["aeLevel"].as<int>(), (int)AE_LEVEL_MIN,
                                 (int)AE_LEVEL_MAX);
    if (v != cfg.aeLevel) {
      cfg.aeLevel = v;
      cameraChanged = true;
    }
  }
  if (in["aec2"].is<bool>()) {
    if (cfg.aec2 != in["aec2"].as<bool>()) {
      cfg.aec2 = in["aec2"].as<bool>();
      cameraChanged = true;
    }
  }
  if (in["hmirror"].is<bool>()) {
    if (cfg.hmirror != in["hmirror"].as<bool>()) {
      cfg.hmirror = in["hmirror"].as<bool>();
      cameraChanged = true;
    }
  }
  if (in["vflip"].is<bool>()) {
    if (cfg.vflip != in["vflip"].as<bool>()) {
      cfg.vflip = in["vflip"].as<bool>();
      cameraChanged = true;
    }
  }
  if (in["awb"].is<bool>()) {
    if (cfg.awb != in["awb"].as<bool>()) {
      cfg.awb = in["awb"].as<bool>();
      cameraChanged = true;
    }
  }
  if (in["agc"].is<bool>()) {
    if (cfg.agc != in["agc"].as<bool>()) {
      cfg.agc = in["agc"].as<bool>();
      cameraChanged = true;
    }
  }
  if (in["aec"].is<bool>()) {
    if (cfg.aec != in["aec"].as<bool>()) {
      cfg.aec = in["aec"].as<bool>();
      cameraChanged = true;
    }
  }

  bool cameraOk = true;
  if (cameraChanged) {
    StreamPauseOutcome outcome = withStreamPaused([&]() -> bool {
      if (!xclkChanged)
        return applyCameraConfig();
      if (restartCamera())
        return true;
      // A clock the sensor cannot lock would kill the camera; fall back.
      logEvent("ERROR", "xclk_apply_failed revert=%lu",
               (unsigned long)old.xclkHz);
      cfg.xclkHz = old.xclkHz;
      return restartCamera();
    });
    if (!outcome.paused) {
      out["ok"] = false;
      out["error"] = "stream_pause_timeout";
      logEvent("ERROR", "config_apply stream_pause_timeout");
      return sendJson(response, out, 500);
    }
    cameraOk = outcome.applied;
    // A manual sensor edit no longer matches any preset row.
    cfg.activePreset = -1;
  }

  saveConfig();
  logConfigChange("web", old);
  logEvent(cameraOk ? "INFO" : "ERROR",
           "config_applied camera=%s fps=%u quality=%u res=%s",
           cameraOk ? "ok" : "failed", cfg.fps, cfg.quality,
           resolutionName(cfg.resolution));

  out["ok"] = cameraOk;
  out["saved"] = true;
  out["restartRequired"] = false;
  out["fps"] = cfg.fps;
  out["quality"] = cfg.quality;
  out["resolution"] = cfg.resolution;
  out["streamMode"] = cfg.streamMode == 0 ? "fifo" : "latest";
  out["pendingCap"] = cfg.pendingCap;
  out["metricLogging"] = cfg.metricLogging;
  out["metricBatch"] = cfg.metricBatch;
  out["brightness"] = cfg.brightness;
  out["contrast"] = cfg.contrast;
  out["saturation"] = cfg.saturation;
  out["gainCeiling"] = cfg.gainCeiling;
  out["aeLevel"] = cfg.aeLevel;
  out["aec2"] = cfg.aec2;
  out["flash"] = flashOn;
  out["flashLevel"] = flashPercent;
  out["activePreset"] = cfg.activePreset >= 0 ? PRESETS[cfg.activePreset].id
                                              : "";
  out["hmirror"] = cfg.hmirror;
  out["vflip"] = cfg.vflip;
  out["awb"] = cfg.awb;
  out["agc"] = cfg.agc;
  out["aec"] = cfg.aec;
  out["xclkHz"] = cfg.xclkHz;
  out["effectiveXclkHz"] = effectiveXclkHz;
  out["flowControl"] = "render_ack";
  return sendJson(response, out, cameraOk ? 200 : 500);
}

// One endpoint for "make the picture look like that". Applying a preset on the
// device means the browser only sends an id, so the change lands even while the
// client is busy decoding, and it survives a page reload.
static esp_err_t apiPreset(PsychicRequest *request, PsychicResponse *response) {
  DynamicJsonDocument in(256), out(1024);
  if (deserializeJson(in, request->body())) {
    out["ok"] = false;
    out["error"] = "invalid_json";
    return sendJson(response, out, 400);
  }
  int index = findPresetIndex(in["id"] | "");
  if (index < 0 && in["index"].is<int>())
    index = in["index"].as<int>();
  if (index < 0 || index >= PRESET_COUNT) {
    out["ok"] = false;
    out["error"] = "unknown_preset";
    return sendJson(response, out, 400);
  }

  DeviceConfig before = cfg;
  applyPresetToConfig((uint8_t)index);
  StreamPauseOutcome outcome = withStreamPaused([&]() -> bool {
    return applyCameraConfig();
  });
  if (!outcome.paused) {
    out["ok"] = false;
    out["error"] = "stream_pause_timeout";
    logEvent("ERROR", "preset_apply stream_pause_timeout preset=%s",
             PRESETS[index].id);
    return sendJson(response, out, 500);
  }
  saveConfig();
  logConfigChange("preset", before);
  logEvent("INFO", "preset_applied id=%s res=%s quality=%u gain=%uX",
           PRESETS[index].id, resolutionName(cfg.resolution), cfg.quality,
           2u << cfg.gainCeiling);

  out["ok"] = outcome.applied;
  out["preset"] = PRESETS[index].id;
  out["resolution"] = cfg.resolution;
  out["resolutionName"] = resolutionName(cfg.resolution);
  out["quality"] = cfg.quality;
  out["fps"] = cfg.fps;
  out["pendingCap"] = cfg.pendingCap;
  out["gainCeiling"] = cfg.gainCeiling;
  out["aeLevel"] = cfg.aeLevel;
  out["brightness"] = cfg.brightness;
  out["flash"] = flashOn;
  return sendJson(response, out, outcome.applied ? 200 : 500);
}

// The flash is the only control that is not a sensor register, so it gets its
// own short path: no camera pause, no NVS write, immediate response.
static esp_err_t apiFlash(PsychicRequest *request, PsychicResponse *response) {
  DynamicJsonDocument in(256), out(256);
  if (deserializeJson(in, request->body())) {
    out["ok"] = false;
    out["error"] = "invalid_json";
    return sendJson(response, out, 400);
  }
  const bool on = in["flash"].is<bool>() ? in["flash"].as<bool>() : flashOn;
  const uint8_t level = in["level"].is<int>()
                            ? (uint8_t)constrain(in["level"].as<int>(), 0, 100)
                            : flashPercent;
  setFlash(on, level);
  logEvent("INFO", "flash on=%d level=%u", on ? 1 : 0, level);
  out["ok"] = true;
  out["flash"] = flashOn;
  out["level"] = flashPercent;
  return sendJson(response, out);
}

static esp_err_t apiStatus(PsychicRequest *, PsychicResponse *response) {
  DynamicJsonDocument d(3072);
  d["uptimeSec"] = millis() / 1000;
  // A connected client plus a stale heartbeat means the capture call is wedged
  // and only a restart clears it, so surface that instead of showing 0 FPS.
  d["streamStalled"] =
      activeSocket >= 0 && streamTask != nullptr && streamHeartbeatMs != 0 &&
      millis() - streamHeartbeatMs > 4000;
  d["freeHeap"] = ESP.getFreeHeap();
  d["minFreeHeap"] = ESP.getMinFreeHeap();
  d["freePsram"] = ESP.getFreePsram();
  d["psramSize"] = ESP.getPsramSize();
  d["wifiMode"] = WiFi.getMode() == WIFI_AP
                      ? "AP"
                      : (WiFi.getMode() == WIFI_STA ? "STA" : "AP+STA");
  d["rssi"] = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
  d["xclkHz"] = effectiveXclkHz;
  d["configuredXclkHz"] = cfg.xclkHz;
  d["wifiStatus"] = (int)WiFi.status();
  d["wsConnected"] = activeSocket >= 0;
  d["streamMode"] = cfg.streamMode == 0 ? "fifo" : "latest";
  d["pendingCap"] = cfg.pendingCap;
  d["largestInternalBlock"] =
      heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  uint32_t ackSeqSnapshot, ackAtSnapshot;
  portENTER_CRITICAL(&streamMux);
  ackSeqSnapshot = wsAckSeq;
  ackAtSnapshot = wsAckAtMs;
  portEXIT_CRITICAL(&streamMux);
  d["lastAckSeq"] = ackSeqSnapshot;
  d["lastAckAgeMs"] = ackAtSnapshot ? millis() - ackAtSnapshot : 0;
  portENTER_CRITICAL(&statsMux);
  d["frames"] = stats.frames;
  d["sentFrames"] = stats.frames;
  d["capturedFrames"] = stats.capturedFrames;
  d["sendErrors"] = stats.sendErrors;
  d["sendNoMemErrors"] = stats.sendNoMemErrors;
  d["queueAllocErrors"] = stats.queueAllocErrors;
  d["captureErrors"] = stats.captureErrors;
  d["droppedFrames"] = stats.droppedFrames;
  d["droppedLatestReplaced"] = stats.droppedLatestReplaced;
  d["droppedFifoFull"] = stats.droppedFifoFull;
  d["droppedSendRejected"] = stats.droppedSendRejected;
  d["droppedAlloc"] = stats.droppedAlloc;
  d["ackTimeouts"] = stats.ackTimeouts;
  d["pendingFrames"] = stats.pendingFrames;
  d["queuedFrames"] = stats.queuedFrames;
  d["jpegBytes"] = stats.lastJpegBytes;
  d["captureMs"] = stats.lastCaptureMs;
  d["captureUs"] = stats.lastCaptureUs;
  d["sendQueueMs"] = stats.lastSendQueueMs;
  d["sendCallUs"] = stats.lastSendCallUs;
  d["fps"] = stats.fpsMilli / 1000.0;
  d["captureFps"] = stats.captureFpsMilli / 1000.0;
  portEXIT_CRITICAL(&statsMux);
  d["loggerDrops"] = 0;
  return sendJson(response, d);
}

static esp_err_t apiWifiScan(PsychicRequest *, PsychicResponse *response) {
  DynamicJsonDocument d(3072);
  JsonArray arr = d["networks"].to<JsonArray>();
  logEvent("INFO", "wifi_scan_start");
  int n = WiFi.scanNetworks(false, true);
  if (n < 0) {
    d["error"] = "scan_failed";
    d["count"] = 0;
    logEvent("ERROR", "wifi_scan_failed");
  } else {
    for (int i = 0; i < n && i < 30; ++i) {
      JsonObject item = arr.add<JsonObject>();
      item["ssid"] = WiFi.SSID(i);
      item["rssi"] = WiFi.RSSI(i);
      item["secure"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
      item["channel"] = WiFi.channel(i);
    }
    logEvent("INFO", "wifi_scan_done count=%d", n);
  }
  d["count"] = n > 0 ? min(n, 30) : 0;
  WiFi.scanDelete();
  return sendJson(response, d);
}

static esp_err_t apiWifiConnect(PsychicRequest *request,
                                PsychicResponse *response) {
  DynamicJsonDocument in(512), out(512);
  if (deserializeJson(in, request->body())) {
    out["ok"] = false;
    out["error"] = "invalid_json";
    return sendJson(response, out, 400);
  }
  String ssid = in["ssid"] | "";
  String pass = in["pass"] | "";
  if (ssid.length() == 0) {
    out["ok"] = false;
    out["error"] = "ssid_required";
    return sendJson(response, out, 400);
  }
  cfg.wifiSsid = ssid;
  cfg.wifiPass = pass;
  prefs.putString("ssid", cfg.wifiSsid);
  prefs.putString("pass", cfg.wifiPass);
  pendingSsid = ssid;
  pendingPass = pass;
  wifiConnectRequested = true;
  out["ok"] = true;
  out["status"] = "connecting";
  logEvent("INFO", "wifi_connect_requested ssid=%s", ssid.c_str());
  return sendJson(response, out, 202);
}

static esp_err_t apiLogging(PsychicRequest *request,
                            PsychicResponse *response) {
  DynamicJsonDocument in(512), out(512);
  if (deserializeJson(in, request->body())) {
    out["ok"] = false;
    return sendJson(response, out, 400);
  }
  detailedLogging = in["enabled"] | false;
  prefs.putBool("detailLog", detailedLogging);
  out["ok"] = true;
  out["enabled"] = detailedLogging;
  logEvent("INFO", "detailed_logging=%s", detailedLogging ? "ON" : "OFF");
  return sendJson(response, out);
}

static esp_err_t apiMetrics(PsychicRequest *request,
                            PsychicResponse *response) {
  DynamicJsonDocument in(256), out(256);
  if (deserializeJson(in, request->body())) {
    out["ok"] = false;
    return sendJson(response, out, 400);
  }
  if (in["enabled"].is<bool>())
    cfg.metricLogging = in["enabled"].as<bool>();
  if (in["batch"].is<int>())
    cfg.metricBatch =
        constrain(in["batch"].as<int>(), 1, (int)METRIC_BATCH_MAX);
  prefs.putBool("metricLog", cfg.metricLogging);
  prefs.putUChar("metricBatch", cfg.metricBatch);
  out["ok"] = true;
  out["enabled"] = cfg.metricLogging;
  out["batch"] = cfg.metricBatch;
  logEvent("INFO", "metrics enabled=%d batch=%u", cfg.metricLogging ? 1 : 0,
           cfg.metricBatch);
  return sendJson(response, out);
}

static esp_err_t apiReboot(PsychicRequest *, PsychicResponse *response) {
  DynamicJsonDocument d(128);
  d["ok"] = true;
  d["message"] = "reboot_scheduled";
  esp_err_t result = sendJson(response, d, 202);
  rebootRequested = true;
  return result;
}

static esp_err_t apiFactoryReset(PsychicRequest *, PsychicResponse *response) {
  DynamicJsonDocument d(128);
  d["ok"] = true;
  d["message"] = "factory_reset_scheduled";
  esp_err_t result = sendJson(response, d, 202);
  factoryResetRequested = true;
  rebootRequested = true;
  return result;
}

static esp_err_t apiCameraDefaults(PsychicRequest *,
                                   PsychicResponse *response) {
  DynamicJsonDocument out(1024);
  DeviceConfig old = cfg;
  cfg.fps = TARGET_FPS_DEFAULT;
  cfg.quality = JPEG_QUALITY_DEFAULT;
  cfg.resolution = 0;
  cfg.brightness = 0;
  cfg.contrast = 0;
  cfg.saturation = 0;
  cfg.hmirror = false;
  cfg.vflip = false;
  cfg.awb = true;
  cfg.agc = true;
  cfg.aec = true;
  cfg.gainCeiling = GAIN_CEILING_DEFAULT;
  cfg.aeLevel = 0;
  cfg.aec2 = false;
  cfg.activePreset = -1;

  StreamPauseOutcome outcome = withStreamPaused([&]() -> bool {
    return applyCameraConfig();
  });
  bool ok = outcome.applied;
  if (!outcome.paused)
    out["error"] = "stream_pause_timeout";

  saveConfig();
  logConfigChange("camera_defaults", old);
  out["ok"] = ok;
  out["fps"] = cfg.fps;
  out["quality"] = cfg.quality;
  out["resolution"] = cfg.resolution;
  return sendJson(response, out, ok ? 200 : 500);
}

static esp_err_t apiLogs(PsychicRequest *request, PsychicResponse *response) {
  DynamicJsonDocument d(16384);
  d["bootId"] = bootId;
  uint32_t after = getAfterParam(request);
  LogEntry *local = (LogEntry *)malloc(sizeof(LogEntry) * LOG_MAX_RETURN);
  if (!local) {
    d["gapDetected"] = false;
    d["logs"] = nullptr;
    return sendJson(response, d, 500);
  }
  int n = 0;
  uint32_t oldestId = 0;
  portENTER_CRITICAL(&logMux);
  int head = logHead;
  int count = logCount;
  if (count > 0)
    oldestId = logRing[head].id;
  for (int i = 0; i < count && n < LOG_MAX_RETURN; i++) {
    int idx = (head + i) % LOG_RING_SIZE;
    if (logRing[idx].id > after) {
      local[n++] = logRing[idx];
    }
  }
  portEXIT_CRITICAL(&logMux);
  if (after > 0 && oldestId > 0 && after < oldestId) {
    d["gapDetected"] = true;
    d["lostEstimate"] = oldestId - after - 1;
  } else {
    d["gapDetected"] = false;
  }
  JsonArray arr = d["logs"].to<JsonArray>();
  for (int i = 0; i < n; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["id"] = local[i].id;
    o["ms"] = local[i].ms;
    o["level"] = local[i].level;
    o["message"] = local[i].message;
    if (local[i].bootId != bootId)
      o["bootId"] = local[i].bootId;
  }
  free(local);
  return sendJson(response, d);
}

static esp_err_t apiLogsClear(PsychicRequest *, PsychicResponse *response) {
  DynamicJsonDocument out(128);
  portENTER_CRITICAL(&logMux);
  logHead = 0;
  logCount = 0;
  portEXIT_CRITICAL(&logMux);
  out["ok"] = true;
  return sendJson(response, out);
}

struct QueuedJpeg {
  uint8_t *data;
  size_t len;
  size_t capacity;
  uint32_t captureMs;
};

static uint8_t *allocFrameCopy(const uint8_t *data, size_t len) {
  uint8_t *copy =
      (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!copy)
    copy = (uint8_t *)malloc(len);
  if (copy && data && len)
    memcpy(copy, data, len);
  return copy;
}

static esp_err_t sendFramedJpeg(PsychicWebSocketClient *client,
                                const uint8_t *jpeg, size_t jpegLen,
                                uint32_t seq, uint32_t captureMs,
                                uint32_t *sendCallUs) {
  struct __attribute__((packed)) Header {
    uint32_t magic;
    uint32_t seq;
    uint32_t captureMs;
  };
  const size_t total = sizeof(Header) + jpegLen;
  uint8_t *payload =
      (uint8_t *)heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!payload)
    payload = (uint8_t *)malloc(total);
  if (!payload)
    return ESP_ERR_NO_MEM;
  Header header{FRAME_MAGIC, seq, captureMs};
  memcpy(payload, &header, sizeof(header));
  memcpy(payload + sizeof(header), jpeg, jpegLen);
  const int64_t started = esp_timer_get_time();
  esp_err_t result = client->sendMessage(HTTPD_WS_TYPE_BINARY, payload, total);
  const int64_t ended = esp_timer_get_time();
  if (sendCallUs)
    *sendCallUs = (uint32_t)(ended - started);
  free(payload);
  return result;
}

struct MetricSample {
  uint32_t captured;
  uint32_t sent;
  uint32_t pending;
  uint32_t queued;
  uint32_t dropped;
  uint32_t sendErr;
  uint32_t noMem;
  uint32_t heapKb;
  uint32_t largestInternalKb;
  uint32_t psramKb;
  int rssi;
};

static void streamTaskFn(void *) {
  const int taskSocket = activeSocket;
  Serial.printf("[WS] stream_task_start socket=%d core=%d mode=%s "
                "pending_cap=%u metric=%s batch=%u\n",
                taskSocket, xPortGetCoreID(),
                cfg.streamMode == 0 ? "fifo" : "latest", cfg.pendingCap,
                cfg.metricLogging ? "on" : "off", cfg.metricBatch);

  QueuedJpeg queue[STREAM_QUEUE_MAX] = {};
  uint8_t qHead = 0, qCount = 0;
  uint32_t lastSentSeq = 0, lastAckProcessed = 0;
  uint32_t windowStart = millis(), windowFrames = 0, windowCaptured = 0;
  uint32_t lastAckProgressAt = millis();
  uint32_t lastSendErrorLogAt = 0, lastAllocErrorLogAt = 0;
  bool ackTimeoutReported = false;
  uint32_t totalErrors = 0;

  MetricSample metricBuf[METRIC_BATCH_MAX] = {};
  uint8_t metricCount = 0;
  uint32_t metricStartMs = millis();
  uint32_t lastSnapDropped = 0, lastSnapSendErr = 0, lastSnapNoMem = 0;
  {
    portENTER_CRITICAL(&statsMux);
    lastSnapDropped = stats.droppedFrames;
    lastSnapSendErr = stats.sendErrors;
    lastSnapNoMem = stats.sendNoMemErrors;
    portEXIT_CRITICAL(&statsMux);
  }

  auto outstanding = [&]() -> uint32_t {
    return lastSentSeq - lastAckProcessed;
  };
  auto updateQueueStats = [&]() {
    portENTER_CRITICAL(&statsMux);
    stats.pendingFrames = outstanding();
    stats.queuedFrames = qCount;
    portEXIT_CRITICAL(&statsMux);
  };
  auto dropReason = [&](uint32_t *counter, uint32_t n) {
    portENTER_CRITICAL(&statsMux);
    *counter += n;
    stats.droppedFrames += n;
    portEXIT_CRITICAL(&statsMux);
  };
  auto sendOne = [&](PsychicWebSocketClient *client, const uint8_t *bytes,
                     size_t len, uint32_t captureMs) -> bool {
    const uint32_t seq = lastSentSeq + 1;
    uint32_t sendUs = 0;
    portENTER_CRITICAL(&streamMux);
    wsLastSentSeq = seq;
    portEXIT_CRITICAL(&streamMux);
    esp_err_t result =
        sendFramedJpeg(client, bytes, len, seq, captureMs, &sendUs);
    if (result == ESP_OK) {
      lastSentSeq = seq;
      windowFrames++;
      portENTER_CRITICAL(&statsMux);
      stats.frames++;
      stats.lastJpegBytes = len;
      stats.lastSendCallUs = sendUs;
      stats.lastSendQueueMs = sendUs / 1000;
      portEXIT_CRITICAL(&statsMux);
      return true;
    }
    portENTER_CRITICAL(&streamMux);
    if (wsLastSentSeq == seq)
      wsLastSentSeq = lastSentSeq;
    portEXIT_CRITICAL(&streamMux);
    totalErrors++;
    portENTER_CRITICAL(&statsMux);
    stats.sendErrors++;
    if (result == ESP_ERR_NO_MEM)
      stats.sendNoMemErrors++;
    portEXIT_CRITICAL(&statsMux);
    const uint32_t logNow = millis();
    if (logNow - lastSendErrorLogAt >= 1000) {
      Serial.printf("[WS][WARN] frame_send_rejected socket=%d seq=%lu err=0x%X "
                    "(%s) send_us=%lu heap=%u psram=%u; frame_dropped\n",
                    taskSocket, (unsigned long)seq, (unsigned)result,
                    esp_err_to_name(result), (unsigned long)sendUs,
                    ESP.getFreeHeap(), ESP.getFreePsram());
      logEventSilent("WARN", "send_rejected seq=%lu err=%s heap=%u psram=%u",
                     (unsigned long)seq, esp_err_to_name(result),
                     ESP.getFreeHeap(), ESP.getFreePsram());
      lastSendErrorLogAt = logNow;
    }
    return false;
  };

  while (activeSocket == taskSocket && taskSocket >= 0) {
    PsychicWebSocketClient *client = wsHandler.getClient(taskSocket);
    if (!client) {
      Serial.printf("[WS][WARN] client_missing socket=%d\n", taskSocket);
      break;
    }

    uint32_t ackSnapshot;
    portENTER_CRITICAL(&streamMux);
    ackSnapshot = wsAckSeq;
    portEXIT_CRITICAL(&streamMux);
    if (ackSnapshot > lastSentSeq)
      ackSnapshot = lastSentSeq;
    if (ackSnapshot > lastAckProcessed) {
      lastAckProcessed = ackSnapshot;
      lastAckProgressAt = millis();
      ackTimeoutReported = false;
    }

    const uint8_t cap = cfg.pendingCap;
    if (cfg.streamMode == 1 && qCount > 1) {
      const uint8_t oldCount = qCount;
      const uint8_t newestIndex = (qHead + qCount - 1) % STREAM_QUEUE_MAX;
      QueuedJpeg newest = queue[newestIndex];
      for (uint8_t i = 0; i < qCount; ++i) {
        const uint8_t index = (qHead + i) % STREAM_QUEUE_MAX;
        if (index != newestIndex && queue[index].data)
          free(queue[index].data);
        queue[index] = {nullptr, 0, 0, 0};
      }
      queue[qHead] = newest;
      qCount = 1;
      dropReason(&stats.droppedLatestReplaced, oldCount - 1);
    }
    while (qCount && outstanding() < cap && activeSocket == taskSocket) {
      QueuedJpeg &item = queue[qHead];
      if (!sendOne(client, item.data, item.len, item.captureMs)) {
        dropReason(&stats.droppedSendRejected, 1);
      }
      free(item.data);
      item.data = nullptr;
      item.len = 0;
      item.capacity = 0;
      qHead = (qHead + 1) % STREAM_QUEUE_MAX;
      qCount--;
    }
    updateQueueStats();

    streamHeartbeatMs = millis();
    const int64_t captureStart = esp_timer_get_time();
    camera_fb_t *fb = esp_camera_fb_get();
    const int64_t captureEnd = esp_timer_get_time();
    if (!fb) {
      portENTER_CRITICAL(&statsMux);
      stats.captureErrors++;
      portEXIT_CRITICAL(&statsMux);
      if (detailedLogging)
        Serial.printf("[CAM][ERROR] fb_get_failed freeHeap=%u freePsram=%u\n",
                      ESP.getFreeHeap(), ESP.getFreePsram());
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    const uint32_t captureMs = millis();
    const size_t jpegLen = fb->len;
    const uint32_t captureUs = (uint32_t)(captureEnd - captureStart);
    portENTER_CRITICAL(&statsMux);
    stats.capturedFrames++;
    stats.lastCaptureMs = captureUs / 1000;
    stats.lastCaptureUs = captureUs;
    windowCaptured++;
    portEXIT_CRITICAL(&statsMux);

    if (qCount == 0 && outstanding() < cap) {
      if (!sendOne(client, fb->buf, jpegLen, captureMs))
        dropReason(&stats.droppedSendRejected, 1);
    } else if (cfg.streamMode == 1 && qCount > 0) {
      QueuedJpeg &latest = queue[qHead];
      bool replaced = false;
      if (latest.capacity >= jpegLen) {
        memcpy(latest.data, fb->buf, jpegLen);
        latest.len = jpegLen;
        latest.captureMs = captureMs;
        replaced = true;
      } else {
        uint8_t *copy = allocFrameCopy(fb->buf, jpegLen);
        if (copy) {
          free(latest.data);
          latest.data = copy;
          latest.len = jpegLen;
          latest.capacity = jpegLen;
          latest.captureMs = captureMs;
          replaced = true;
        } else {
          portENTER_CRITICAL(&statsMux);
          stats.queueAllocErrors++;
          portEXIT_CRITICAL(&statsMux);
          dropReason(&stats.droppedAlloc, 1);
          if (millis() - lastAllocErrorLogAt >= 1000) {
            Serial.printf("[WS][WARN] latest_slot_resize_failed bytes=%u "
                          "heap=%u psram=%u\n",
                          (unsigned)jpegLen, ESP.getFreeHeap(),
                          ESP.getFreePsram());
            logEventSilent("WARN", "latest_slot_alloc_failed bytes=%u",
                           (unsigned)jpegLen);
            lastAllocErrorLogAt = millis();
          }
        }
      }
      if (replaced)
        dropReason(&stats.droppedLatestReplaced, 1);
    } else if (cfg.streamMode == 0 && qCount >= STREAM_QUEUE_MAX) {
      dropReason(&stats.droppedFifoFull, 1);
    } else {
      uint8_t *copy = allocFrameCopy(fb->buf, jpegLen);
      if (!copy) {
        dropReason(&stats.droppedAlloc, 1);
        portENTER_CRITICAL(&statsMux);
        stats.queueAllocErrors++;
        portEXIT_CRITICAL(&statsMux);
        if (millis() - lastAllocErrorLogAt >= 1000) {
          Serial.printf(
              "[WS][WARN] app_queue_alloc_failed bytes=%u heap=%u psram=%u\n",
              (unsigned)jpegLen, ESP.getFreeHeap(), ESP.getFreePsram());
          logEventSilent("WARN", "app_queue_alloc_failed bytes=%u",
                         (unsigned)jpegLen);
          lastAllocErrorLogAt = millis();
        }
      } else if (cfg.streamMode == 1) {
        queue[qHead] = {copy, jpegLen, jpegLen, captureMs};
        qCount = 1;
      } else {
        const uint8_t tail = (qHead + qCount) % STREAM_QUEUE_MAX;
        queue[tail] = {copy, jpegLen, jpegLen, captureMs};
        qCount++;
      }
    }
    esp_camera_fb_return(fb);

    while (qCount && outstanding() < cfg.pendingCap &&
           activeSocket == taskSocket) {
      QueuedJpeg &item = queue[qHead];
      if (!sendOne(client, item.data, item.len, item.captureMs))
        dropReason(&stats.droppedSendRejected, 1);
      free(item.data);
      item.data = nullptr;
      item.len = 0;
      item.capacity = 0;
      qHead = (qHead + 1) % STREAM_QUEUE_MAX;
      qCount--;
    }
    updateQueueStats();

    const uint32_t now = millis();
    if (outstanding() > 0 && now - lastAckProgressAt > 5000 &&
        !ackTimeoutReported) {
      ackTimeoutReported = true;
      portENTER_CRITICAL(&statsMux);
      stats.ackTimeouts++;
      portEXIT_CRITICAL(&statsMux);
      Serial.printf("[WS][WARN] render_ack_timeout socket=%d outstanding=%lu "
                    "queued=%u last_ack_seq=%lu\n",
                    taskSocket, (unsigned long)outstanding(), qCount,
                    (unsigned long)lastAckProcessed);
      logEventSilent("WARN", "render_ack_timeout outstanding=%lu",
                     (unsigned long)outstanding());
    }

    if (now - windowStart >= 1000) {
      const uint32_t fpsMilli =
          (uint32_t)(windowFrames * 1000000.0 / (now - windowStart));
      const uint32_t captureFpsMilli =
          (uint32_t)(windowCaptured * 1000000.0 / (now - windowStart));
      portENTER_CRITICAL(&statsMux);
      stats.fpsMilli = fpsMilli;
      stats.captureFpsMilli = captureFpsMilli;
      portEXIT_CRITICAL(&statsMux);

      if (cfg.metricLogging) {
        uint32_t snapDropped, snapSendErr, snapNoMem;
        portENTER_CRITICAL(&statsMux);
        snapDropped = stats.droppedFrames;
        snapSendErr = stats.sendErrors;
        snapNoMem = stats.sendNoMemErrors;
        portEXIT_CRITICAL(&statsMux);

        MetricSample &s = metricBuf[metricCount++];
        s.captured = windowCaptured;
        s.sent = windowFrames;
        s.pending = outstanding();
        s.queued = qCount;
        s.dropped = snapDropped - lastSnapDropped;
        s.sendErr = snapSendErr - lastSnapSendErr;
        s.noMem = snapNoMem - lastSnapNoMem;
        s.heapKb = ESP.getFreeHeap() / 1024;
        s.largestInternalKb =
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024;
        s.psramKb = ESP.getFreePsram() / 1024;
        s.rssi = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;

        lastSnapDropped = snapDropped;
        lastSnapSendErr = snapSendErr;
        lastSnapNoMem = snapNoMem;

        if (metricCount >= cfg.metricBatch) {
          Serial.printf("[METRIC] t=%lu-%lus n=%u\n",
                        (unsigned long)(metricStartMs / 1000),
                        (unsigned long)(now / 1000), metricCount);
          Serial.print("  sent_fps : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s", (unsigned long)metricBuf[i].sent,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  captured : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s", (unsigned long)metricBuf[i].captured,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  pending  : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s", (unsigned long)metricBuf[i].pending,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  queued   : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s", (unsigned long)metricBuf[i].queued,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  dropped  : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s", (unsigned long)metricBuf[i].dropped,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  send_err : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s", (unsigned long)metricBuf[i].sendErr,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  no_mem   : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s", (unsigned long)metricBuf[i].noMem,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  heap_kb  : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s", (unsigned long)metricBuf[i].heapKb,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  largest_kb: ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s",
                          (unsigned long)metricBuf[i].largestInternalKb,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  psram_kb : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%lu%s", (unsigned long)metricBuf[i].psramKb,
                          i + 1 < metricCount ? ", " : "\n");
          Serial.print("  rssi     : ");
          for (uint8_t i = 0; i < metricCount; i++)
            Serial.printf("%d%s", metricBuf[i].rssi,
                          i + 1 < metricCount ? ", " : "\n");
          metricCount = 0;
          metricStartMs = now;
        }
      }

      windowFrames = 0;
      windowCaptured = 0;
      windowStart = now;
    }

    if (detailedLogging) {
      Serial.printf("[FRAME] capture_ms=%lu bytes=%u capture_us=%lu "
                    "sent_seq=%lu outstanding=%lu app_queue=%u\n",
                    captureMs, (unsigned)jpegLen, (unsigned long)captureUs,
                    (unsigned long)lastSentSeq, (unsigned long)outstanding(),
                    qCount);
    }

    const uint32_t framePeriod = 1000 / max((int)cfg.fps, 1);
    const uint32_t spent =
        (uint32_t)((esp_timer_get_time() - captureStart) / 1000);
    if (spent < framePeriod)
      vTaskDelay(pdMS_TO_TICKS(framePeriod - spent));
  }

  for (uint8_t i = 0; i < STREAM_QUEUE_MAX; ++i) {
    if (queue[i].data)
      free(queue[i].data);
  }
  portENTER_CRITICAL(&statsMux);
  stats.pendingFrames = 0;
  stats.queuedFrames = 0;
  portEXIT_CRITICAL(&statsMux);
  Serial.printf(
      "[WS] stream_task_stop socket=%d active=%d sent=%lu errors=%lu\n",
      taskSocket, activeSocket, (unsigned long)lastSentSeq,
      (unsigned long)totalErrors);
  streamTask = nullptr;
  if (activeSocket >= 0 && activeSocket != taskSocket &&
      streamTask == nullptr) {
    BaseType_t restartOk = xTaskCreatePinnedToCore(
        streamTaskFn, "camera_stream", 6144, nullptr, 2, &streamTask, 1);
    if (restartOk != pdPASS) {
      streamTask = nullptr;
      logEventSilent("ERROR", "replacement_stream_task_create_failed");
    }
  }
  vTaskDelete(nullptr);
}

// Nagle would hold the tail of a JPEG back until the next ACK lands, which shows
// up as jitter on a 60 FPS stream, and a blocking send with no timeout can park
// the stream task for seconds when a phone walks out of range.
static void tuneSocket(PsychicClient *client) {
  if (!client)
    return;
  const int sockfd = client->socket();
  if (sockfd < 0)
    return;
  int nodelay = 1;
  setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
  struct timeval sendTimeout{2, 0};
  setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout,
             sizeof(sendTimeout));
}

static void setupRoutes() {
  httpServer.on("/api/config", HTTP_GET, apiConfigGet);
  httpServer.on("/api/config", HTTP_POST, apiConfigPost);
  httpServer.on("/api/preset", HTTP_POST, apiPreset);
  httpServer.on("/api/flash", HTTP_POST, apiFlash);
  httpServer.on("/api/status", HTTP_GET, apiStatus);
  httpServer.on("/api/wifi/scan", HTTP_GET, apiWifiScan);
  httpServer.on("/api/wifi/connect", HTTP_POST, apiWifiConnect);
  httpServer.on("/api/logging", HTTP_POST, apiLogging);
  httpServer.on("/api/metrics", HTTP_POST, apiMetrics);
  httpServer.on("/api/reboot", HTTP_POST, apiReboot);
  httpServer.on("/api/factory-reset", HTTP_POST, apiFactoryReset);
  httpServer.on("/api/camera/defaults", HTTP_POST, apiCameraDefaults);
  httpServer.on("/api/logs", HTTP_GET, apiLogs);
  httpServer.on("/api/logs/clear", HTTP_POST, apiLogsClear);

  wsHandler.onOpen([](PsychicWebSocketClient *client) {
    int socket = client->socket();
    activeSocket = socket;
    portENTER_CRITICAL(&streamMux);
    wsAckSeq = 0;
    wsLastSentSeq = 0;
    wsAckAtMs = millis();
    portEXIT_CRITICAL(&streamMux);
    logEvent("INFO", "ws_open socket=%d", socket);
    if (streamTask == nullptr) {
      BaseType_t ok = xTaskCreatePinnedToCore(streamTaskFn, "camera_stream",
                                              6144, nullptr, 2, &streamTask, 1);
      if (ok != pdPASS) {
        streamTask = nullptr;
        logEvent("ERROR", "stream_task_create_failed");
      }
    }
  });
  wsHandler.onFrame([](PsychicWebSocketRequest *request,
                       httpd_ws_frame_t *frame) -> esp_err_t {
    if (!request || !request->client() ||
        request->client()->socket() != activeSocket)
      return ESP_OK;
    if (!frame || frame->type != HTTPD_WS_TYPE_TEXT || !frame->payload ||
        frame->len == 0)
      return ESP_OK;
    DynamicJsonDocument message(128);
    if (deserializeJson(message, frame->payload, frame->len))
      return ESP_OK;
    const char *messageType = message["type"] | "";
    if (strcmp(messageType, "ack") == 0) {
      const uint32_t seq = message["seq"] | 0;
      portENTER_CRITICAL(&streamMux);
      if (seq > wsAckSeq && seq <= wsLastSentSeq) {
        wsAckSeq = seq;
        wsAckAtMs = millis();
      }
      portEXIT_CRITICAL(&streamMux);
    } else if (strcmp(messageType, "sync") == 0) {
      DynamicJsonDocument reply(128);
      reply["type"] = "sync";
      reply["clientT0"] = message["clientT0"] | 0.0;
      reply["deviceMs"] = millis();
      String payload;
      serializeJson(reply, payload);
      request->client()->sendMessage(
          HTTPD_WS_TYPE_TEXT,
          reinterpret_cast<const uint8_t *>(payload.c_str()), payload.length());
    }
    return ESP_OK;
  });
  wsHandler.onClose([](PsychicWebSocketClient *client) {
    int socket = client->socket();
    logEvent("INFO", "ws_close socket=%d", socket);
    if (activeSocket == socket)
      activeSocket = -1;
  });
  wsServer.on("/ws", &wsHandler);
}

void setup() {
  Serial.begin(115200);
  delay(500);
  bootId = esp_random();
  if (bootId == 0)
    bootId = 1;
  Serial.println("\n=== ECHO CAM ===");
  logEvent("INFO", "boot chip=%s rev=%u cpu=%uMHz psram=%d flash=%u",
           ESP.getChipModel(), ESP.getChipRevision(), ESP.getCpuFreqMHz(),
           psramFound(), ESP.getFlashChipSize());
  loadConfig();
  Serial.printf(
      "[CFG] loaded fps=%u quality=%u resolution=%s bootMode=%s savedSSID=%s\n",
      cfg.fps, cfg.quality, resolutionName(cfg.resolution),
      cfg.bootAP ? "AP" : "STA", cfg.wifiSsid.length() == 0 ? "none" : "yes");
  initStatusLed();
  initFlashLed();
  if (!startCamera()) {
    logEvent("ERROR", "camera_init_fatal; halting");
    while (true)
      delay(1000);
  }

  bool staOk = false;
  if (!cfg.bootAP)
    staOk = startSTA();
  if (!staOk)
    startAP();
  startMDNS();

  httpServer.config.server_port = 80;
  httpServer.config.ctrl_port = 32768;
  wsServer.config.server_port = 81;
  wsServer.config.ctrl_port = 32769;
  setupRoutes();
  initSvelteStaticFiles(&httpServer);
  httpServer.onOpen(tuneSocket);
  wsServer.onOpen(tuneSocket);
  httpServer.begin();
  wsServer.begin();
  Serial.printf(
      "[BOOT] HTTP ready port=80 WS ready port=81 ui=http://%s.local ip=%s\n",
      MDNS_NAME,
      WiFi.getMode() == WIFI_AP ? WiFi.softAPIP().toString().c_str()
                                : WiFi.localIP().toString().c_str());
  logEvent("INFO", "ready http://%s.local", MDNS_NAME);
}

void loop() {
  if (wifiConnectRequested) {
    wifiConnectRequested = false;
    logEvent("INFO", "wifi_async_connect ssid=%s", pendingSsid.c_str());
    cfg.wifiSsid = pendingSsid;
    cfg.wifiPass = pendingPass;
    WiFi.mode(WIFI_AP_STA);
    WiFi.setSleep(false);
    WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());
    uint32_t started = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - started < 15000)
      delay(100);
    if (WiFi.status() == WL_CONNECTED) {
      logEvent("INFO", "wifi_async_connect_ok ip=%s rssi=%d",
               WiFi.localIP().toString().c_str(), WiFi.RSSI());
      WiFi.softAPdisconnect(true);
      WiFi.mode(WIFI_STA);
      cfg.bootAP = false;
      saveConfig();
      startMDNS();
    } else {
      logEvent("ERROR", "wifi_async_connect_failed status=%d",
               (int)WiFi.status());
      WiFi.mode(WIFI_AP);
      WiFi.softAP(AP_SSID, AP_PASS);
    }
    pendingPass = "";
  }
  if (rebootRequested) {
    logEvent("WARN", "reboot_requested factory=%d",
             factoryResetRequested ? 1 : 0);
    if (streamTask != nullptr) {
      activeSocket = -1;
      uint32_t s = millis();
      while (streamTask != nullptr && millis() - s < 3000)
        delay(10);
    }
    if (factoryResetRequested) {
      logEvent("WARN", "factory_reset clearing_prefs");
      prefs.clear();
    }
    delay(200);
    ESP.restart();
  }
  delay(20);
}
