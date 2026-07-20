#pragma once

#include <Arduino.h>

static constexpr uint8_t kMaxTaskPoints = 8;

struct TaskPoint {
  char id[32];
  char name[32];
  char description[64];
};

struct PanelConfig {
  char deviceId[32];
  char stationId[32];
  char stationName[48];
  char wifiSsid[48];
  char wifiPassword[64];
  char backendUrl[96];
  char authToken[64];
  char mqttHost[64];
  uint16_t mqttPort;
  char displayName[48];
  TaskPoint taskPoints[kMaxTaskPoints];
  uint8_t taskCount;
};

struct RuntimeState {
  bool wifiConnected;
  bool mqttConnected;
  bool configReady;
  bool taskPending;
  int selectedTaskIndex;
  char networkLine[64];
  char backendLine[96];
  char robotLine[64];
  char taskLine[96];
  char taskId[64];
  char lastError[96];
  char selectedTaskName[48];
  char selectedTaskId[32];
  char currentStatus[24];
  char currentMessage[96];
};

