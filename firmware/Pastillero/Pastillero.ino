// Pastillero ESP32-S3
// Firmware para dispensador de pastillas con control por HTTP y NTP

#include <Stepper.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include "time.h"
#include <SPIFFS.h>
#include "secrets.h"


// Offset de zona horaria en segundos (ej. -10800 = UTC-3)
const long  gmtOffset_sec = -10800;
const int   daylightOffset_sec = 3600;
const char* ntpServer = "pool.ntp.org";

// Servidor HTTP para la API REST
WebServer server(80);

// Pines del hardware
struct PillAlarm { int hour; int minute; int compartment; bool active; bool triggeredToday; };
#define MAX_ALARMS 10
PillAlarm schedule[MAX_ALARMS];

const int MOTOR_PIN_1 = 17;
const int MOTOR_PIN_2 = 16;
const int MOTOR_PIN_3 = 15;
const int MOTOR_PIN_4 = 7;
const int LED_PINS[3] = {4, 5, 6};
const int ENDSTOP_PINS[3] = {10, 11, 12};
const int STOP_BUTTON_PIN = 13;
const int BUZZER_PIN = 35;

const int STEPS_PER_REV = 2048;
const int STEPS_PER_COMP = STEPS_PER_REV / 3;
// Motor paso a paso (28BYJ-48 / 2048 pasos por revolución)
Stepper myStepper(STEPS_PER_REV, MOTOR_PIN_1, MOTOR_PIN_3, MOTOR_PIN_2, MOTOR_PIN_4);

// Estado de ejecución
int currentCompartment = 0;
int targetCompartment = 0;
bool isAlarmActive = false;
struct tm timeinfo;
unsigned long lastBlinkTime = 0;
bool blinkState = false;
bool isTestMode = false;
int testIndex = 0;
int posSteps[3] = {0, STEPS_PER_COMP, STEPS_PER_COMP*2};
long currentPositionSteps = 0;
bool lastEndstopPressed[3] = {false, false, false};

// Declaración de handlers HTTP y utilidades
void handleGetAlarms();
void handleGetHistory();
void handleStartTest();
void handleStopTest();
void handleConfigSteps();
void handleStatus();
void appendHistory(int compartment);
void saveSteps();
void loadSteps();
void saveHistory();
void loadHistory();
void handleGetTime();

StaticJsonDocument<2048> historyDoc;

void moveToCompartment(int target);
void handleAlarmActive();
void startAlarm(int compartment);
void stopAlarm();
void checkSchedule();
bool debouncedEndstopPressed(int idx);
// Configuración de los finales de carrera
// ENDSTOP_USE_PULLUP: true indica que se usa INPUT_PULLUP
const bool ENDSTOP_USE_PULLUP = true;
// ENDSTOP_NORMALLY_CLOSED: true si el interruptor está cerrado en reposo (NC)
const bool ENDSTOP_NORMALLY_CLOSED = true;
// ENDSTOP_TRIGGER_ON_RELEASE: true para detectar PRESIONADO->LIBERADO como evento
const bool ENDSTOP_TRIGGER_ON_RELEASE = true;

// Devuelve true si el final de carrera está en estado 'abierto' (compartimiento abierto)
bool isEndstopOpened(int idx) {
  if (idx < 0 || idx > 2) return false;
  int pin = ENDSTOP_PINS[idx];
  const int samples = 5;
  int openedCount = 0;
  for (int i = 0; i < samples; ++i) {
    int v = digitalRead(pin);
    bool openedRaw = ENDSTOP_USE_PULLUP ? (v == HIGH) : (v == LOW);
    if (openedRaw) openedCount++;
    delay(10);
  }
  bool opened = (openedCount >= (samples/2 + 1));
  return ENDSTOP_NORMALLY_CLOSED ? opened : !opened;
}

// Recibe alarmas desde la app (JSON) y las carga en la tabla de alarmas
void handleUpdateAlarms() {
  if (!server.hasArg("plain")) { server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"No data\"}"); return; }

  String body = server.arg("plain");
  StaticJsonDocument<1024> doc;
  auto err = deserializeJson(doc, body);
  if (err) { server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"Bad JSON\"}"); return; }

  for (int i = 0; i < MAX_ALARMS; ++i) schedule[i].active = false;

  if (!doc.containsKey("alarms") || !doc["alarms"].is<JsonArray>()) {
    server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"Missing alarms array\"}");
    return;
  }

  JsonArray alarms = doc["alarms"].as<JsonArray>();
  int count = 0;
  for (JsonObject a : alarms) {
    if (count >= MAX_ALARMS) break;
    schedule[count].hour = a["h"] | 0;
    schedule[count].minute = a["m"] | 0;
    schedule[count].compartment = a["c"] | 0;
    schedule[count].active = true;
    schedule[count].triggeredToday = false;
    ++count;
  }

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", "{\"status\":\"ok\",\"msg\":\"Alarmas actualizadas\"}");
}

// Devuelve las alarmas configuradas en formato JSON
void handleGetAlarms() {
  StaticJsonDocument<512> doc;
  JsonArray arr = doc.createNestedArray("alarms");
  for (int i = 0; i < MAX_ALARMS; ++i) {
    if (!schedule[i].active) continue;
    JsonObject a = arr.createNestedObject();
    a["h"] = schedule[i].hour;
    a["m"] = schedule[i].minute;
    a["c"] = schedule[i].compartment;
  }
  String out;
  serializeJson(doc, out);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", out);
}

// Devuelve el historial de eventos (tomas de pastillas)
void handleGetHistory() {
  String out;
  serializeJson(historyDoc, out);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", out);
}

// Inicia el modo de prueba: recorre compartimientos para verificar finales
void handleStartTest() {
  isTestMode = true; testIndex = 0;
  delay(50);
  for (int i = 0; i < 3; ++i) {
    lastEndstopPressed[i] = debouncedEndstopPressed(i);
  }
  startAlarm(testIndex);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", "{\"status\":\"ok\",\"msg\":\"Test iniciado\"}");
}

// Detiene el modo de prueba y mueve al siguiente compartimiento
void handleStopTest() {
  digitalWrite(BUZZER_PIN, LOW);
  for (int i = 0; i < 3; ++i) digitalWrite(LED_PINS[i], LOW);

  isTestMode = false;

  if (isAlarmActive) {
    stopAlarm();
  }

  int next = (currentCompartment + 1) % 3;
  moveToCompartment(next);

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", "{\"status\":\"ok\",\"msg\":\"Test detenido\"}");
}

// Configura las posiciones (en pasos) de cada compartimiento
void handleConfigSteps() {
  if (!server.hasArg("plain")) { server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"No data\"}"); return; }
  String body = server.arg("plain");
  StaticJsonDocument<256> doc;
  if (deserializeJson(doc, body)) { server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"Bad JSON\"}"); return; }
  JsonArray arr = doc["steps"].as<JsonArray>();
  for (int i = 0; i < 3 && i < arr.size(); ++i) posSteps[i] = arr[i] | (STEPS_PER_COMP * i);
  saveSteps();
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", "{\"status\":\"ok\",\"msg\":\"Steps guardados\"}");
}

// Mueve el motor un número relativo de pasos (API)
void handleMoveRel() {
  if (!server.hasArg("plain")) { server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"No data\"}"); return; }
  String body = server.arg("plain");
  StaticJsonDocument<128> doc;
  if (deserializeJson(doc, body)) { server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"Bad JSON\"}"); return; }
  int steps = doc["steps"] | 0;
  if (steps != 0) {
    myStepper.step(steps);
    currentPositionSteps += steps;
  }
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", "{\"status\":\"ok\"}");
}

// Guarda la posición actual del motor como referencia para un compartimiento
void handleSavePos() {
  if (!server.hasArg("plain")) { server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"No data\"}"); return; }
  String body = server.arg("plain");
  StaticJsonDocument<128> doc;
  if (deserializeJson(doc, body)) { server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"Bad JSON\"}"); return; }
  int comp = doc["comp"] | -1;
  if (comp < 0 || comp > 2) { server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"Invalid comp\"}"); return; }
  posSteps[comp] = (int)currentPositionSteps;
  saveSteps();
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", "{\"status\":\"ok\"}");
}

// Devuelve posición actual y posiciones guardadas
void handleGetPos() {
  StaticJsonDocument<256> doc;
  doc["currentPosition"] = currentPositionSteps;
  JsonArray arr = doc.createNestedArray("posSteps");
  for (int i = 0; i < 3; ++i) arr.add(posSteps[i]);
  String out; serializeJson(doc, out);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", out);
}

// Devuelve estado general: IP, compartimiento actual, alarma y tiempo hasta la próxima
void handleStatus() {
  StaticJsonDocument<512> doc;
  doc["ip"] = WiFi.localIP().toString();
  doc["currentCompartment"] = currentCompartment;
  doc["isAlarmActive"] = isAlarmActive;
  doc["isTestMode"] = isTestMode;
  long secsToNext = -1;
  time_t nowt = time(NULL);
  struct tm tnow;
  localtime_r(&nowt, &tnow);
  for (int i = 0; i < MAX_ALARMS; ++i) {
    if (!schedule[i].active) continue;
    struct tm alarmTm = tnow;
    alarmTm.tm_hour = schedule[i].hour; alarmTm.tm_min = schedule[i].minute; alarmTm.tm_sec = 0;
    time_t at = mktime(&alarmTm);
    if (at < nowt) at += 24*3600;
    long diff = (long)difftime(at, nowt);
    if (secsToNext == -1 || diff < secsToNext) secsToNext = diff;
  }
  doc["secsToNext"] = secsToNext;
  String out; serializeJson(doc, out);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", out);
}

// Devuelve la hora actual sincronizada por NTP
void handleGetTime() {
  StaticJsonDocument<256> doc;
  if (getLocalTime(&timeinfo)) {
    char buf[64]; strftime(buf, sizeof(buf), "%c", &timeinfo);
    doc["ok"] = true;
    doc["time_str"] = buf;
    doc["hour"] = timeinfo.tm_hour;
    doc["min"] = timeinfo.tm_min;
    doc["sec"] = timeinfo.tm_sec;
    doc["epoch"] = time(NULL);
  } else {
    doc["ok"] = false;
    doc["msg"] = "No time yet";
  }
  String out; serializeJson(doc, out);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", out);
}

// Añade un evento al historial indicando el compartimiento tomado
void appendHistory(int compartment) {
  JsonArray arr;
  if (historyDoc.containsKey("events") && historyDoc["events"].is<JsonArray>()) arr = historyDoc["events"].as<JsonArray>();
  else arr = historyDoc.createNestedArray("events");
  JsonObject e = arr.createNestedObject();
  e["compartment"] = compartment;
  time_t nowt = time(NULL);
  e["ts"] = nowt;
  saveHistory();
}

// Persiste `posSteps` en SPIFFS
void saveSteps() {
  StaticJsonDocument<256> doc;
  JsonArray arr = doc.createNestedArray("steps");
  for (int i = 0; i < 3; ++i) arr.add(posSteps[i]);
  File f = SPIFFS.open("/steps.json", FILE_WRITE);
  if (f) { serializeJson(doc, f); f.close(); }
}

// Carga `posSteps` desde SPIFFS si existe
void loadSteps() {
  if (!SPIFFS.exists("/steps.json")) return;
  File f = SPIFFS.open("/steps.json", FILE_READ);
  if (!f) return;
  StaticJsonDocument<256> doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) return;
  JsonArray arr = doc["steps"].as<JsonArray>();
  for (int i = 0; i < 3 && i < arr.size(); ++i) posSteps[i] = arr[i] | (STEPS_PER_COMP * i);
}

// Guarda el historial en SPIFFS
void saveHistory() {
  File f = SPIFFS.open("/history.json", FILE_WRITE);
  if (f) { serializeJson(historyDoc, f); f.close(); }
}

// Carga historial desde SPIFFS
void loadHistory() {
  if (!SPIFFS.exists("/history.json")) return;
  File f = SPIFFS.open("/history.json", FILE_READ);
  if (!f) return;
  DeserializationError err = deserializeJson(historyDoc, f);
  f.close();
  if (err) historyDoc.clear();
}

// Inicializa pines, WiFi, NTP, SPIFFS y servidor HTTP
void setup() {
  Serial.begin(115200);

  for (int i = 0; i < 3; ++i) {
    pinMode(LED_PINS[i], OUTPUT); digitalWrite(LED_PINS[i], LOW);
    if (ENDSTOP_USE_PULLUP) pinMode(ENDSTOP_PINS[i], INPUT_PULLUP);
    else pinMode(ENDSTOP_PINS[i], INPUT_PULLDOWN);
  }
  pinMode(BUZZER_PIN, OUTPUT); digitalWrite(BUZZER_PIN, LOW);
  pinMode(STOP_BUTTON_PIN, INPUT_PULLUP);

  myStepper.setSpeed(12);

  pinMode(MOTOR_PIN_1, OUTPUT); digitalWrite(MOTOR_PIN_1, LOW);
  pinMode(MOTOR_PIN_2, OUTPUT); digitalWrite(MOTOR_PIN_2, LOW);
  pinMode(MOTOR_PIN_3, OUTPUT); digitalWrite(MOTOR_PIN_3, LOW);
  pinMode(MOTOR_PIN_4, OUTPUT); digitalWrite(MOTOR_PIN_4, LOW);

  delay(50);
  for (int i = 0; i < 3; ++i) {
    lastEndstopPressed[i] = debouncedEndstopPressed(i);
  }
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);
  Serial.print("Conectando WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print('.'); }
  Serial.println(); Serial.print("IP: "); Serial.println(WiFi.localIP());

  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);

  Serial.println("Sincronizando hora NTP...");
  bool gotTime = false;
  for (int i = 0; i < 20; ++i) {
    if (getLocalTime(&timeinfo)) {
      char buf[64];
      strftime(buf, sizeof(buf), "%c", &timeinfo);
      Serial.printf("Hora obtenida: %s\n", buf);
      gotTime = true;
      break;
    }
    delay(500);
    Serial.print('.');
  }
  if (!gotTime) Serial.println("\nWarning: no se obtuvo hora NTP todavía. Las alarmas no funcionarán hasta sincronizar.");

  if (!SPIFFS.begin(true)) Serial.println("SPIFFS mount failed");
  loadSteps();
  loadHistory();

  server.on("/update_alarms", HTTP_POST, handleUpdateAlarms);
  server.on("/alarms", HTTP_GET, handleGetAlarms);
  server.on("/history", HTTP_GET, handleGetHistory);
  server.on("/start_test", HTTP_POST, handleStartTest);
  server.on("/stop_test", HTTP_POST, handleStopTest);
  server.on("/config_steps", HTTP_POST, handleConfigSteps);
  server.on("/move_rel", HTTP_POST, handleMoveRel);
  server.on("/save_pos", HTTP_POST, handleSavePos);
  server.on("/pos", HTTP_GET, handleGetPos);
  server.on("/time", HTTP_GET, handleGetTime);
  server.on("/status", HTTP_GET, handleStatus);
  server.onNotFound([](){
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.sendHeader("Access-Control-Allow-Methods", "GET,POST,OPTIONS");
    server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
    if (server.method() == HTTP_OPTIONS) server.send(204);
    else server.send(404);
  });
  server.begin();
}

// Bucle principal: atiende HTTP, comandos por Serial y chequea alarmas
void loop() {
  server.handleClient();

  if (Serial.available() > 0) {
    char command = Serial.read();
    if (command == 'L' || command == 'l') {
      digitalWrite(BUZZER_PIN, HIGH);
      for (int i = 0; i < 3; ++i) digitalWrite(LED_PINS[i], HIGH);
      delay(500);
      digitalWrite(BUZZER_PIN, LOW);
      for (int i = 0; i < 3; ++i) digitalWrite(LED_PINS[i], LOW);
    } else if (command == 'M' || command == 'm') {
      int next = (currentCompartment + 1) % 3; moveToCompartment(next);
    }
  }

  if (isAlarmActive) handleAlarmActive();
  else if (getLocalTime(&timeinfo)) checkSchedule();

  delay(10);
}

// Revisa si alguna alarma coincide con la hora actual y la activa
void checkSchedule() {
  if (timeinfo.tm_hour == 0 && timeinfo.tm_min == 0 && timeinfo.tm_sec < 5) {
    for (int i = 0; i < MAX_ALARMS; ++i) schedule[i].triggeredToday = false;
  }
  for (int i = 0; i < MAX_ALARMS; ++i) {
    if (schedule[i].active && !schedule[i].triggeredToday) {
      if (schedule[i].hour == timeinfo.tm_hour && schedule[i].minute == timeinfo.tm_min) {
        schedule[i].triggeredToday = true;
        startAlarm(schedule[i].compartment);
      }
    }
  }
}

// Mueve al compartimiento objetivo y activa la alarma (buzzer/LEDs)
void startAlarm(int compartment) {
  targetCompartment = compartment;
  moveToCompartment(compartment);
  delay(80);
  lastEndstopPressed[compartment] = debouncedEndstopPressed(compartment);
  isAlarmActive = true; blinkState = false;
}

// Función que se ejecuta mientras la alarma está activa: parpadeo y detección de finales
void handleAlarmActive() {
  if (millis() - lastBlinkTime >= 500) {
    lastBlinkTime = millis(); blinkState = !blinkState;
    int st = blinkState ? HIGH : LOW; digitalWrite(BUZZER_PIN, st);
    for (int i = 0; i < 3; ++i) digitalWrite(LED_PINS[i], st);
  }
  int stopBtn = digitalRead(STOP_BUTTON_PIN);
  bool stopBtnPressed = (stopBtn == LOW);
  if (stopBtnPressed) {
    stopAlarm();
    return;
  }
  bool currentPressed = debouncedEndstopPressed(targetCompartment);

  bool edgeDetected = false;
  if (ENDSTOP_TRIGGER_ON_RELEASE) {
    if (lastEndstopPressed[targetCompartment] && !currentPressed) edgeDetected = true;
  } else {
    if (!lastEndstopPressed[targetCompartment] && currentPressed) edgeDetected = true;
  }

  if (edgeDetected) {
    delay(150);
    bool confirm = debouncedEndstopPressed(targetCompartment);
    bool confirmedEdge = false;
    if (ENDSTOP_TRIGGER_ON_RELEASE) confirmedEdge = lastEndstopPressed[targetCompartment] && !confirm;
    else confirmedEdge = !lastEndstopPressed[targetCompartment] && confirm;
    if (confirmedEdge) {
      stopAlarm();
      lastEndstopPressed[targetCompartment] = confirm;
      return;
    }
  }
  lastEndstopPressed[targetCompartment] = currentPressed;
}

// Detiene la alarma y registra la toma en el historial
void stopAlarm() {
  isAlarmActive = false; digitalWrite(BUZZER_PIN, LOW);
  for (int i = 0; i < 3; ++i) digitalWrite(LED_PINS[i], LOW);
  appendHistory(targetCompartment);

  if (isTestMode) {
    testIndex = targetCompartment + 1;
    if (testIndex < 3) {
      startAlarm(testIndex);
    } else {
      isTestMode = false;
    }
  }
}

// Mueve el motor a la posición absoluta del compartimiento indicado
void moveToCompartment(int target) {
  long desiredPos = posSteps[target];
  long delta = desiredPos - currentPositionSteps;
  if (delta != 0) {
    myStepper.step((int)delta);
    currentPositionSteps += delta;
    digitalWrite(MOTOR_PIN_1, LOW); digitalWrite(MOTOR_PIN_2, LOW); digitalWrite(MOTOR_PIN_3, LOW); digitalWrite(MOTOR_PIN_4, LOW);
  }
  currentCompartment = target;
}

// Lectura antirrebote del final de carrera: devuelve true si está 'presionado' (cerrado)
bool debouncedEndstopPressed(int idx) {
  if (idx < 0 || idx > 2) return false;
  int pin = ENDSTOP_PINS[idx];
  const int samples = 5;
  int pressedCount = 0;
  for (int i = 0; i < samples; ++i) {
    int v = digitalRead(pin);
    bool pressedRaw;
    if (ENDSTOP_USE_PULLUP) {
      pressedRaw = (v == LOW);
    } else {
      pressedRaw = (v == HIGH);
    }
    if (pressedRaw) pressedCount++;
    delay(8);
  }
  return (pressedCount >= (samples/2 + 1));
}