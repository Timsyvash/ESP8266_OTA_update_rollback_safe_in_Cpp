#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#include <WiFiUdp.h>
#include <ArduinoOTA.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>

// Налаштування Wi-Fi
#ifndef STASSID
#define STASSID ""
#define STAPSK ""
#endif

static const char *WIFI_SSID = STASSID;
static const char *WIFI_PASS = STAPSK;

// Налаштування MQTT
static const char *MQTT_HOST = "192.168.0.181";
static const uint16_t MQTT_PORT = 1883;
static const char *MQTT_CLIENT_ID = "d1-mini-lcd1602";

static const char *TOPIC_STATUS = "d1-mini/status";
static const char *TOPIC_TELEMETRY = "d1-mini/telemetry";
static const char *TOPIC_CMD = "d1-mini/cmd";

// Параметри LCD 16x2 та таймінги (без delay())
static const uint8_t LCD_ADDR = 0x27; // За потреби змініть на 0x3F
static const uint8_t LCD_COLS = 16;
static const uint8_t LCD_ROWS = 2;

static const char *FW_VERSION = "v1.2-LCD1602";
static const unsigned long BLINK_DELAY_MS = 1000;
static const unsigned long TELEMETRY_INTERVAL_MS = 5000;
static const unsigned long MQTT_RECONNECT_INTERVAL_MS = 3000;
static const unsigned long WIFI_RETRY_INTERVAL_MS = 500;
static const unsigned long WIFI_TIMEOUT_MS = 20000;
static const unsigned long FAIL_RESTART_DELAY_MS = 5000;
static const unsigned long LCD_REFRESH_MS = 1000;
static const unsigned long LCD_PAGE_SWITCH_MS = 3000;

LiquidCrystal_I2C lcd(LCD_ADDR, LCD_COLS, LCD_ROWS);
WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

enum NetState
{
  WIFI_CONNECTING,
  WIFI_READY,
  WIFI_FAILED_WAIT
};

NetState netState = WIFI_CONNECTING;

unsigned long lastBlinkMs = 0;
unsigned long wifiStartMs = 0;
unsigned long lastWifiDotMs = 0;
unsigned long failWaitStartMs = 0;
unsigned long lastMqttAttemptMs = 0;
unsigned long lastTelemetryMs = 0;
unsigned long lastLcdRefreshMs = 0;
unsigned long lastLcdPageMs = 0;

bool ledState = true;
bool otaStarted = false;
bool otaInProgress = false;
uint8_t lcdPage = 0; // 0: MQTT + RSSI / IP, 1: CMD / FW

String lastCmdStatus = "none";
int lastRssi = 0;

void printLcdLine(uint8_t row, const String &text)
{
  char lineBuf[LCD_COLS + 1];
  for (uint8_t i = 0; i < LCD_COLS; i++)
  {
    lineBuf[i] = (i < text.length()) ? text[i] : ' ';
  }
  lineBuf[LCD_COLS] = '\0';
  lcd.setCursor(0, row);
  lcd.print(lineBuf);
}

void renderLcdScreen()
{
  if (otaInProgress)
  {
    printLcdLine(0, "OTA UPDATING...");
    printLcdLine(1, "Please wait");
    return;
  }

  String ipText = (WiFi.status() == WL_CONNECTED)
                      ? WiFi.localIP().toString()
                      : "0.0.0.0";
  const char *mqttText = mqttClient.connected() ? "OK" : "NO";

  if (lcdPage == 0)
  {
    String r1 = "MQ:" + String(mqttText) + " R:" + String(lastRssi) + "dBm";
    printLcdLine(0, r1);
    printLcdLine(1, "IP:" + ipText);
  }
  else
  {
    printLcdLine(0, "CMD:" + lastCmdStatus);
    printLcdLine(1, "FW:" + String(FW_VERSION));
  }
}

void startWifiAttempt(unsigned long now)
{
  WiFi.disconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  wifiStartMs = now;
  lastWifiDotMs = now;
  netState = WIFI_CONNECTING;

  Serial.println("\n[WiFi] Connecting...");
  lastCmdStatus = "wifi_conn";
  renderLcdScreen();
}

void setupOtaOnce()
{
  if (otaStarted)
  {
    return;
  }
  otaStarted = true;

  ArduinoOTA.setHostname("d1-mini-lcd");

  ArduinoOTA.onStart([]()
                     {
    otaInProgress = true;
    String type = (ArduinoOTA.getCommand() == U_FLASH) ? "sketch" : "filesystem";
    Serial.println("[OTA] Start updating " + type);
    lastCmdStatus = "ota_start";
    if (mqttClient.connected())
    {
      mqttClient.publish(TOPIC_STATUS, "updating", true);
    }
    renderLcdScreen(); });

  ArduinoOTA.onEnd([]()
                   {
    otaInProgress = false;
    Serial.println("\n[OTA] End");
    lastCmdStatus = "ota_done";
    renderLcdScreen(); });

  // Не оновлюємо LCD у onProgress, щоб шина I2C не гальмувала прийом пакетів OTA
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total)
                        {
    if (total > 0)
    {
      Serial.printf("[OTA] Progress: %u%%\r", (progress * 100U) / total);
    } });

  ArduinoOTA.onError([](ota_error_t error)
                     {
    otaInProgress = false;
    Serial.printf("[OTA] Error[%u]: ", error);
    lastCmdStatus = "ota_err:" + String(error);
    renderLcdScreen(); });

  ArduinoOTA.begin();
  Serial.printf("[OTA] Ready on %s:8266\n", WiFi.localIP().toString().c_str());
}

void onMqttMessage(char *topic, byte *payload, unsigned int length)
{
  String cmd;
  cmd.reserve(length);
  for (unsigned int i = 0; i < length; i++)
  {
    cmd += static_cast<char>(payload[i]);
  }
  cmd.trim();

  Serial.printf("[MQTT] RX %s: %s\n", topic, cmd.c_str());

  if (String(topic) != TOPIC_CMD)
  {
    return;
  }

  if (cmd.equalsIgnoreCase("ping"))
  {
    mqttClient.publish(TOPIC_CMD, "pong", false);
    lastCmdStatus = "ping->pong";
    Serial.println("[MQTT] TX d1-mini/cmd: pong");
    renderLcdScreen();
  }
  else if (cmd.equalsIgnoreCase("reboot"))
  {
    lastCmdStatus = "rebooting";
    Serial.println("[CMD] Rebooting device...");
    renderLcdScreen();
    mqttClient.publish(TOPIC_STATUS, "offline", true);
    mqttClient.loop();
    ESP.restart();
  }
  else
  {
    lastCmdStatus = "unk:" + cmd.substring(0, 8);
    Serial.printf("[CMD] Unknown command: %s\n", cmd.c_str());
    renderLcdScreen();
  }
}

void ensureMqttConnected(unsigned long now)
{
  if (WiFi.status() != WL_CONNECTED)
  {
    return;
  }
  if (mqttClient.connected())
  {
    return;
  }
  if (now - lastMqttAttemptMs < MQTT_RECONNECT_INTERVAL_MS)
  {
    return;
  }
  lastMqttAttemptMs = now;

  Serial.printf("[MQTT] Connecting to %s:%u...\n", MQTT_HOST, MQTT_PORT);
  bool ok = mqttClient.connect(
      MQTT_CLIENT_ID,
      nullptr,
      nullptr,
      TOPIC_STATUS,
      1,
      true,
      "offline");

  if (ok)
  {
    Serial.println("[MQTT] Connected");
    mqttClient.publish(TOPIC_STATUS, "online", true);
    mqttClient.subscribe(TOPIC_CMD, 1);
    Serial.printf("[MQTT] Subscribed to %s\n", TOPIC_CMD);
    renderLcdScreen();
  }
  else
  {
    Serial.printf("[MQTT] Connect failed, rc=%d\n", mqttClient.state());
  }
}

void publishTelemetry(unsigned long now)
{
  if (!mqttClient.connected())
  {
    return;
  }

  lastRssi = WiFi.RSSI();

  JsonDocument doc;
  doc["device"] = "d1-mini";
  doc["fw"] = FW_VERSION;
  doc["ip"] = WiFi.localIP().toString();
  doc["rssi"] = lastRssi;
  doc["free_heap"] = ESP.getFreeHeap();
  doc["heap_frag"] = ESP.getHeapFragmentation();
  doc["last_cmd"] = lastCmdStatus;
  doc["uptime_ms"] = now;

  char buffer[300];
  size_t len = serializeJson(doc, buffer, sizeof(buffer));

  bool sent = mqttClient.publish(TOPIC_TELEMETRY, buffer, len);
  Serial.printf("[MQTT] TX %s (%u bytes): %s -> %s\n",
                TOPIC_TELEMETRY,
                static_cast<unsigned int>(len),
                buffer,
                sent ? "OK" : "FAIL");

  renderLcdScreen();
}

void updateNetwork(unsigned long now)
{
  switch (netState)
  {
  case WIFI_CONNECTING:
    if (WiFi.status() == WL_CONNECTED)
    {
      netState = WIFI_READY;
      lastRssi = WiFi.RSSI();
      setupOtaOnce();
      renderLcdScreen();
      break;
    }

    if (now - lastWifiDotMs >= WIFI_RETRY_INTERVAL_MS)
    {
      lastWifiDotMs = now;
      Serial.print(".");
    }

    if (now - wifiStartMs >= WIFI_TIMEOUT_MS)
    {
      Serial.println("\n[WiFi] Connection failed! Waiting before restart...");
      lastCmdStatus = "wifi_fail";
      failWaitStartMs = now;
      netState = WIFI_FAILED_WAIT;
      renderLcdScreen();
    }
    break;

  case WIFI_READY:
    if (WiFi.status() != WL_CONNECTED)
    {
      Serial.println("\n[WiFi] Lost connection, reconnecting...");
      otaStarted = false;
      startWifiAttempt(now);
      break;
    }

    if (!otaInProgress)
    {
      ArduinoOTA.handle();
      ensureMqttConnected(now);
      mqttClient.loop();

      if (now - lastTelemetryMs >= TELEMETRY_INTERVAL_MS)
      {
        lastTelemetryMs = now;
        publishTelemetry(now);
      }
    }
    else
    {
      ArduinoOTA.handle();
    }
    break;

  case WIFI_FAILED_WAIT:
    if (now - failWaitStartMs >= FAIL_RESTART_DELAY_MS)
    {
      ESP.restart();
    }
    break;
  }
}

void setup()
{
  Serial.begin(115200);

  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, ledState ? HIGH : LOW);

  // Апаратний I2C на Wemos D1 mini: SDA = GPIO4 (D2), SCL = GPIO5 (D1)
  Wire.begin();
  lcd.init();
  lcd.backlight();

  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
  mqttClient.setBufferSize(512);
  mqttClient.setCallback(onMqttMessage);

  unsigned long now = millis();
  lastBlinkMs = now;
  lastLcdRefreshMs = now;
  lastLcdPageMs = now;
  startWifiAttempt(now);
}

void loop()
{
  unsigned long now = millis();

  updateNetwork(now);

  if (now - lastBlinkMs >= BLINK_DELAY_MS)
  {
    lastBlinkMs = now;
    ledState = !ledState;
    digitalWrite(LED_BUILTIN, ledState ? HIGH : LOW);
  }

  if (!otaInProgress)
  {
    if (now - lastLcdPageMs >= LCD_PAGE_SWITCH_MS)
    {
      lastLcdPageMs = now;
      lcdPage = (lcdPage == 0) ? 1 : 0;
      renderLcdScreen();
    }
    else if (now - lastLcdRefreshMs >= LCD_REFRESH_MS)
    {
      lastLcdRefreshMs = now;
      if (WiFi.status() == WL_CONNECTED)
      {
        lastRssi = WiFi.RSSI();
      }
      renderLcdScreen();
    }
  }
}