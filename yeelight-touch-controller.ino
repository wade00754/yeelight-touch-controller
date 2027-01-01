/*
  ESP32-S3-Touch-LCD-1.28 Yeelight LAN Controller

  Controls a physical light on the local network using the Yeelight LAN Control protocol.
  Tap anywhere to toggle power; swipe up or down anywhere to adjust brightness.
*/

#include <Arduino.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <lvgl.h>

#include <algorithm>

#include "BatteryMonitor.h"
#include "CST816S.h"
#include "secrets.h"

namespace {

constexpr uint16_t kScreenWidth = 240;
constexpr uint16_t kScreenHeight = 240;
constexpr uint32_t kLvglTickPeriodMs = 2;
constexpr uint8_t kTouchIrqPin = 5;
constexpr uint8_t kTouchResetPin = 13;
constexpr uint8_t kBatteryAdcPin = 1;
constexpr uint32_t kBatteryDividerRatio = 3;  // 200K / 100K from the battery to GPIO1.
constexpr uint8_t kDisplaySleepInCommand = 0x10;
constexpr uint8_t kDisplaySleepOutCommand = 0x11;
constexpr uint8_t kDisplayOffCommand = 0x28;
constexpr uint8_t kDisplayOnCommand = 0x29;
constexpr uint32_t kWifiConnectTimeoutMs = 10000;
constexpr uint32_t kWifiReconnectIntervalMs = 5000;
constexpr uint32_t kLightReconnectIntervalMs = 1500;
constexpr int32_t kLightConnectTimeoutMs = 300;
constexpr int32_t kPatientLightConnectTimeoutMs = 1000;  // Used when no touch input is waiting.
constexpr uint32_t kLightSyncRetryIntervalMs = 2000;
constexpr uint32_t kIdleLightSyncRetryIntervalMs = 30000;
constexpr uint32_t kBrightnessCommandIntervalMs = 100;

// Power saving. 0 disables idle deep sleep so every tap responds immediately.
// For example, 10UL * 60UL * 1000UL sleeps after 10 minutes but adds several seconds to the next tap.
constexpr uint32_t kDeepSleepTimeoutMs = 0;
constexpr uint32_t kActiveCpuMhz = 240;
constexpr uint32_t kIdleCpuMhz = 80;  // Lowest frequency supported while Wi-Fi is running.
constexpr uint32_t kIdleWifiReconnectIntervalMs = 30000;
constexpr uint64_t kCriticalRecheckUs = 5ULL * 60ULL * 1000000ULL;
constexpr uint32_t kBatterySampleIntervalMs = 1000;
constexpr int8_t kWeakWifiRssi = -75;
constexpr int16_t kBatteryFillWidth = 22;
constexpr uint8_t kLowBatteryPercent = 15;     // Shows the warning message.
constexpr uint8_t kYellowBatteryPercent = 30;  // The battery icon turns yellow below this.

struct LightState {
  bool power;
  uint8_t brightness;
};

TFT_eSPI display(kScreenWidth, kScreenHeight);
CST816S touch(6, 7, kTouchResetPin, kTouchIrqPin);  // SDA, SCL, RST, IRQ

lv_disp_draw_buf_t drawBuffer;
lv_color_t pixelBuffer[kScreenWidth * kScreenHeight / 10];
esp_timer_handle_t lvglTickTimer = nullptr;

LightState lightState{false, 50};
bool screenAwake = true;
uint32_t lastInteractionMs = 0;
WiFiClient lightClient;
uint32_t nextCommandId = 1;
uint32_t lastWifiReconnectAttemptMs = 0;
uint32_t lastLightConnectAttemptMs = 0;
uint32_t lastBrightnessCommandMs = 0;
uint32_t lastLightSyncAttemptMs = 0;
bool lightStateSynced = false;
bool powerCommandPending = false;
bool brightnessCommandPending = false;
BatteryMonitor battery;
uint32_t lastBatterySampleMs = 0;

// Retained during deep sleep.
RTC_DATA_ATTR bool savedLightPower = false;
RTC_DATA_ATTR uint8_t savedLightBrightness = 50;
RTC_DATA_ATTR bool batteryWasCritical = false;

lv_obj_t *brightnessFill = nullptr;
lv_obj_t *brightnessLabel = nullptr;
lv_obj_t *wifiLabel = nullptr;
lv_obj_t *batteryLabel = nullptr;
lv_obj_t *batteryIcon = nullptr;
lv_obj_t *batteryFill = nullptr;
lv_obj_t *warningLabel = nullptr;

struct TouchGestureState {
  bool active;
  bool verticalSwipe;
  int16_t startX;
  int16_t startY;
  uint8_t startBrightness;
};

TouchGestureState touchGesture{};

void setLightPower(bool power);
void setLightBrightness(uint8_t brightness);
void renderLightState();
void handleTouchEvent(int16_t x, int16_t y, uint8_t event);
void wakeScreen();
void renderStatus();
uint16_t readSteadyBatteryMillivolts();

void displayFlush(lv_disp_drv_t *displayDriver, const lv_area_t *area, lv_color_t *colorPixels) {
  const uint32_t width = area->x2 - area->x1 + 1;
  const uint32_t height = area->y2 - area->y1 + 1;

  display.startWrite();
  display.setAddrWindow(area->x1, area->y1, width, height);
  display.pushColors(reinterpret_cast<uint16_t *>(&colorPixels->full), width * height, true);
  display.endWrite();

  lv_disp_flush_ready(displayDriver);
}

void touchRead(lv_indev_drv_t *inputDriver, lv_indev_data_t *data) {
  (void)inputDriver;

  if (!touch.available()) {
    data->state = LV_INDEV_STATE_REL;
    return;
  }

  data->state = LV_INDEV_STATE_PR;
  data->point.x = constrain(touch.data.x, 0, static_cast<int>(kScreenWidth - 1));
  data->point.y = constrain(touch.data.y, 0, static_cast<int>(kScreenHeight - 1));

  const uint32_t now = millis();
  const bool wokeScreenThisEvent = !screenAwake;
  if (!screenAwake) {
    // The ESP32 and touch controller stay active; the first touch wakes the panel and starts the gesture.
    wakeScreen();
    touchGesture.active = false;
  }

  lastInteractionMs = now;

  // If the first event on wake is a release, treat it as a complete tap
  // so a quick tap both wakes the screen and toggles the light.
  if (wokeScreenThisEvent && touch.data.event == 1) {
    setLightPower(!lightState.power);
    renderLightState();
    touchGesture.active = false;
    data->state = LV_INDEV_STATE_REL;
    Serial.printf("[UI] Wake tap power: %s, brightness: %u%%\n",
                  lightState.power ? "ON" : "OFF",
                  lightState.brightness);
    return;
  }

  handleTouchEvent(data->point.x, data->point.y, touch.data.event);

  // CST816S: 0 = press, 1 = release, 2 = continued contact.
  if (touch.data.event == 1) {
    data->state = LV_INDEV_STATE_REL;
  }
}

void increaseLvglTick(void *argument) {
  (void)argument;
  lv_tick_inc(kLvglTickPeriodMs);
}

void setLightPower(bool power) {
  lightState.power = power;
  powerCommandPending = true;
}

void setLightBrightness(uint8_t brightness) {
  lightState.brightness = constrain(brightness, 1, 100);
  brightnessCommandPending = true;
}

bool ensureLightConnection(int32_t timeoutMs = kLightConnectTimeoutMs) {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  if (lightClient.connected()) {
    return true;
  }

  const uint32_t now = millis();
  if (lastLightConnectAttemptMs != 0 &&
      static_cast<uint32_t>(now - lastLightConnectAttemptMs) < kLightReconnectIntervalMs) {
    return false;
  }

  lastLightConnectAttemptMs = now;
  lightClient.stop();
  lightClient.setTimeout(200);
  if (!lightClient.connect(kLightIp, kYeelightPort, timeoutMs)) {
    Serial.printf("[LIGHT] Cannot connect to %s:%u\n", kLightIp.toString().c_str(), kYeelightPort);
    return false;
  }

  Serial.printf("[LIGHT] Connected to %s:%u\n", kLightIp.toString().c_str(), kYeelightPort);
  return true;
}

int32_t sendYeelightCommand(const char *method, const String &params) {
  if (!ensureLightConnection()) {
    return -1;
  }

  const uint32_t commandId = nextCommandId++;
  const String command = String("{\"id\":") + commandId +
                         ",\"method\":\"" + method +
                         "\",\"params\":" + params + "}\r\n";

  const size_t written = lightClient.print(command);
  if (written != command.length()) {
    Serial.printf("[LIGHT] Send failed: %s\n", method);
    lightClient.stop();
    return -1;
  }

  return static_cast<int32_t>(commandId);
}

void drainLightResponses() {
  while (lightClient.connected() && lightClient.available()) {
    const String response = lightClient.readStringUntil('\n');
    if (!response.isEmpty()) {
      Serial.printf("[LIGHT] %s\n", response.c_str());
    }
  }
}

void serviceWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  lightClient.stop();
  const uint32_t now = millis();
  const uint32_t interval = screenAwake ? kWifiReconnectIntervalMs : kIdleWifiReconnectIntervalMs;
  if (lastWifiReconnectAttemptMs != 0 &&
      static_cast<uint32_t>(now - lastWifiReconnectAttemptMs) < interval) {
    return;
  }

  lastWifiReconnectAttemptMs = now;
  Serial.println("[WIFI] Reconnecting...");
  WiFi.reconnect();
}

void connectToWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);

  if (kWifiSsid[0] == '\0') {
    Serial.println("[WIFI] Using saved credentials");
    WiFi.begin();
  } else {
    Serial.printf("[WIFI] Connecting to %s\n", kWifiSsid);
    WiFi.begin(kWifiSsid, kWifiPassword);
  }

  const uint32_t startedAt = millis();
  while (WiFi.status() != WL_CONNECTED &&
         static_cast<uint32_t>(millis() - startedAt) < kWifiConnectTimeoutMs) {
    delay(100);
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[WIFI] Connected, ESP32 IP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("[WIFI] Initial connection timed out; control will retry in the background");
  }
}

bool syncLightStateFromBulb(int32_t connectTimeoutMs) {
  lastLightSyncAttemptMs = millis();
  if (!ensureLightConnection(connectTimeoutMs)) {
    return false;
  }
  const int32_t commandId = sendYeelightCommand("get_prop", "[\"power\",\"bright\"]");
  if (commandId < 0) {
    return false;
  }

  const String idMarker = String("\"id\":") + commandId;
  const uint32_t deadline = millis() + 600;
  while (static_cast<int32_t>(deadline - millis()) > 0) {
    if (!lightClient.available()) {
      delay(5);
      continue;
    }

    const String response = lightClient.readStringUntil('\n');
    if (response.indexOf(idMarker) < 0) {
      continue;
    }

    const int resultStart = response.indexOf("\"result\":[\"");
    if (resultStart < 0) {
      Serial.printf("[LIGHT] Unexpected state response: %s\n", response.c_str());
      return false;
    }

    const int powerStart = resultStart + 11;
    const int powerEnd = response.indexOf('"', powerStart);
    const int brightnessStart = powerEnd + 3;
    const int brightnessEnd = response.indexOf('"', brightnessStart);
    if (powerEnd < 0 || brightnessEnd < 0) {
      return false;
    }

    lightState.power = response.substring(powerStart, powerEnd) == "on";
    lightState.brightness = constrain(response.substring(brightnessStart, brightnessEnd).toInt(), 1, 100);
    Serial.printf("[LIGHT] Synced state: %s, %u%%\n",
                  lightState.power ? "ON" : "OFF", lightState.brightness);
    lightStateSynced = true;
    return true;
  }

  Serial.println("[LIGHT] State request timed out");
  lightClient.stop();
  return false;
}

// Retries the startup query until it succeeds. User commands and active touches take priority
// because the query briefly blocks the main loop.
void serviceLightSync() {
  if (lightStateSynced || powerCommandPending || brightnessCommandPending || touchGesture.active ||
      digitalRead(kTouchIrqPin) == LOW || WiFi.status() != WL_CONNECTED) {
    return;
  }

  const uint32_t interval = screenAwake ? kLightSyncRetryIntervalMs : kIdleLightSyncRetryIntervalMs;
  if (static_cast<uint32_t>(millis() - lastLightSyncAttemptMs) < interval) {
    return;
  }

  // Maximum modem sleep delays replies too much for a reliable connection, so ease it during the query.
  if (!screenAwake) {
    WiFi.setSleep(WIFI_PS_MIN_MODEM);
  }
  if (syncLightStateFromBulb(screenAwake ? kLightConnectTimeoutMs : kPatientLightConnectTimeoutMs)) {
    renderLightState();
  }
  if (!screenAwake) {
    WiFi.setSleep(WIFI_PS_MAX_MODEM);
  }
}

void serviceLightControl() {
  serviceWiFi();
  drainLightResponses();
  serviceLightSync();

  if (powerCommandPending) {
    const String params = String("[\"") + (lightState.power ? "on" : "off") +
                          "\",\"smooth\",300]";
    if (sendYeelightCommand("set_power", params) >= 0) {
      powerCommandPending = false;
      if (!lightState.power) {
        brightnessCommandPending = false;
      }
      Serial.printf("[LIGHT] Power -> %s\n", lightState.power ? "ON" : "OFF");
    }
  }

  const uint32_t now = millis();
  if (brightnessCommandPending && lightState.power &&
      static_cast<uint32_t>(now - lastBrightnessCommandMs) >= kBrightnessCommandIntervalMs) {
    if (sendYeelightCommand("set_bright", String("[") + lightState.brightness + ",\"smooth\",100]") >= 0) {
      brightnessCommandPending = false;
      lastBrightnessCommandMs = now;
      Serial.printf("[LIGHT] Brightness -> %u%%\n", lightState.brightness);
    }
  }
}

void setScreenAwake(bool awake) {
  screenAwake = awake;
  digitalWrite(TFT_BL, awake ? TFT_BACKLIGHT_ON : !TFT_BACKLIGHT_ON);

  if (awake) {
    lastInteractionMs = millis();
  } else {
    touchGesture.active = false;
  }
}

void wakeScreen() {
  const uint16_t unloadedMv = readSteadyBatteryMillivolts();
  setCpuFrequencyMhz(kActiveCpuMhz);
  WiFi.setSleep(WIFI_PS_MIN_MODEM);
  display.writecommand(kDisplaySleepOutCommand);
  delay(120);
  display.writecommand(kDisplayOnCommand);
  delay(20);
  setScreenAwake(true);
  battery.reportLoadSag(unloadedMv - readSteadyBatteryMillivolts());
  renderStatus();
  lv_obj_invalidate(lv_scr_act());
  Serial.println("[POWER] Screen awake");
}

void turnOffScreen() {
  // A low IRQ indicates an active touch; keep the screen on until it ends.
  if (digitalRead(kTouchIrqPin) == LOW) {
    lastInteractionMs = millis();
    return;
  }

  setScreenAwake(false);
  display.writecommand(kDisplayOffCommand);
  display.writecommand(kDisplaySleepInCommand);
  delay(5);
  WiFi.setSleep(WIFI_PS_MAX_MODEM);
  setCpuFrequencyMhz(kIdleCpuMhz);
  Serial.println("[POWER] Screen off; CPU slowed and Wi-Fi modem sleep enabled");
}

uint16_t readBatteryMillivolts() {
  uint32_t total = 0;
  for (uint8_t i = 0; i < 16; ++i) {
    total += analogReadMilliVolts(kBatteryAdcPin);
  }
  return static_cast<uint16_t>(total * kBatteryDividerRatio / 16);
}

// Median of readings spread over about 20 ms, which rejects brief Wi-Fi transmission sags.
uint16_t readSteadyBatteryMillivolts() {
  constexpr uint8_t kReadings = 5;
  uint16_t readings[kReadings];
  for (uint8_t i = 0; i < kReadings; ++i) {
    if (i > 0) {
      delay(5);
    }
    readings[i] = readBatteryMillivolts();
  }
  std::sort(readings, readings + kReadings);
  return readings[kReadings / 2];
}

// Keeps the backlight off and both controllers out of reset while the ESP32 is in deep sleep.
void holdPinsForDeepSleep() {
  gpio_hold_en(static_cast<gpio_num_t>(TFT_BL));
  gpio_hold_en(static_cast<gpio_num_t>(TFT_RST));
  gpio_hold_en(static_cast<gpio_num_t>(kTouchResetPin));
}

void releaseDeepSleepPins() {
  // Drive each pin to its held level first so releasing the hold causes no glitch.
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, !TFT_BACKLIGHT_ON);
  pinMode(TFT_RST, OUTPUT);
  digitalWrite(TFT_RST, HIGH);
  pinMode(kTouchResetPin, OUTPUT);
  digitalWrite(kTouchResetPin, HIGH);
  gpio_hold_dis(static_cast<gpio_num_t>(TFT_BL));
  gpio_hold_dis(static_cast<gpio_num_t>(TFT_RST));
  gpio_hold_dis(static_cast<gpio_num_t>(kTouchResetPin));
  rtc_gpio_deinit(static_cast<gpio_num_t>(kTouchIrqPin));
}

// Does not return. The next touch restarts the sketch from setup().
void startDeepSleep(bool batteryCritical) {
  batteryWasCritical = batteryCritical;
  const gpio_num_t touchIrq = static_cast<gpio_num_t>(kTouchIrqPin);
  rtc_gpio_pullup_en(touchIrq);
  rtc_gpio_pulldown_dis(touchIrq);
  esp_sleep_enable_ext0_wakeup(touchIrq, 0);
  if (batteryCritical) {
    // Recheck periodically so the controller recovers by itself after being charged.
    esp_sleep_enable_timer_wakeup(kCriticalRecheckUs);
  }
  Serial.printf("[POWER] Deep sleep%s\n", batteryCritical ? " (battery critical)" : "");
  Serial.flush();
  esp_deep_sleep_start();
}

void shutDown(bool batteryCritical) {
  if (screenAwake) {
    setScreenAwake(false);
    display.writecommand(kDisplayOffCommand);
    display.writecommand(kDisplaySleepInCommand);
    delay(5);
  }
  savedLightPower = lightState.power;
  savedLightBrightness = lightState.brightness;
  lightClient.stop();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  holdPinsForDeepSleep();
  startDeepSleep(batteryCritical);
}

void showCriticalBatteryAndShutDown() {
  if (!screenAwake) {
    wakeScreen();
  }
  lv_label_set_text(warningLabel, LV_SYMBOL_BATTERY_EMPTY " Charge now");
  lv_obj_clear_flag(warningLabel, LV_OBJ_FLAG_HIDDEN);
  lv_refr_now(nullptr);
  delay(2000);
  shutDown(true);
}

void servicePower() {
  const uint32_t now = millis();
  if (static_cast<uint32_t>(now - lastBatterySampleMs) >= kBatterySampleIntervalMs) {
    lastBatterySampleMs = now;
    const bool hadExternalPower = battery.externalPower();
    battery.update(readBatteryMillivolts(), now);
    if (battery.externalPower() != hadExternalPower) {
      Serial.printf("[BATTERY] %u mV, external power %s (estimated)\n", battery.millivolts(),
                    battery.externalPower() ? "connected" : "disconnected");
    }
    if (screenAwake) {
      renderStatus();
    }
    if (battery.critical()) {
      showCriticalBatteryAndShutDown();
    }
  }

  const uint32_t idleMs = millis() - lastInteractionMs;
  if (screenAwake) {
    if (idleMs >= kScreenTimeoutMs) {
      turnOffScreen();
    }
  } else if (kDeepSleepTimeoutMs > 0 && idleMs >= kDeepSleepTimeoutMs && battery.present() &&
             !battery.externalPower() && digitalRead(kTouchIrqPin) == HIGH) {
    shutDown(false);
  }
}

void updateBrightnessFromSwipe(int16_t x, int16_t y) {
  const int16_t deltaX = x - touchGesture.startX;
  const int16_t deltaY = y - touchGesture.startY;
  const int16_t distanceY = abs(deltaY);

  if (!lightState.power || distanceY < kSwipeThresholdPixels || distanceY < abs(deltaX)) {
    return;
  }

  touchGesture.verticalSwipe = true;

  // Swiping up (deltaY < 0) increases brightness; swiping down (deltaY > 0) decreases it.
  const int16_t brightnessDelta = -deltaY / kPixelsPerBrightnessPercent;
  const int16_t targetBrightness = touchGesture.startBrightness + brightnessDelta;
  const uint8_t previousBrightness = lightState.brightness;
  setLightBrightness(static_cast<uint8_t>(constrain(targetBrightness, 1, 100)));

  if (lightState.brightness != previousBrightness) {
    renderLightState();
  }
}

void handleTouchEvent(int16_t x, int16_t y, uint8_t event) {
  if (event == 0 || !touchGesture.active) {
    touchGesture.active = true;
    touchGesture.verticalSwipe = false;
    touchGesture.startX = x;
    touchGesture.startY = y;
    touchGesture.startBrightness = lightState.brightness;
    return;
  }

  if (event == 2 || event == 1) {
    updateBrightnessFromSwipe(x, y);
  }

  if (event != 1) {
    return;
  }

  const int16_t totalX = abs(x - touchGesture.startX);
  const int16_t totalY = abs(y - touchGesture.startY);

  if (touchGesture.verticalSwipe) {
    Serial.printf("[UI] Swipe brightness: %u%%\n", lightState.brightness);
  } else if (totalX < kSwipeThresholdPixels && totalY < kSwipeThresholdPixels) {
    // A tap anywhere on the screen toggles power, including the brightness indicator.
    setLightPower(!lightState.power);
    renderLightState();
    Serial.printf("[UI] Tap power: %s, brightness: %u%%\n",
                  lightState.power ? "ON" : "OFF",
                  lightState.brightness);
  }

  touchGesture.active = false;
}

void renderLightState() {
  char brightnessText[8];
  if (lightState.power) {
    snprintf(brightnessText, sizeof(brightnessText), "%u%%", lightState.brightness);
  } else {
    snprintf(brightnessText, sizeof(brightnessText), "OFF");
  }
  lv_label_set_text(brightnessLabel, brightnessText);

  // Preserve the fill height when OFF; dark amber indicates that the light is off.
  const int16_t fillHeight = map(lightState.brightness, 1, 100, 2, kScreenHeight);
  lv_obj_set_size(brightnessFill, kScreenWidth, fillHeight);
  lv_obj_align(brightnessFill, LV_ALIGN_BOTTOM_MID, 0, 0);

  if (lightState.power) {
    lv_obj_set_style_bg_color(brightnessFill, lv_color_hex(0xF5B800), LV_PART_MAIN);

    // Use dark text when the yellow fill reaches the screen center to maintain contrast.
    const uint32_t textColor = lightState.brightness >= 50 ? 0x17130A : 0xF2F4F7;
    lv_obj_set_style_text_color(brightnessLabel, lv_color_hex(textColor), LV_PART_MAIN);
  } else {
    lv_obj_set_style_bg_color(brightnessFill, lv_color_hex(0x4A3A12), LV_PART_MAIN);
    lv_obj_set_style_text_color(brightnessLabel, lv_color_hex(0xE5D9B6), LV_PART_MAIN);
  }

}

// Skips unchanged values so the periodic status update does not redraw the screen.
void setLabel(lv_obj_t *label, const char *text, uint32_t color) {
  if (strcmp(lv_label_get_text(label), text) != 0) {
    lv_label_set_text(label, text);
  }
  const lv_color_t newColor = lv_color_hex(color);
  if (lv_obj_get_style_text_color(label, LV_PART_MAIN).full != newColor.full) {
    lv_obj_set_style_text_color(label, newColor, LV_PART_MAIN);
  }
}

void setHidden(lv_obj_t *object, bool hidden) {
  if (lv_obj_has_flag(object, LV_OBJ_FLAG_HIDDEN) == hidden) {
    return;
  }
  if (hidden) {
    lv_obj_add_flag(object, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_clear_flag(object, LV_OBJ_FLAG_HIDDEN);
  }
}

void setBatteryFill(uint8_t percent, uint32_t color) {
  const lv_coord_t width = map(percent, 0, 100, 2, kBatteryFillWidth);
  if (lv_obj_get_style_width(batteryFill, LV_PART_MAIN) != width) {
    lv_obj_set_width(batteryFill, width);
  }
  const lv_color_t newColor = lv_color_hex(color);
  if (lv_obj_get_style_bg_color(batteryFill, LV_PART_MAIN).full != newColor.full) {
    lv_obj_set_style_bg_color(batteryFill, newColor, LV_PART_MAIN);
  }
}

void renderStatus() {
  constexpr uint32_t kNormal = 0xF2F4F7;
  constexpr uint32_t kGood = 0x4ADE80;
  constexpr uint32_t kCaution = 0xFBBF24;
  constexpr uint32_t kBad = 0xF87171;

  if (WiFi.status() != WL_CONNECTED) {
    setLabel(wifiLabel, LV_SYMBOL_WIFI LV_SYMBOL_CLOSE, kBad);
  } else {
    setLabel(wifiLabel, LV_SYMBOL_WIFI, WiFi.RSSI() < kWeakWifiRssi ? kCaution : kNormal);
  }

  setHidden(batteryIcon, !battery.present());
  if (!battery.present()) {
    setLabel(batteryLabel, LV_SYMBOL_USB, kNormal);
  } else {
    const uint8_t percent = battery.percent();
    char text[8];
    snprintf(text, sizeof(text), "%u%%", percent);
    setLabel(batteryLabel, text, kNormal);

    // Only the inside of the battery changes color: green on USB power, yellow when low.
    setBatteryFill(percent, battery.externalPower()           ? 0x34C759
                            : percent < kYellowBatteryPercent ? 0xFFCC00
                                                              : kNormal);
  }

  const char *warning = nullptr;
  uint32_t warningColor = kBad;
  if (battery.overVoltage()) {
    warning = LV_SYMBOL_WARNING " Unplug USB";
  } else if (battery.full()) {
    warning = LV_SYMBOL_OK " Full, unplug";
    warningColor = kGood;
  } else if (battery.present() && !battery.externalPower() && battery.percent() <= kLowBatteryPercent) {
    warning = LV_SYMBOL_WARNING " Low battery";
  }
  if (warning != nullptr) {
    setLabel(warningLabel, warning, warningColor);
  }
  setHidden(warningLabel, warning == nullptr);
}

// A dark rounded background keeps status text readable over the yellow brightness fill.
void stylePill(lv_obj_t *object) {
  lv_obj_set_style_bg_color(object, lv_color_hex(0x11151D), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(object, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(object, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_pad_hor(object, 10, LV_PART_MAIN);
  lv_obj_set_style_pad_ver(object, 4, LV_PART_MAIN);
  lv_obj_set_style_text_font(object, &lv_font_montserrat_16, LV_PART_MAIN);
}

// Draws an iOS-style battery: a gray outline and terminal around a colored level.
void createBatteryIcon(lv_obj_t *parent) {
  batteryIcon = lv_obj_create(parent);
  lv_obj_remove_style_all(batteryIcon);
  lv_obj_set_size(batteryIcon, kBatteryFillWidth + 9, 14);

  lv_obj_t *body = lv_obj_create(batteryIcon);
  lv_obj_remove_style_all(body);
  lv_obj_set_size(body, kBatteryFillWidth + 6, 14);
  lv_obj_set_style_radius(body, 5, LV_PART_MAIN);
  lv_obj_set_style_border_width(body, 1, LV_PART_MAIN);
  lv_obj_set_style_border_color(body, lv_color_hex(0x8E8E93), LV_PART_MAIN);
  lv_obj_set_style_border_opa(body, LV_OPA_COVER, LV_PART_MAIN);

  batteryFill = lv_obj_create(body);
  lv_obj_remove_style_all(batteryFill);
  lv_obj_set_size(batteryFill, 2, 8);
  lv_obj_set_style_radius(batteryFill, 2, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(batteryFill, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_align(batteryFill, LV_ALIGN_LEFT_MID, 2, 0);

  lv_obj_t *terminal = lv_obj_create(batteryIcon);
  lv_obj_remove_style_all(terminal);
  lv_obj_set_size(terminal, 2, 5);
  lv_obj_set_style_radius(terminal, 1, LV_PART_MAIN);
  lv_obj_set_style_bg_color(terminal, lv_color_hex(0x8E8E93), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(terminal, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_align(terminal, LV_ALIGN_LEFT_MID, kBatteryFillWidth + 7, 0);
}

void createUserInterface() {
  lv_obj_t *screen = lv_scr_act();
  lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_bg_color(screen, lv_color_hex(0x11151D), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);

  // The screen acts as a brightness bar, filling upward from the bottom in yellow.
  brightnessFill = lv_obj_create(screen);
  lv_obj_remove_style_all(brightnessFill);
  lv_obj_set_style_bg_opa(brightnessFill, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_clear_flag(brightnessFill, LV_OBJ_FLAG_CLICKABLE);

  brightnessLabel = lv_label_create(screen);
  // Use the native font size to avoid label clipping from transform_zoom during partial refreshes.
  lv_obj_set_style_text_font(brightnessLabel, &lv_font_montserrat_28, LV_PART_MAIN);
  lv_obj_set_style_text_opa(brightnessLabel, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_center(brightnessLabel);

  lv_obj_t *statusBar = lv_obj_create(screen);
  lv_obj_remove_style_all(statusBar);
  stylePill(statusBar);
  lv_obj_set_size(statusBar, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(statusBar, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(statusBar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(statusBar, 7, LV_PART_MAIN);
  lv_obj_align(statusBar, LV_ALIGN_TOP_MID, 0, 30);
  wifiLabel = lv_label_create(statusBar);
  batteryLabel = lv_label_create(statusBar);
  createBatteryIcon(statusBar);

  warningLabel = lv_label_create(screen);
  stylePill(warningLabel);
  lv_obj_align(warningLabel, LV_ALIGN_BOTTOM_MID, 0, -36);
  lv_obj_add_flag(warningLabel, LV_OBJ_FLAG_HIDDEN);

  renderLightState();
  renderStatus();
}

void initializeLvglDrivers() {
  lv_disp_draw_buf_init(&drawBuffer, pixelBuffer, nullptr, kScreenWidth * kScreenHeight / 10);

  static lv_disp_drv_t displayDriver;
  lv_disp_drv_init(&displayDriver);
  displayDriver.hor_res = kScreenWidth;
  displayDriver.ver_res = kScreenHeight;
  displayDriver.flush_cb = displayFlush;
  displayDriver.draw_buf = &drawBuffer;
  lv_disp_drv_register(&displayDriver);

  static lv_indev_drv_t inputDriver;
  lv_indev_drv_init(&inputDriver);
  inputDriver.type = LV_INDEV_TYPE_POINTER;
  inputDriver.read_cb = touchRead;
  lv_indev_drv_register(&inputDriver);
}

void startLvglTickTimer() {
  const esp_timer_create_args_t timerArguments = {
      .callback = &increaseLvglTick,
      .arg = nullptr,
      .dispatch_method = ESP_TIMER_TASK,
      .name = "lvgl_tick",
      .skip_unhandled_events = false,
  };

  ESP_ERROR_CHECK(esp_timer_create(&timerArguments, &lvglTickTimer));
  ESP_ERROR_CHECK(esp_timer_start_periodic(lvglTickTimer, kLvglTickPeriodMs * 1000));
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println();
  Serial.println("ESP32-S3 Yeelight LAN Controller");

  const esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();
  const bool wokeByTouch = wakeCause == ESP_SLEEP_WAKEUP_EXT0;
  const uint16_t batteryMv = readBatteryMillivolts();
  const uint16_t minimumMv =
      batteryWasCritical ? BatteryMonitor::kRecoveredMv : BatteryMonitor::kCriticalMv;
  const bool batteryCritical = batteryMv >= BatteryMonitor::kAbsentMv && batteryMv <= minimumMv;
  Serial.printf("[BATTERY] %u mV at startup\n", batteryMv);
  if (batteryCritical && wakeCause == ESP_SLEEP_WAKEUP_TIMER) {
    startDeepSleep(true);  // Still discharged; the display pins are still held.
  }

  releaseDeepSleepPins();
  battery.update(batteryMv, millis());
  if (wokeByTouch) {
    lightState = {savedLightPower, savedLightBrightness};
  }

  lv_init();

  display.begin();
  display.setRotation(0);
  touch.begin();

  initializeLvglDrivers();
  createUserInterface();
  startLvglTickTimer();
  lv_refr_now(nullptr);  // Show the UI before the blocking Wi-Fi connection.
  setScreenAwake(true);

  if (batteryCritical) {
    showCriticalBatteryAndShutDown();
  }
  batteryWasCritical = false;

  connectToWiFi();
  syncLightStateFromBulb(kPatientLightConnectTimeoutMs);
  if (wokeByTouch) {
    // As with waking the display, the tap that ends deep sleep also toggles the light.
    setLightPower(!lightState.power);
  }
  // Readings before Wi-Fi starts can be about 50 mV high, which would look like a voltage drop later.
  battery = BatteryMonitor();
  battery.update(readSteadyBatteryMillivolts(), millis());
  renderLightState();
  renderStatus();
  touch.available();  // Discard touches made while connecting.
  lastInteractionMs = millis();

  Serial.printf("[LIGHT] Ready. Power: %s, brightness: %u%%\n",
                lightState.power ? "ON" : "OFF", lightState.brightness);
}

void loop() {
  lv_timer_handler();
  serviceLightControl();
  servicePower();

  delay(screenAwake ? 5 : 20);
}
