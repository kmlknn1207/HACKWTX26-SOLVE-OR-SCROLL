/*
 * attention_buzzer.ino
 * ---------------------------------------------------------------------------
 * Freenove ESP32-S3 WROOM (CAM) + buzzer.
 *
 * Port of src/gaze/useAttentionDetector.ts to run fully on the ESP32-S3:
 *   - The camera watches your face.
 *   - If there is no face, or your head is turned away / tilted too far
 *     up or down, a "not attentive" timer starts.
 *   - After SOFT_MS  -> WARNING     (one short low chirp)
 *   - After HARD_MS  -> DISTRACTED  (beeps until you look back)
 *
 * Differences from the browser version:
 *   MediaPipe FaceLandmarker (478 landmarks + blendshapes) is far too big
 *   for a microcontroller. Instead this uses Espressif's on-chip face
 *   detector (ESP-DL, MSR01 + MNP01), which gives a face box and 5 keypoints
 *   (both eyes, nose, both mouth corners). From those we estimate head
 *   yaw/pitch. Eye-gaze direction and blink detection are NOT available
 *   with only 5 keypoints, so this tracks "is your face pointed at the
 *   screen", which is the strongest signal anyway.
 *
 * Arduino IDE settings (Tools menu):
 *   Board:            ESP32S3 Dev Module
 *   ESP32 core:       2.0.x  (e.g. 2.0.17)  <-- core 3.x removed the face detector
 *   PSRAM:            OPI PSRAM
 *   Flash Size:       8MB (64Mb)
 *   Partition Scheme: Huge APP (3MB No OTA/1MB SPIFFS)
 *   USB CDC On Boot:  Enabled (so Serial prints over the USB port)
 * ---------------------------------------------------------------------------
 */

#include <Arduino.h>
#include "esp_camera.h"
#include "sdkconfig.h"

#if ESP_ARDUINO_VERSION_MAJOR >= 3
#error "ESP32 core 3.x removed the face detector. Install ESP32 Arduino core 2.0.17 (Boards Manager)."
#endif
#if !CONFIG_IDF_TARGET_ESP32S3
#error "Select Tools > Board > ESP32S3 Dev Module."
#endif
#ifndef BOARD_HAS_PSRAM
#error "Face detection needs PSRAM. Set Tools > PSRAM > OPI PSRAM."
#endif

#include <WiFi.h>
#include "esp_http_server.h"
#include "img_converters.h"
#include "fb_gfx.h"
#include <list>
#include <vector>
#include "human_face_detect_msr01.hpp"
#include "human_face_detect_mnp01.hpp"

// ===========================================================================
// BUZZER OUTPUT PIN  -- PLACEHOLDER, SET THIS BEFORE USE
// ---------------------------------------------------------------------------
// Do NOT use a camera pin (4-13, 15-18) or 19/20 (USB), 35-37 (PSRAM),
// 43/44 (UART). Good free choices on the Freenove board: 14, 21, 47, 1.
// Leave it at -1 to run silently (state is still printed to Serial).
// ===========================================================================
#define BUZZER_PIN 14

// Buzzer type:
//   1 = PASSIVE buzzer (no sticker / visible circuit board underneath; needs
//       a tone signal -- lets us use different pitches)
//   0 = ACTIVE buzzer (usually has a sticker on top; beeps by itself when
//       powered -- just switched on/off, one fixed pitch)
#define BUZZER_PASSIVE 1

// Pitches (passive buzzer only)
static const uint32_t TONE_ALERT = 2700;  // distracted beeping (loudest near 2.7 kHz)
static const uint32_t TONE_WARN  = 1500;  // warning chirp
static const uint32_t TONE_INFO  = 2000;  // boot / calibration beeps

// ===========================================================================
// LIVE CAMERA VIEW (Wi-Fi)
// ---------------------------------------------------------------------------
// Put your Wi-Fi name/password here (2.4 GHz only). The board prints its
// address in Serial Monitor -- open it in a browser to watch the camera.
// Leave WIFI_SSID empty ("") and the board makes its own hotspot instead:
// join AP_SSID on your phone/laptop and open http://192.168.4.1/
// ===========================================================================
#define WIFI_SSID     ""
#define WIFI_PASSWORD ""
#define AP_SSID       "AttentionCam"
#define AP_PASSWORD   "lookatme123"   // at least 8 characters

// ---------------------------------------------------------------------------
// Tunables (same timing as the web version)
// ---------------------------------------------------------------------------
static const uint32_t SOFT_MS = 800;    // not-attentive this long -> WARNING
static const uint32_t HARD_MS = 2500;   // not-attentive this long -> DISTRACTED

// Head-pose limits, measured relative to your calibrated "looking at the
// screen" pose. Ratios are normalised by face size so distance doesn't matter.
static const float YAW_LIMIT   = 0.30f; // nose sideways offset / eye distance
static const float PITCH_LIMIT = 0.22f; // change in nose height ratio (up/down)

// Face must be missing for this many frames in a row before we count it as
// "no face" (the detector occasionally drops a single frame).
static const int   NO_FACE_FRAMES = 2;

// Calibration: at boot, look at your screen normally for this long.
static const uint32_t CALIBRATION_MS = 3000;

// Distracted beep pattern
static const uint32_t BEEP_ON_MS   = 250;
static const uint32_t BEEP_OFF_MS  = 250;
static const uint32_t WARN_CHIRP_MS = 120;

// ---------------------------------------------------------------------------
// Freenove ESP32-S3 WROOM camera pins (same as CAMERA_MODEL_ESP32S3_EYE)
// ---------------------------------------------------------------------------
#define PWDN_GPIO_NUM  -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM  15
#define SIOD_GPIO_NUM   4
#define SIOC_GPIO_NUM   5
#define Y9_GPIO_NUM    16
#define Y8_GPIO_NUM    17
#define Y7_GPIO_NUM    18
#define Y6_GPIO_NUM    12
#define Y5_GPIO_NUM    10
#define Y4_GPIO_NUM     8
#define Y3_GPIO_NUM     9
#define Y2_GPIO_NUM    11
#define VSYNC_GPIO_NUM  6
#define HREF_GPIO_NUM   7
#define PCLK_GPIO_NUM  13

// ---------------------------------------------------------------------------
// Face detector (two-stage: MSR01 finds faces, MNP01 refines + keypoints)
// ---------------------------------------------------------------------------
static HumanFaceDetectMSR01 detectStage1(0.1F, 0.5F, 10, 0.2F);
static HumanFaceDetectMNP01 detectStage2(0.5F, 0.3F, 5);

// ---------------------------------------------------------------------------
// Attention state
// ---------------------------------------------------------------------------
enum AttentionState { CALIBRATING, ATTENTIVE, WARNING, DISTRACTED };
static AttentionState state = CALIBRATING;

static const char *stateName(AttentionState s) {
  switch (s) {
    case CALIBRATING: return "CALIBRATING";
    case ATTENTIVE:   return "ATTENTIVE";
    case WARNING:     return "WARNING";
    case DISTRACTED:  return "DISTRACTED";
  }
  return "?";
}

static uint32_t notAttentiveSince = 0;   // 0 = currently attentive
static int      missedFaceFrames  = 0;

// Calibration baseline
static float    baseYaw = 0.0f, basePitch = 0.0f;
static float    calYawSum = 0.0f, calPitchSum = 0.0f;
static int      calSamples = 0;
static uint32_t calStart = 0;

// ---------------------------------------------------------------------------
// Buzzer (non-blocking)
// ---------------------------------------------------------------------------
#if BUZZER_PIN >= 0 && BUZZER_PASSIVE && ESP_ARDUINO_VERSION_MAJOR < 3
static const int BUZZER_LEDC_CH = 4;   // channel 0 is used by the camera XCLK
#endif

static uint32_t currentFreq = 0;

// freq = 0 -> silent. For an active buzzer any non-zero freq just means "on".
static void buzzerTone(uint32_t freq) {
  if (freq == currentFreq) return;
  currentFreq = freq;
#if BUZZER_PIN >= 0
  #if BUZZER_PASSIVE
    #if ESP_ARDUINO_VERSION_MAJOR >= 3
      ledcWriteTone(BUZZER_PIN, freq);
    #else
      ledcWriteTone(BUZZER_LEDC_CH, freq);
    #endif
  #else
    digitalWrite(BUZZER_PIN, freq ? HIGH : LOW);
  #endif
#endif
}

static void beep(uint32_t freq, uint32_t ms) {   // blocking, setup only
  buzzerTone(freq); delay(ms); buzzerTone(0);
}

static void buzzerSetup() {
#if BUZZER_PIN >= 0
  #if BUZZER_PASSIVE
    #if ESP_ARDUINO_VERSION_MAJOR >= 3
      ledcAttach(BUZZER_PIN, 2000, 8);
    #else
      ledcSetup(BUZZER_LEDC_CH, 2000, 8);
      ledcAttachPin(BUZZER_PIN, BUZZER_LEDC_CH);
    #endif
  #else
    pinMode(BUZZER_PIN, OUTPUT);
  #endif
  currentFreq = 1;   // force the first write
  buzzerTone(0);
#else
  Serial.println("[buzzer] BUZZER_PIN is still the placeholder (-1); buzzer disabled.");
#endif
}

static uint32_t warnChirpUntil = 0;

// Called every loop; drives the buzzer from the current state.
static void buzzerUpdate(uint32_t now) {
  if (state == DISTRACTED) {
    uint32_t phase = (now - notAttentiveSince) % (BEEP_ON_MS + BEEP_OFF_MS);
    buzzerTone(phase < BEEP_ON_MS ? TONE_ALERT : 0);
  } else if (now < warnChirpUntil) {
    buzzerTone(TONE_WARN);
  } else {
    buzzerTone(0);
  }
}

// ---------------------------------------------------------------------------
// Camera
// ---------------------------------------------------------------------------
static bool cameraSetup() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk  = XCLK_GPIO_NUM;
  config.pin_pclk  = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href  = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn  = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_RGB565;   // detector needs raw RGB565
  config.frame_size   = FRAMESIZE_QVGA;     // 320x240: good speed/accuracy
  config.jpeg_quality = 12;
  config.fb_count     = 2;
  config.fb_location  = CAMERA_FB_IN_PSRAM;
  config.grab_mode    = CAMERA_GRAB_LATEST; // always analyse the newest frame

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("[cam] init failed: 0x%x\n", err);
    return false;
  }

  sensor_t *s = esp_camera_sensor_get();
  s->set_vflip(s, 1);    // Freenove S3 cam is mounted upside down
  s->set_hmirror(s, 0);
  return true;
}

// ---------------------------------------------------------------------------
// Pose estimate from the 5 keypoints
//   keypoint layout: [lEyeX,lEyeY, mouthLX,mouthLY, noseX,noseY,
//                     rEyeX,rEyeY, mouthRX,mouthRY]
// yaw   ~ how far the nose is left/right of the eye midpoint (÷ eye distance)
// pitch ~ where the nose sits between the eyes (0) and the mouth (1)
// ---------------------------------------------------------------------------
static bool estimatePose(const std::vector<int> &kp, float &yaw, float &pitch) {
  if (kp.size() != 10) return false;

  float lEx = kp[0], lEy = kp[1];
  float mLx = kp[2], mLy = kp[3];
  float nX  = kp[4], nY  = kp[5];
  float rEx = kp[6], rEy = kp[7];
  float mRx = kp[8], mRy = kp[9];

  float eyeMidX   = (lEx + rEx) * 0.5f;
  float eyeMidY   = (lEy + rEy) * 0.5f;
  float mouthMidY = (mLy + mRy) * 0.5f;
  (void)mLx; (void)mRx;

  float eyeDist = sqrtf((rEx - lEx) * (rEx - lEx) + (rEy - lEy) * (rEy - lEy));
  float faceH   = mouthMidY - eyeMidY;
  if (eyeDist < 4.0f || faceH < 4.0f) return false;

  yaw   = (nX - eyeMidX) / eyeDist;
  pitch = (nY - eyeMidY) / faceH;
  return true;
}

// ---------------------------------------------------------------------------
// State machine (mirrors useAttentionDetector.ts)
// ---------------------------------------------------------------------------
static void setState(AttentionState next, uint32_t now) {
  if (next == state) return;
  if (next == WARNING) warnChirpUntil = now + WARN_CHIRP_MS;
  state = next;
  Serial.printf("[attention] -> %s\n", stateName(state));
}

static void updateAttention(bool notAttentive, uint32_t now) {
  if (notAttentive) {
    if (notAttentiveSince == 0) notAttentiveSince = now ? now : 1;
  } else {
    notAttentiveSince = 0;
  }

  uint32_t duration = notAttentiveSince ? now - notAttentiveSince : 0;
  AttentionState next;
  if (!notAttentive || duration < SOFT_MS) next = ATTENTIVE;
  else if (duration < HARD_MS)            next = WARNING;
  else                                    next = DISTRACTED;
  setState(next, now);
}

// ---------------------------------------------------------------------------
// Live camera view over Wi-Fi
//   http://<board-ip>/        -> page with the video + status
//   http://<board-ip>:81/stream -> raw MJPEG stream
// The main loop draws the face box/keypoints + state onto the frame, JPEG
// encodes it, and hands it to the web server. Encoding only happens while
// someone is watching, so detection runs at full speed otherwise.
// ---------------------------------------------------------------------------
static float lastYaw = 0, lastPitch = 0;

static SemaphoreHandle_t jpgLock = nullptr;
static uint8_t  *latestJpg = nullptr;
static size_t    latestLen = 0;
static uint32_t  latestId  = 0;
static volatile int viewerClients = 0;

static uint32_t rgb565Color(uint32_t rgb) {     // 0x00BBGGRR -> RGB565 (as CameraWebServer)
  return ((rgb >> 16) & 0x001F) | ((rgb >> 3) & 0x07E0) | ((rgb << 8) & 0xF800);
}

static void drawOverlay(camera_fb_t *fb, const dl::detect::result_t *face) {
  fb_data_t g;
  g.width = fb->width; g.height = fb->height; g.data = fb->buf;
  g.bytes_per_pixel = 2; g.format = FB_RGB565;

  uint32_t col;
  switch (state) {
    case ATTENTIVE:  col = rgb565Color(0x0000FF00); break;  // green
    case WARNING:    col = rgb565Color(0x0000FFFF); break;  // yellow
    case DISTRACTED: col = rgb565Color(0x000000FF); break;  // red
    default:         col = rgb565Color(0x00FF8000); break;  // blue (calibrating)
  }

  if (face) {
    int x = face->box[0], y = face->box[1];
    int w = face->box[2] - x + 1, h = face->box[3] - y + 1;
    if (x < 0) x = 0; if (y < 0) y = 0;
    if (x + w > (int)fb->width)  w = fb->width - x;
    if (y + h > (int)fb->height) h = fb->height - y;
    fb_gfx_drawFastHLine(&g, x, y, w, col);
    fb_gfx_drawFastHLine(&g, x, y + h - 1, w, col);
    fb_gfx_drawFastVLine(&g, x, y, h, col);
    fb_gfx_drawFastVLine(&g, x + w - 1, y, h, col);
    const std::vector<int> &kp = face->keypoint;
    for (size_t i = 0; i + 1 < kp.size(); i += 2) {
      int px = kp[i], py = kp[i + 1];
      if (px >= 1 && py >= 1 && px < (int)fb->width - 2 && py < (int)fb->height - 2)
        fb_gfx_fillRect(&g, px - 1, py - 1, 3, 3, col);
    }
  }

  char line[48];
  fb_gfx_fillRect(&g, 0, 0, fb->width, 20, rgb565Color(0));
  if (state == CALIBRATING) snprintf(line, sizeof line, "CALIBRATING - look at screen");
  else if (face)            snprintf(line, sizeof line, "%s y%+.2f p%+.2f", stateName(state), lastYaw, lastPitch);
  else                      snprintf(line, sizeof line, "%s  (no face)", stateName(state));
  fb_gfx_print(&g, 4, 2, col, line);
}

static void publishFrame(camera_fb_t *fb, const dl::detect::result_t *face) {
  drawOverlay(fb, face);
  uint8_t *jpg = nullptr; size_t len = 0;
  if (!frame2jpg(fb, 70, &jpg, &len)) return;
  xSemaphoreTake(jpgLock, portMAX_DELAY);
  free(latestJpg);
  latestJpg = jpg; latestLen = len; latestId++;
  xSemaphoreGive(jpgLock);
}

#define PART_BOUNDARY "frame"
static const char *STREAM_CT   = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char *STREAM_SEP  = "\r\n--" PART_BOUNDARY "\r\n";
static const char *STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

static esp_err_t streamHandler(httpd_req_t *req) {
  httpd_resp_set_type(req, STREAM_CT);
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  viewerClients++;
  uint32_t seen = 0;
  uint8_t *buf = nullptr; size_t cap = 0;
  esp_err_t res = ESP_OK;

  while (res == ESP_OK) {
    size_t len = 0;
    xSemaphoreTake(jpgLock, portMAX_DELAY);
    if (latestId != seen && latestJpg) {
      if (latestLen > cap) { free(buf); cap = latestLen + 4096; buf = (uint8_t *)ps_malloc(cap); }
      if (buf) { memcpy(buf, latestJpg, latestLen); len = latestLen; seen = latestId; }
    }
    xSemaphoreGive(jpgLock);

    if (!len) { vTaskDelay(pdMS_TO_TICKS(15)); continue; }

    char hdr[64];
    size_t hlen = snprintf(hdr, sizeof hdr, STREAM_PART, (unsigned)len);
    res = httpd_resp_send_chunk(req, STREAM_SEP, strlen(STREAM_SEP));
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, hdr, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)buf, len);
  }

  free(buf);
  viewerClients--;
  return res;
}

static const char INDEX_HTML[] PROGMEM = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Attention Cam</title>
<style>body{margin:0;background:#111;color:#eee;font-family:system-ui,sans-serif;text-align:center}
img{width:100%;max-width:640px;image-rendering:pixelated;margin-top:12px;border-radius:8px}
p{color:#999;font-size:14px}</style></head>
<body><h2>Attention Cam</h2><img id="v"><p>Green = attentive, yellow = warning, red = distracted.</p>
<script>document.getElementById('v').src=location.protocol+'//'+location.hostname+':81/stream';</script>
</body></html>)HTML";

static esp_err_t indexHandler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, INDEX_HTML, strlen(INDEX_HTML));
}

static void viewerStart() {
  jpgLock = xSemaphoreCreateMutex();

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = 80;
  cfg.ctrl_port   = 32768;
  httpd_handle_t pageServer = nullptr;
  if (httpd_start(&pageServer, &cfg) == ESP_OK) {
    httpd_uri_t u = { "/", HTTP_GET, indexHandler, nullptr };
    httpd_register_uri_handler(pageServer, &u);
  }

  cfg.server_port = 81;
  cfg.ctrl_port   = 32769;
  httpd_handle_t streamServer = nullptr;
  if (httpd_start(&streamServer, &cfg) == ESP_OK) {
    httpd_uri_t u = { "/stream", HTTP_GET, streamHandler, nullptr };
    httpd_register_uri_handler(streamServer, &u);
  }
}

static void wifiSetup() {
  bool joined = false;
  if (strlen(WIFI_SSID) > 0) {
    Serial.printf("[wifi] connecting to %s", WIFI_SSID);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) { delay(250); Serial.print('.'); }
    Serial.println();
    joined = WiFi.status() == WL_CONNECTED;
  }

  if (joined) {
    Serial.printf("[wifi] connected. Camera view: http://%s/\n", WiFi.localIP().toString().c_str());
  } else {
    if (strlen(WIFI_SSID) > 0) Serial.println("[wifi] couldn't join, starting own hotspot instead");
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASSWORD);
    Serial.printf("[wifi] join Wi-Fi \"%s\" (password \"%s\"), then open http://%s/\n",
                  AP_SSID, AP_PASSWORD, WiFi.softAPIP().toString().c_str());
  }
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== Attention Buzzer (ESP32-S3) ===");

  if (!psramFound()) {
    Serial.println("[err] No PSRAM. Set Tools > PSRAM > OPI PSRAM.");
  }

  buzzerSetup();

  if (!cameraSetup()) {
    // Signal the error: 3 long low beeps, then halt.
    for (int i = 0; i < 3; i++) { beep(TONE_WARN, 500); delay(300); }
    while (true) delay(1000);
  }

  // Two short beeps = "look at your screen, calibrating now"
  for (int i = 0; i < 2; i++) { beep(TONE_INFO, 100); delay(120); }
  Serial.println("[cal] Look at your screen normally for 3 seconds...");
  wifiSetup();
  viewerStart();

  calStart = millis();
}

static void processAttention(bool haveFace, float yaw, float pitch, uint32_t now);

void loop() {
  uint32_t now = millis();

  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("[cam] frame grab failed");
    buzzerUpdate(now);
    delay(10);
    return;
  }

  // ---- Run face detection --------------------------------------------------
  std::list<dl::detect::result_t> &candidates =
      detectStage1.infer((uint16_t *)fb->buf, {(int)fb->height, (int)fb->width, 3});
  std::list<dl::detect::result_t> &faces =
      detectStage2.infer((uint16_t *)fb->buf, {(int)fb->height, (int)fb->width, 3}, candidates);

  bool haveFace = false;
  float yaw = 0, pitch = 0;
  const dl::detect::result_t *best = nullptr;

  if (!faces.empty()) {
    // Use the biggest face (closest person = the user).
    int bestArea = -1;
    for (auto &f : faces) {
      int area = (f.box[2] - f.box[0]) * (f.box[3] - f.box[1]);
      if (area > bestArea) { bestArea = area; best = &f; }
    }
    haveFace = best && estimatePose(best->keypoint, yaw, pitch);
  }

  now = millis();
  processAttention(haveFace, yaw, pitch, now);
  buzzerUpdate(now);

  // ---- Live view (only does work while a browser is watching) --------------
  if (viewerClients > 0) publishFrame(fb, haveFace ? best : nullptr);

  esp_camera_fb_return(fb);
}

// ---------------------------------------------------------------------------
static void processAttention(bool haveFace, float yaw, float pitch, uint32_t now) {
  // ---- Calibration ---------------------------------------------------------
  if (state == CALIBRATING) {
    if (haveFace) {
      calYawSum += yaw; calPitchSum += pitch; calSamples++;
    }
    if (now - calStart >= CALIBRATION_MS) {
      if (calSamples >= 3) {
        baseYaw   = calYawSum / calSamples;
        basePitch = calPitchSum / calSamples;
        Serial.printf("[cal] done: baseYaw=%.2f basePitch=%.2f (%d samples)\n",
                      baseYaw, basePitch, calSamples);
        beep(TONE_INFO, 300);   // one longer beep = ready
        state = ATTENTIVE;
      } else {
        Serial.println("[cal] No face seen, retrying. Make sure the camera can see you.");
        calYawSum = calPitchSum = 0; calSamples = 0; calStart = now;
      }
    }
    return;
  }

  // ---- Decide if attentive -------------------------------------------------
  bool notAttentive;
  if (haveFace) {
    missedFaceFrames = 0;
    float dYaw   = yaw - baseYaw;
    float dPitch = pitch - basePitch;
    notAttentive = fabsf(dYaw) > YAW_LIMIT || fabsf(dPitch) > PITCH_LIMIT;
    lastYaw = dYaw; lastPitch = dPitch;

    static uint32_t lastLog = 0;
    if (now - lastLog > 500) {
      lastLog = now;
      Serial.printf("yaw=%+.2f pitch=%+.2f  %s\n", dYaw, dPitch, stateName(state));
    }
  } else {
    missedFaceFrames++;
    notAttentive = missedFaceFrames >= NO_FACE_FRAMES;
  }

  updateAttention(notAttentive, now);
}
