#define LGFX_USE_V1

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <Ticker.h>
#include <WiFi.h>
#include <lvgl.h>
#include <LovyanGFX.hpp>

#include "CST816D.h"
#include "panel_config.h"

static constexpr int I2C_SDA = 4;
static constexpr int I2C_SCL = 5;
static constexpr int TP_INT = 0;
static constexpr int TP_RST = 1;
static constexpr int BACKLIGHT_PIN = 3;
static constexpr uint32_t SCREEN_W = 240;
static constexpr uint32_t SCREEN_H = 240;
static constexpr uint32_t DRAW_BUF_ROWS = 100;
static constexpr uint8_t MAX_UI_TASKS = kMaxTaskPoints;

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_GC9A01 _panel;
  lgfx::Bus_SPI _bus;

public:
  LGFX() {
    {
      auto cfg = _bus.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 80000000;
      cfg.freq_read = 20000000;
      cfg.spi_3wire = true;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = 6;
      cfg.pin_mosi = 7;
      cfg.pin_miso = -1;
      cfg.pin_dc = 2;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs = 10;
      cfg.pin_rst = -1;
      cfg.pin_busy = -1;
      cfg.memory_width = SCREEN_W;
      cfg.memory_height = SCREEN_H;
      cfg.panel_width = SCREEN_W;
      cfg.panel_height = SCREEN_H;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits = 1;
      cfg.readable = false;
      cfg.invert = true;
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      _panel.config(cfg);
    }
    setPanel(&_panel);
  }
};

LGFX tft;
CST816D touch(I2C_SDA, I2C_SCL, TP_RST, TP_INT);
Preferences prefs;
WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);
Ticker guiTicker;

static lv_disp_draw_buf_t drawBuf;
static lv_color_t drawBuf1[SCREEN_W * DRAW_BUF_ROWS];
static lv_color_t drawBuf2[SCREEN_W * DRAW_BUF_ROWS];

static PanelConfig configData;
static RuntimeState runtimeState;
static SemaphoreHandle_t stateMutex;
static TaskHandle_t networkTaskHandle;
static bool configLoaded = false;
static bool setupMode = true;
static unsigned long lastUiPoll = 0;
static String pendingBackendResponse;

static lv_obj_t *setupScreen;
static lv_obj_t *mainScreen;
static lv_obj_t *keyboardObj;
static lv_obj_t *setupStatusLabel;
static lv_obj_t *networkLabel;
static lv_obj_t *backendLabel;
static lv_obj_t *robotLabel;
static lv_obj_t *taskStatusLabel;
static lv_obj_t *stationLabel;
static lv_obj_t *taskButtons[MAX_UI_TASKS];
static lv_obj_t *dispatchButton;
static lv_obj_t *callButton;
static lv_obj_t *refreshButton;
static lv_obj_t *configButton;
static lv_obj_t *taskListContainer;
static lv_obj_t *setupFields[7];
static lv_obj_t *setupKeyboardTarget = nullptr;

enum SetupFieldIndex {
  FIELD_DEVICE = 0,
  FIELD_STATION_ID,
  FIELD_STATION_NAME,
  FIELD_WIFI_SSID,
  FIELD_WIFI_PASSWORD,
  FIELD_BACKEND_URL,
  FIELD_AUTH_TOKEN,
  FIELD_COUNT
};

static const char *FIELD_LABELS[FIELD_COUNT] = {
  "Device ID",
  "Station ID",
  "Station Name",
  "Wi-Fi SSID",
  "Wi-Fi Password",
  "Backend URL",
  "Auth Token",
};

static void setMutexString(char *dest, size_t size, const String &value) {
  strlcpy(dest, value.c_str(), size);
}

static void setMutexText(char *dest, size_t size, const char *value) {
  strlcpy(dest, value ? value : "", size);
}

static bool takeState() {
  return xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE;
}

static void releaseState() {
  xSemaphoreGive(stateMutex);
}

static void initRuntimeState() {
  memset(&runtimeState, 0, sizeof(runtimeState));
  runtimeState.selectedTaskIndex = -1;
  setMutexText(runtimeState.networkLine, sizeof(runtimeState.networkLine), "Wi-Fi: disconnected");
  setMutexText(runtimeState.backendLine, sizeof(runtimeState.backendLine), "Backend: idle");
  setMutexText(runtimeState.robotLine, sizeof(runtimeState.robotLine), "Robot: idle");
  setMutexText(runtimeState.taskLine, sizeof(runtimeState.taskLine), "Task: none");
  setMutexText(runtimeState.currentStatus, sizeof(runtimeState.currentStatus), "idle");
}

static void updateRuntimeNetwork(bool wifi, bool mqtt, const char *extra = nullptr) {
  if (!takeState()) return;
  runtimeState.wifiConnected = wifi;
  runtimeState.mqttConnected = mqtt;
  if (wifi) {
    setMutexText(runtimeState.networkLine, sizeof(runtimeState.networkLine), "Wi-Fi: connected");
  } else {
    setMutexText(runtimeState.networkLine, sizeof(runtimeState.networkLine), "Wi-Fi: disconnected");
  }
  if (mqtt) {
    setMutexText(runtimeState.backendLine, sizeof(runtimeState.backendLine), "Backend: MQTT connected");
  } else if (extra) {
    setMutexText(runtimeState.backendLine, sizeof(runtimeState.backendLine), extra);
  } else {
    setMutexText(runtimeState.backendLine, sizeof(runtimeState.backendLine), "Backend: waiting");
  }
  releaseState();
}

static void setTaskStatus(const char *status, const char *message) {
  if (!takeState()) return;
  setMutexText(runtimeState.currentStatus, sizeof(runtimeState.currentStatus), status);
  setMutexText(runtimeState.currentMessage, sizeof(runtimeState.currentMessage), message);
  snprintf(runtimeState.taskLine, sizeof(runtimeState.taskLine), "Task: %s", message ? message : "");
  releaseState();
}

static void setError(const char *message) {
  if (!takeState()) return;
  setMutexText(runtimeState.lastError, sizeof(runtimeState.lastError), message);
  setMutexText(runtimeState.backendLine, sizeof(runtimeState.backendLine), message);
  releaseState();
}

static void serializeConfig(const PanelConfig &cfg, String &json) {
  DynamicJsonDocument doc(2048);
  doc["device_id"] = cfg.deviceId;
  doc["station_id"] = cfg.stationId;
  doc["station_name"] = cfg.stationName;
  doc["wifi_ssid"] = cfg.wifiSsid;
  doc["wifi_password"] = cfg.wifiPassword;
  doc["backend_url"] = cfg.backendUrl;
  doc["auth_token"] = cfg.authToken;
  doc["mqtt_host"] = cfg.mqttHost;
  doc["mqtt_port"] = cfg.mqttPort;
  doc["display_name"] = cfg.displayName;
  JsonArray points = doc["task_points"].to<JsonArray>();
  for (uint8_t i = 0; i < cfg.taskCount; i++) {
    JsonObject point = points.add<JsonObject>();
    point["id"] = cfg.taskPoints[i].id;
    point["name"] = cfg.taskPoints[i].name;
    point["description"] = cfg.taskPoints[i].description;
  }
  serializeJson(doc, json);
}

static bool loadConfig() {
  prefs.begin("robot_panel", true);
  String raw = prefs.getString("config", "");
  prefs.end();
  if (raw.isEmpty()) {
    return false;
  }
  DynamicJsonDocument doc(3072);
  if (deserializeJson(doc, raw) != DeserializationError::Ok) {
    return false;
  }
  memset(&configData, 0, sizeof(configData));
  strlcpy(configData.deviceId, doc["device_id"] | "", sizeof(configData.deviceId));
  strlcpy(configData.stationId, doc["station_id"] | "", sizeof(configData.stationId));
  strlcpy(configData.stationName, doc["station_name"] | "", sizeof(configData.stationName));
  strlcpy(configData.wifiSsid, doc["wifi_ssid"] | "", sizeof(configData.wifiSsid));
  strlcpy(configData.wifiPassword, doc["wifi_password"] | "", sizeof(configData.wifiPassword));
  strlcpy(configData.backendUrl, doc["backend_url"] | "", sizeof(configData.backendUrl));
  strlcpy(configData.authToken, doc["auth_token"] | "", sizeof(configData.authToken));
  strlcpy(configData.mqttHost, doc["mqtt_host"] | "", sizeof(configData.mqttHost));
  strlcpy(configData.displayName, doc["display_name"] | "Robot Panel", sizeof(configData.displayName));
  configData.mqttPort = doc["mqtt_port"] | 1883;

  JsonArray points = doc["task_points"].as<JsonArray>();
  configData.taskCount = 0;
  for (JsonObject point : points) {
    if (configData.taskCount >= kMaxTaskPoints) break;
    strlcpy(configData.taskPoints[configData.taskCount].id, point["id"] | "", sizeof(configData.taskPoints[configData.taskCount].id));
    strlcpy(configData.taskPoints[configData.taskCount].name, point["name"] | "", sizeof(configData.taskPoints[configData.taskCount].name));
    strlcpy(configData.taskPoints[configData.taskCount].description, point["description"] | "", sizeof(configData.taskPoints[configData.taskCount].description));
    configData.taskCount++;
  }
  configLoaded = strlen(configData.deviceId) > 0 && strlen(configData.backendUrl) > 0;
  return configLoaded;
}

static void saveConfig() {
  String raw;
  serializeConfig(configData, raw);
  prefs.begin("robot_panel", false);
  prefs.putString("config", raw);
  prefs.end();
}

static void fillDemoFields() {
  strlcpy(configData.deviceId, "panel-001", sizeof(configData.deviceId));
  strlcpy(configData.stationId, "station-a", sizeof(configData.stationId));
  strlcpy(configData.stationName, "Front Desk", sizeof(configData.stationName));
  strlcpy(configData.wifiSsid, "Ruijie-s1BDC_Game", sizeof(configData.wifiSsid));
  strlcpy(configData.wifiPassword, "NOLYFOR305!!!", sizeof(configData.wifiPassword));
  strlcpy(configData.backendUrl, "http://192.168.1.10:8000", sizeof(configData.backendUrl));
  strlcpy(configData.authToken, "", sizeof(configData.authToken));
  strlcpy(configData.displayName, "Robot Panel", sizeof(configData.displayName));
  configData.mqttPort = 1883;
}

static String buildEventId() {
  uint32_t rnd = esp_random();
  return String(configData.deviceId) + "-" + String(millis()) + "-" + String((uint32_t)(rnd & 0xFFFF), HEX);
}

static void mqttCallback(char *topic, byte *payload, unsigned int length) {
  String body;
  body.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) {
    body += (char)payload[i];
  }
  DynamicJsonDocument doc(512);
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    return;
  }
  const char *type = doc["type"] | "";
  const char *taskId = doc["task_id"] | "";
  const char *status = doc["status"] | "";
  const char *message = doc["message"] | "";
  if (strcmp(type, "task_status") != 0) {
    return;
  }
  if (!takeState()) return;
  if (strlen(taskId) > 0) {
    strlcpy(runtimeState.taskId, taskId, sizeof(runtimeState.taskId));
  }
  strlcpy(runtimeState.currentStatus, status, sizeof(runtimeState.currentStatus));
  strlcpy(runtimeState.currentMessage, message, sizeof(runtimeState.currentMessage));
  snprintf(runtimeState.taskLine, sizeof(runtimeState.taskLine), "%s", message);
  releaseState();
}

static bool connectWifi() {
  if (strlen(configData.wifiSsid) == 0) {
    setError("Wi-Fi SSID missing");
    return false;
  }
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(configData.wifiSsid, configData.wifiPassword);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(250);
  }
  bool ok = WiFi.status() == WL_CONNECTED;
  updateRuntimeNetwork(ok, mqttClient.connected(), ok ? "Backend: connecting" : "Wi-Fi: connect failed");
  return ok;
}

static bool syncRemoteConfig();

static bool publishEvent(const String &eventId, const char *mode, const TaskPoint &point) {
  if (!mqttClient.connected()) {
    return false;
  }
  DynamicJsonDocument doc(512);
  doc["type"] = "task_event";
  doc["event_id"] = eventId;
  doc["device_id"] = configData.deviceId;
  doc["station_id"] = configData.stationId;
  doc["station_name"] = configData.stationName;
  doc["target_point_id"] = point.id;
  doc["target_point_name"] = point.name;
  doc["mode"] = mode;
  doc["token"] = configData.authToken;
  doc["timestamp"] = (uint32_t)(millis() / 1000);
  String payload;
  serializeJson(doc, payload);
  String topic = String("robot-panel/") + configData.deviceId + "/events";
  return mqttClient.publish(topic.c_str(), payload.c_str());
}

static bool httpCreateTask(const String &eventId, const char *mode, const TaskPoint &point) {
  HTTPClient http;
  String url = String(configData.backendUrl) + "/api/tasks";
  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  DynamicJsonDocument doc(512);
  doc["event_id"] = eventId;
  doc["device_id"] = configData.deviceId;
  doc["station_id"] = configData.stationId;
  doc["station_name"] = configData.stationName;
  doc["target_point_id"] = point.id;
  doc["target_point_name"] = point.name;
  doc["mode"] = mode;
  doc["token"] = configData.authToken;
  String body;
  serializeJson(doc, body);
  int code = http.POST(body);
  if (code <= 0) {
    http.end();
    return false;
  }
  String response = http.getString();
  http.end();
  DynamicJsonDocument resp(1024);
  if (deserializeJson(resp, response) != DeserializationError::Ok) {
    return false;
  }
  if (!takeState()) return false;
  strlcpy(runtimeState.taskId, resp["task_id"] | "", sizeof(runtimeState.taskId));
  strlcpy(runtimeState.currentStatus, resp["status"] | "queued", sizeof(runtimeState.currentStatus));
  strlcpy(runtimeState.currentMessage, resp["message"] | "Task queued", sizeof(runtimeState.currentMessage));
  snprintf(runtimeState.taskLine, sizeof(runtimeState.taskLine), "%s", runtimeState.currentMessage);
  releaseState();
  return true;
}

static bool postPanelRegistration() {
  if (strlen(configData.backendUrl) == 0 || strlen(configData.deviceId) == 0) {
    return false;
  }
  HTTPClient http;
  String url = String(configData.backendUrl) + "/api/panels/register";
  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  DynamicJsonDocument doc(512);
  doc["device_id"] = configData.deviceId;
  doc["station_id"] = configData.stationId;
  doc["station_name"] = configData.stationName;
  doc["backend_url"] = configData.backendUrl;
  doc["auth_token"] = configData.authToken;
  String body;
  serializeJson(doc, body);
  int code = http.POST(body);
  if (code <= 0) {
    http.end();
    return false;
  }
  String response = http.getString();
  http.end();
  DynamicJsonDocument resp(2048);
  if (deserializeJson(resp, response) != DeserializationError::Ok) {
    return false;
  }
  if (resp.containsKey("mqtt_host")) {
    strlcpy(configData.mqttHost, resp["mqtt_host"] | "", sizeof(configData.mqttHost));
  }
  if (resp.containsKey("mqtt_port")) {
    configData.mqttPort = resp["mqtt_port"] | 1883;
  }
  if (resp.containsKey("display_name")) {
    strlcpy(configData.displayName, resp["display_name"] | "Robot Panel", sizeof(configData.displayName));
  }
  JsonArray points = resp["task_points"].as<JsonArray>();
  configData.taskCount = 0;
  for (JsonObject point : points) {
    if (configData.taskCount >= kMaxTaskPoints) break;
    strlcpy(configData.taskPoints[configData.taskCount].id, point["id"] | "", sizeof(configData.taskPoints[configData.taskCount].id));
    strlcpy(configData.taskPoints[configData.taskCount].name, point["name"] | "", sizeof(configData.taskPoints[configData.taskCount].name));
    strlcpy(configData.taskPoints[configData.taskCount].description, point["description"] | "", sizeof(configData.taskPoints[configData.taskCount].description));
    configData.taskCount++;
  }
  saveConfig();
  return true;
}

static bool syncRemoteConfig() {
  if (strlen(configData.backendUrl) == 0 || strlen(configData.deviceId) == 0) {
    return false;
  }
  HTTPClient http;
  String url = String(configData.backendUrl) + "/api/panels/" + configData.deviceId + "/config";
  http.begin(url);
  int code = http.GET();
  if (code <= 0) {
    http.end();
    return false;
  }
  String response = http.getString();
  http.end();
  DynamicJsonDocument doc(512);
  if (deserializeJson(doc, response) != DeserializationError::Ok) {
    return false;
  }
  if (doc.containsKey("mqtt_host")) {
    strlcpy(configData.mqttHost, doc["mqtt_host"] | "", sizeof(configData.mqttHost));
  }
  if (doc.containsKey("mqtt_port")) {
    configData.mqttPort = doc["mqtt_port"] | 1883;
  }
  if (doc.containsKey("display_name")) {
    strlcpy(configData.displayName, doc["display_name"] | "Robot Panel", sizeof(configData.displayName));
  }
  JsonArray points = doc["task_points"].as<JsonArray>();
  configData.taskCount = 0;
  for (JsonObject point : points) {
    if (configData.taskCount >= kMaxTaskPoints) break;
    strlcpy(configData.taskPoints[configData.taskCount].id, point["id"] | "", sizeof(configData.taskPoints[configData.taskCount].id));
    strlcpy(configData.taskPoints[configData.taskCount].name, point["name"] | "", sizeof(configData.taskPoints[configData.taskCount].name));
    strlcpy(configData.taskPoints[configData.taskCount].description, point["description"] | "", sizeof(configData.taskPoints[configData.taskCount].description));
    configData.taskCount++;
  }
  saveConfig();
  return true;
}

static bool connectMqtt() {
  if (strlen(configData.mqttHost) == 0) {
    return false;
  }
  mqttClient.setServer(configData.mqttHost, configData.mqttPort);
  mqttClient.setCallback(mqttCallback);
  String clientId = String("panel-") + configData.deviceId + "-" + String((uint32_t)esp_random(), HEX);
  bool ok = mqttClient.connect(clientId.c_str());
  if (ok) {
    String topic = String("robot-panel/") + configData.deviceId + "/commands";
    mqttClient.subscribe(topic.c_str());
    updateRuntimeNetwork(true, true, "Backend: MQTT connected");
  }
  return ok;
}

static void networkTask(void *param) {
  for (;;) {
    bool wifi = WiFi.status() == WL_CONNECTED;
    if (!wifi) {
      connectWifi();
    }
    wifi = WiFi.status() == WL_CONNECTED;

    if (wifi) {
      if (mqttClient.connected()) {
        mqttClient.loop();
      } else if (configLoaded && strlen(configData.mqttHost) > 0) {
        connectMqtt();
      }
      if (configLoaded && strlen(configData.mqttHost) == 0) {
        syncRemoteConfig();
      }
    }

    if (!wifi) {
      updateRuntimeNetwork(false, false, "Wi-Fi: reconnecting");
    }

    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

static void refreshTaskButtons();

static void showSetupScreen();
static void showMainScreen();
static void copyConfigToFields();

static void updateMainUi() {
  if (!mainScreen) return;
  if (!takeState()) return;
  lv_label_set_text(networkLabel, runtimeState.networkLine);
  lv_label_set_text(backendLabel, runtimeState.backendLine);
  lv_label_set_text(robotLabel, runtimeState.robotLine);
  lv_label_set_text(taskStatusLabel, runtimeState.taskLine);
  lv_label_set_text_fmt(stationLabel, "%s / %s", configData.stationName, configData.stationId);
  releaseState();
}

static void setTaskSelection(int index) {
  if (index < 0 || index >= configData.taskCount) return;
  if (!takeState()) return;
  runtimeState.selectedTaskIndex = index;
  strlcpy(runtimeState.selectedTaskId, configData.taskPoints[index].id, sizeof(runtimeState.selectedTaskId));
  strlcpy(runtimeState.selectedTaskName, configData.taskPoints[index].name, sizeof(runtimeState.selectedTaskName));
  snprintf(runtimeState.taskLine, sizeof(runtimeState.taskLine), "Selected: %s", runtimeState.selectedTaskName);
  releaseState();
  refreshTaskButtons();
  updateMainUi();
}

static void onTaskButton(lv_event_t *e) {
  int index = (int)(intptr_t)lv_event_get_user_data(e);
  setTaskSelection(index);
}

static void onDispatch(lv_event_t *e) {
  if (configData.taskCount == 0) {
    setError("No task points available");
    return;
  }
  if (!takeState()) return;
  int index = runtimeState.selectedTaskIndex;
  releaseState();
  if (index < 0 || index >= configData.taskCount) {
    setError("Select a target first");
    return;
  }
  String eventId = buildEventId();
  TaskPoint point = configData.taskPoints[index];
  setTaskStatus("sending", "Sending dispatch");
  publishEvent(eventId, "dispatch", point);
  bool ok = httpCreateTask(eventId, "dispatch", point);
  if (!ok) {
    setError("Task dispatch failed");
  }
}

static void onCallRobot(lv_event_t *e) {
  String eventId = buildEventId();
  TaskPoint point{};
  strlcpy(point.id, configData.stationId, sizeof(point.id));
  strlcpy(point.name, configData.stationName, sizeof(point.name));
  setTaskStatus("sending", "Calling robot");
  publishEvent(eventId, "call", point);
  bool ok = httpCreateTask(eventId, "call", point);
  if (!ok) {
    setError("Call robot failed");
  }
}

static void onRefresh(lv_event_t *e) {
  syncRemoteConfig();
  updateMainUi();
  refreshTaskButtons();
}

static void onConfigScreen(lv_event_t *e) {
  showSetupScreen();
}

static void onTextareaFocus(lv_event_t *e) {
  setupKeyboardTarget = (lv_obj_t *)lv_event_get_target(e);
  lv_keyboard_set_textarea(keyboardObj, setupKeyboardTarget);
  lv_obj_clear_flag(keyboardObj, LV_OBJ_FLAG_HIDDEN);
}

static void onKeyboardEvent(lv_event_t *e) {
  lv_event_code_t code = lv_event_get_code(e);
  if (code == LV_EVENT_READY || code == LV_EVENT_CANCEL) {
    lv_obj_add_flag(keyboardObj, LV_OBJ_FLAG_HIDDEN);
  }
}

static lv_obj_t *createField(lv_obj_t *parent, const char *label, bool password = false) {
  lv_obj_t *wrap = lv_obj_create(parent);
  lv_obj_set_width(wrap, lv_pct(100));
  lv_obj_set_height(wrap, 42);
  lv_obj_clear_flag(wrap, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_pad_all(wrap, 0, 0);
  lv_obj_set_style_border_width(wrap, 0, 0);
  lv_obj_set_style_bg_opa(wrap, LV_OPA_TRANSP, 0);
  lv_obj_t *lbl = lv_label_create(wrap);
  lv_label_set_text(lbl, label);
  lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, -12);
  lv_obj_t *ta = lv_textarea_create(wrap);
  lv_obj_set_width(ta, lv_pct(100));
  lv_obj_align(ta, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_textarea_set_one_line(ta, true);
  lv_textarea_set_password_mode(ta, password);
  lv_obj_add_event_cb(ta, onTextareaFocus, LV_EVENT_FOCUSED, nullptr);
  return ta;
}

static void buildSetupScreen() {
  setupScreen = lv_obj_create(nullptr);
  lv_obj_clear_flag(setupScreen, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_pad_all(setupScreen, 8, 0);
  lv_obj_t *title = lv_label_create(setupScreen);
  lv_label_set_text(title, "Panel Setup");
  lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

  lv_obj_t *form = lv_obj_create(setupScreen);
  lv_obj_set_size(form, 224, 150);
  lv_obj_align(form, LV_ALIGN_TOP_MID, 0, 24);
  lv_obj_set_style_pad_all(form, 6, 0);
  lv_obj_set_style_pad_row(form, 2, 0);
  lv_obj_set_flex_flow(form, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scrollbar_mode(form, LV_SCROLLBAR_MODE_OFF);

  setupFields[FIELD_DEVICE] = createField(form, FIELD_LABELS[FIELD_DEVICE], false);
  setupFields[FIELD_STATION_ID] = createField(form, FIELD_LABELS[FIELD_STATION_ID], false);
  setupFields[FIELD_STATION_NAME] = createField(form, FIELD_LABELS[FIELD_STATION_NAME], false);
  setupFields[FIELD_WIFI_SSID] = createField(form, FIELD_LABELS[FIELD_WIFI_SSID], false);
  setupFields[FIELD_WIFI_PASSWORD] = createField(form, FIELD_LABELS[FIELD_WIFI_PASSWORD], true);
  setupFields[FIELD_BACKEND_URL] = createField(form, FIELD_LABELS[FIELD_BACKEND_URL], false);
  setupFields[FIELD_AUTH_TOKEN] = createField(form, FIELD_LABELS[FIELD_AUTH_TOKEN], false);

  keyboardObj = lv_keyboard_create(setupScreen);
  lv_obj_set_size(keyboardObj, 240, 92);
  lv_obj_align(keyboardObj, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_add_flag(keyboardObj, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_event_cb(keyboardObj, onKeyboardEvent, LV_EVENT_ALL, nullptr);

  lv_obj_t *buttons = lv_obj_create(setupScreen);
  lv_obj_set_size(buttons, 224, 28);
  lv_obj_align(buttons, LV_ALIGN_BOTTOM_MID, 0, -98);
  lv_obj_set_style_bg_opa(buttons, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(buttons, 0, 0);
  lv_obj_set_style_pad_all(buttons, 0, 0);
  lv_obj_set_flex_flow(buttons, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(buttons, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

  lv_obj_t *demoBtn = lv_btn_create(buttons);
  lv_obj_set_size(demoBtn, 68, 24);
  lv_obj_add_event_cb(demoBtn, [](lv_event_t *) {
    fillDemoFields();
    copyConfigToFields();
    lv_label_set_text(setupStatusLabel, "Demo values loaded");
  }, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *demoLabel = lv_label_create(demoBtn);
  lv_label_set_text(demoLabel, "Demo");
  lv_obj_center(demoLabel);

  lv_obj_t *saveBtn = lv_btn_create(buttons);
  lv_obj_set_size(saveBtn, 68, 24);
  lv_obj_add_event_cb(saveBtn, [](lv_event_t *) {
    strlcpy(configData.deviceId, lv_textarea_get_text((lv_obj_t *)setupFields[FIELD_DEVICE]), sizeof(configData.deviceId));
    strlcpy(configData.stationId, lv_textarea_get_text((lv_obj_t *)setupFields[FIELD_STATION_ID]), sizeof(configData.stationId));
    strlcpy(configData.stationName, lv_textarea_get_text((lv_obj_t *)setupFields[FIELD_STATION_NAME]), sizeof(configData.stationName));
    strlcpy(configData.wifiSsid, lv_textarea_get_text((lv_obj_t *)setupFields[FIELD_WIFI_SSID]), sizeof(configData.wifiSsid));
    strlcpy(configData.wifiPassword, lv_textarea_get_text((lv_obj_t *)setupFields[FIELD_WIFI_PASSWORD]), sizeof(configData.wifiPassword));
    strlcpy(configData.backendUrl, lv_textarea_get_text((lv_obj_t *)setupFields[FIELD_BACKEND_URL]), sizeof(configData.backendUrl));
    strlcpy(configData.authToken, lv_textarea_get_text((lv_obj_t *)setupFields[FIELD_AUTH_TOKEN]), sizeof(configData.authToken));
    configData.mqttPort = 1883;
    saveConfig();
    if (connectWifi()) {
      postPanelRegistration();
      syncRemoteConfig();
    }
    if (takeState()) {
      setMutexText(runtimeState.backendLine, sizeof(runtimeState.backendLine), "Setup saved");
      releaseState();
    }
    configLoaded = strlen(configData.deviceId) > 0 && strlen(configData.backendUrl) > 0;
    if (configLoaded) {
      setupMode = false;
      showMainScreen();
    }
  }, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *saveLabel = lv_label_create(saveBtn);
  lv_label_set_text(saveLabel, "Save");
  lv_obj_center(saveLabel);

  lv_obj_t *clearBtn = lv_btn_create(buttons);
  lv_obj_set_size(clearBtn, 68, 24);
  lv_obj_add_event_cb(clearBtn, [](lv_event_t *) {
    memset(&configData, 0, sizeof(configData));
    for (int i = 0; i < FIELD_COUNT; i++) {
      lv_textarea_set_text((lv_obj_t *)setupFields[i], "");
    }
    lv_label_set_text(setupStatusLabel, "Cleared");
  }, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *clearLabel = lv_label_create(clearBtn);
  lv_label_set_text(clearLabel, "Clear");
  lv_obj_center(clearLabel);

  setupStatusLabel = lv_label_create(setupScreen);
  lv_label_set_text(setupStatusLabel, "Fill the panel binding info");
  lv_obj_align(setupStatusLabel, LV_ALIGN_BOTTOM_MID, 0, -124);
}

static void refreshTaskButtons() {
  for (uint8_t i = 0; i < MAX_UI_TASKS; i++) {
    if (!taskButtons[i]) continue;
    if (i < configData.taskCount) {
      lv_obj_clear_flag(taskButtons[i], LV_OBJ_FLAG_HIDDEN);
      lv_obj_t *label = lv_obj_get_child(taskButtons[i], 0);
      if (label) lv_label_set_text(label, configData.taskPoints[i].name);
      if (runtimeState.selectedTaskIndex == (int)i) {
        lv_obj_add_state(taskButtons[i], LV_STATE_CHECKED);
      } else {
        lv_obj_clear_state(taskButtons[i], LV_STATE_CHECKED);
      }
    } else {
      lv_obj_add_flag(taskButtons[i], LV_OBJ_FLAG_HIDDEN);
    }
  }
}

static void buildMainScreen() {
  mainScreen = lv_obj_create(nullptr);
  lv_obj_clear_flag(mainScreen, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_pad_all(mainScreen, 6, 0);

  lv_obj_t *title = lv_label_create(mainScreen);
  lv_label_set_text(title, strlen(configData.displayName) ? configData.displayName : "Robot Panel");
  lv_obj_align(title, LV_ALIGN_TOP_LEFT, 2, 0);

  stationLabel = lv_label_create(mainScreen);
  lv_label_set_text(stationLabel, "Station");
  lv_obj_align(stationLabel, LV_ALIGN_TOP_LEFT, 2, 18);

  networkLabel = lv_label_create(mainScreen);
  lv_label_set_text(networkLabel, "Wi-Fi: disconnected");
  lv_obj_align(networkLabel, LV_ALIGN_TOP_LEFT, 2, 38);

  backendLabel = lv_label_create(mainScreen);
  lv_label_set_text(backendLabel, "Backend: idle");
  lv_obj_align(backendLabel, LV_ALIGN_TOP_LEFT, 2, 56);

  robotLabel = lv_label_create(mainScreen);
  lv_label_set_text(robotLabel, "Robot: idle");
  lv_obj_align(robotLabel, LV_ALIGN_TOP_LEFT, 2, 74);

  taskStatusLabel = lv_label_create(mainScreen);
  lv_label_set_text(taskStatusLabel, "Task: none");
  lv_obj_align(taskStatusLabel, LV_ALIGN_TOP_LEFT, 2, 92);

  taskListContainer = lv_obj_create(mainScreen);
  lv_obj_set_size(taskListContainer, 228, 82);
  lv_obj_align(taskListContainer, LV_ALIGN_TOP_MID, 0, 112);
  lv_obj_set_style_pad_all(taskListContainer, 4, 0);
  lv_obj_set_style_pad_row(taskListContainer, 4, 0);
  lv_obj_set_style_pad_column(taskListContainer, 4, 0);
  lv_obj_set_flex_flow(taskListContainer, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_scrollbar_mode(taskListContainer, LV_SCROLLBAR_MODE_AUTO);

  for (uint8_t i = 0; i < MAX_UI_TASKS; i++) {
    taskButtons[i] = lv_btn_create(taskListContainer);
    lv_obj_set_size(taskButtons[i], 104, 34);
    lv_obj_add_flag(taskButtons[i], LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(taskButtons[i], onTaskButton, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    lv_obj_t *label = lv_label_create(taskButtons[i]);
    lv_label_set_text(label, "--");
    lv_obj_center(label);
  }

  callButton = lv_btn_create(mainScreen);
  lv_obj_set_size(callButton, 72, 26);
  lv_obj_align(callButton, LV_ALIGN_BOTTOM_LEFT, 4, -4);
  lv_obj_add_event_cb(callButton, onCallRobot, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *callLabel = lv_label_create(callButton);
  lv_label_set_text(callLabel, "Call");
  lv_obj_center(callLabel);

  dispatchButton = lv_btn_create(mainScreen);
  lv_obj_set_size(dispatchButton, 72, 26);
  lv_obj_align(dispatchButton, LV_ALIGN_BOTTOM_MID, 0, -4);
  lv_obj_add_event_cb(dispatchButton, onDispatch, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *dispatchLabel = lv_label_create(dispatchButton);
  lv_label_set_text(dispatchLabel, "Dispatch");
  lv_obj_center(dispatchLabel);

  refreshButton = lv_btn_create(mainScreen);
  lv_obj_set_size(refreshButton, 72, 26);
  lv_obj_align(refreshButton, LV_ALIGN_BOTTOM_RIGHT, -4, -4);
  lv_obj_add_event_cb(refreshButton, onRefresh, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *refreshLabel = lv_label_create(refreshButton);
  lv_label_set_text(refreshLabel, "Refresh");
  lv_obj_center(refreshLabel);

  configButton = lv_btn_create(mainScreen);
  lv_obj_set_size(configButton, 36, 20);
  lv_obj_align(configButton, LV_ALIGN_BOTTOM_RIGHT, -4, -32);
  lv_obj_add_event_cb(configButton, onConfigScreen, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *configLabel = lv_label_create(configButton);
  lv_label_set_text(configLabel, "Cfg");
  lv_obj_center(configLabel);

  refreshTaskButtons();
}

static void showSetupScreen() {
  setupMode = true;
  lv_scr_load_anim(setupScreen, LV_SCR_LOAD_ANIM_FADE_ON, 200, 0, false);
  if (takeState()) {
    setMutexText(runtimeState.backendLine, sizeof(runtimeState.backendLine), "Setup mode");
    releaseState();
  }
}

static void showMainScreen() {
  setupMode = false;
  lv_scr_load_anim(mainScreen, LV_SCR_LOAD_ANIM_MOVE_LEFT, 200, 0, false);
}

static void copyConfigToFields() {
  lv_textarea_set_text((lv_obj_t *)setupFields[FIELD_DEVICE], configData.deviceId);
  lv_textarea_set_text((lv_obj_t *)setupFields[FIELD_STATION_ID], configData.stationId);
  lv_textarea_set_text((lv_obj_t *)setupFields[FIELD_STATION_NAME], configData.stationName);
  lv_textarea_set_text((lv_obj_t *)setupFields[FIELD_WIFI_SSID], configData.wifiSsid);
  lv_textarea_set_text((lv_obj_t *)setupFields[FIELD_WIFI_PASSWORD], configData.wifiPassword);
  lv_textarea_set_text((lv_obj_t *)setupFields[FIELD_BACKEND_URL], configData.backendUrl);
  lv_textarea_set_text((lv_obj_t *)setupFields[FIELD_AUTH_TOKEN], configData.authToken);
}

static void setUiFromRuntime() {
  if (!takeState()) return;
  lv_label_set_text(networkLabel, runtimeState.networkLine);
  lv_label_set_text(backendLabel, runtimeState.backendLine);
  lv_label_set_text(robotLabel, runtimeState.robotLine);
  lv_label_set_text(taskStatusLabel, runtimeState.taskLine);
  releaseState();
}

static void setupAppUi() {
  buildSetupScreen();
  buildMainScreen();
  copyConfigToFields();
  if (configLoaded) {
    showMainScreen();
  } else {
    showSetupScreen();
  }
}

static void updateNetworkStatusLabels() {
  if (WiFi.status() == WL_CONNECTED) {
    if (takeState()) {
      snprintf(runtimeState.networkLine, sizeof(runtimeState.networkLine), "Wi-Fi: %s", WiFi.localIP().toString().c_str());
      releaseState();
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  randomSeed(esp_random());
  pinMode(BACKLIGHT_PIN, OUTPUT);
  digitalWrite(BACKLIGHT_PIN, HIGH);

  stateMutex = xSemaphoreCreateMutex();
  initRuntimeState();

  tft.init();
  tft.initDMA();
  tft.startWrite();
  touch.begin();

  lv_init();
  lv_disp_draw_buf_init(&drawBuf, drawBuf1, drawBuf2, SCREEN_W * DRAW_BUF_ROWS);

  static lv_disp_drv_t dispDrv;
  lv_disp_drv_init(&dispDrv);
  dispDrv.hor_res = SCREEN_W;
  dispDrv.ver_res = SCREEN_H;
  dispDrv.flush_cb = [](lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p) {
    if (tft.getStartCount() == 0) {
      tft.endWrite();
    }
    tft.pushImageDMA(area->x1, area->y1, area->x2 - area->x1 + 1, area->y2 - area->y1 + 1, (lgfx::swap565_t *)&color_p->full);
    lv_disp_flush_ready(disp);
  };
  dispDrv.draw_buf = &drawBuf;
  lv_disp_drv_register(&dispDrv);

  static lv_indev_drv_t indevDrv;
  lv_indev_drv_init(&indevDrv);
  indevDrv.type = LV_INDEV_TYPE_POINTER;
  indevDrv.read_cb = [](lv_indev_drv_t *, lv_indev_data_t *data) {
    uint16_t x = 0, y = 0;
    uint8_t gesture = 0;
    if (touch.getTouch(&x, &y, &gesture)) {
      data->state = LV_INDEV_STATE_PR;
      data->point.x = x;
      data->point.y = y;
    } else {
      data->state = LV_INDEV_STATE_REL;
    }
  };
  lv_indev_drv_register(&indevDrv);

  loadConfig();
  if (configLoaded) {
    updateRuntimeNetwork(false, false, "Loading config");
    connectWifi();
    syncRemoteConfig();
    postPanelRegistration();
  } else {
    fillDemoFields();
  }

  setupAppUi();
  xTaskCreatePinnedToCore(networkTask, "networkTask", 6144, nullptr, 1, &networkTaskHandle, 0);
}

void loop() {
  lv_timer_handler();
  if (millis() - lastUiPoll > 200) {
    lastUiPoll = millis();
    updateNetworkStatusLabels();
    setUiFromRuntime();
    if (mainScreen && !setupMode) {
      if (takeState()) {
        bool wifi = runtimeState.wifiConnected;
        bool mqtt = runtimeState.mqttConnected;
        releaseState();
        if (!wifi) {
          lv_label_set_text(networkLabel, "Wi-Fi: reconnecting");
        }
        if (!mqtt) {
          lv_label_set_text(backendLabel, "Backend: offline");
        }
      }
    }
  }
  delay(5);
}
