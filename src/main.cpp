#include <Arduino.h>
#include <SPI.h>
#include <MFRC522.h>
#include <ESP32Servo.h>
#include <DHT.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <ArduinoJson.h>
#include <esp_task_wdt.h>

// --- PINS ---
#define RFID_SS_PIN     5
#define RFID_RST_PIN    22
#define SERVO_PIN  27
#define RAIN_PIN   32
#define BUZZER_PIN      25
#define DHT_PIN         4

#define FLAME_PIN       35
#define GAS_PIN         34

// --- WIFI ---
#define WIFI_SSID       "SSID2"
#define WIFI_PASSWORD   "!@#$%12345" 
#define SERVER_IP      "192.168.11.101"   // your PC IP
#define SERVER_PORT    3000

// --- CONFIG ---
#define DHT_TYPE        DHT11
#define SENSOR_INTERVAL 8000
#define GATE_HOLD_TIME  5000

// SG90: 0° = closed, 90° = open
const int GATE_CLOSED = 0;
const int GATE_OPEN   = 90;

const byte authorizedUIDs[][4] = {
  {0x63, 0xBB, 0x86, 0x50},
  {0x59, 0x6B, 0x5C, 0x18}
};
const int authorizedCount = sizeof(authorizedUIDs) / sizeof(authorizedUIDs[0]);

MFRC522 mfrc522(RFID_SS_PIN, RFID_RST_PIN);
Servo   gateServo;
DHT     dht(DHT_PIN, DHT_TYPE);

unsigned long lastSensorReadTime = 0;
unsigned long gateCloseTimer     = 0;
bool isGateOpen      = false;
bool emergencyActive = false;

// --- BUZZER (non-blocking) ---
unsigned long buzzerOffTime = 0;
bool buzzerActive = false;

void startBuzzer(int durationMs, int freqHz) {
  tone(BUZZER_PIN, freqHz);
  buzzerOffTime = millis() + durationMs;
  buzzerActive  = true;
}

void handleBuzzer() {
  if (buzzerActive && millis() >= buzzerOffTime) {
    if (!emergencyActive) noTone(BUZZER_PIN);
    buzzerActive = false;
  }
}

// --- HTTP TASK (Core 0) ---
struct HttpPayload { char body[512]; };
QueueHandle_t httpQueue;

void httpTask(void* pvParameters) {
  HttpPayload payload;
  while (true) {
    esp_task_wdt_reset();

    if (xQueueReceive(httpQueue, &payload, pdMS_TO_TICKS(200))) {
      if (WiFi.status() != WL_CONNECTED) {
        Serial.println("WiFi down — skipping");
        vTaskDelay(pdMS_TO_TICKS(1000));
        continue;
      }

      WiFiClient client;
      client.setTimeout(5);

      if (!client.connect(SERVER_IP, SERVER_PORT)) {
        Serial.println("❌ Server unreachable — check firewall");
        client.stop();
        vTaskDelay(pdMS_TO_TICKS(500));
        continue;
      }

      int len = strlen(payload.body);
      client.printf("POST /api/sentinel HTTP/1.1\r\n");
      client.printf("Host: %s:%d\r\n", SERVER_IP, SERVER_PORT);
      client.printf("Content-Type: application/json\r\n");
      client.printf("Content-Length: %d\r\n", len);
      client.printf("Connection: close\r\n\r\n");
      client.print(payload.body);

      unsigned long start = millis();
      while (client.connected() && millis() - start < 3000) {
        if (client.available()) {
          String line = client.readStringUntil('\n');
          if (line.startsWith("HTTP/1.1")) {
            Serial.printf("✅ %s\n", line.c_str());
            break;
          }
        }
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(10));
      }
      client.stop();
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void sendToServer(JsonDocument& doc) {
  HttpPayload payload;
  serializeJson(doc, payload.body, sizeof(payload.body));
  Serial.printf("Sending: %s\n", payload.body);
  xQueueSend(httpQueue, &payload, 0);
}

// --- WIFI ---
void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to %s", WIFI_SSID);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 20) {
    delay(500);
    Serial.print(".");
    tries++;
    esp_task_wdt_reset();
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\nWiFi OK — IP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\nWiFi failed — offline mode");
  }
}

// --- GATE ---
void openGate() {
  if (!isGateOpen) {
    Serial.println("ACCESS GRANTED — opening gate");
    startBuzzer(100, 2500);
    gateServo.write(GATE_OPEN);
    isGateOpen = true;
  }
  gateCloseTimer = millis() + GATE_HOLD_TIME;
}

void handleGateAutoClose() {
  if (isGateOpen && millis() >= gateCloseTimer) {
    Serial.println("Gate closing...");
    gateServo.write(GATE_CLOSED);
    isGateOpen = false;
    if (!emergencyActive) startBuzzer(250, 1200);
  }
}

// --- SENSORS ---
void readEnvironmentalSensors() {
  esp_task_wdt_reset();

  float humidity    = dht.readHumidity();
  float temperature = dht.readTemperature();
  int   rainValue   = analogRead(RAIN_PIN);
  int   flameValue  = analogRead(FLAME_PIN);
  int   gasValue    = analogRead(GAS_PIN);

  Serial.println("\n--- SENSOR REPORT ---");
  if (!isnan(temperature) && !isnan(humidity)) {
    Serial.printf("Temp: %.1f C  Humidity: %.1f%%\n", temperature, humidity);
  } else {
    Serial.println("WARNING: DHT11 read failed");
  }
  Serial.printf("Rain: %d  Flame: %d  Gas: %d\n", rainValue, flameValue, gasValue);

  emergencyActive = (flameValue < 1200 || gasValue > 2200);
  if (emergencyActive) {
    tone(BUZZER_PIN, 3300);
    Serial.println("EMERGENCY: Threat detected!");
  } else {
    if (!isGateOpen && !buzzerActive) noTone(BUZZER_PIN);
  }

  JsonDocument doc;
  doc["type"]        = "sensor";
  doc["temperature"] = isnan(temperature) ? 0.0f : temperature;
  doc["humidity"]    = isnan(humidity)    ? 0.0f : humidity;
  doc["rain"]        = rainValue;
  doc["flame"]       = flameValue;
  doc["gas"]         = gasValue;
  doc["emergency"]   = emergencyActive;
  sendToServer(doc);
}

// --- RFID ---
void handleRFIDScanner() {
  if (!mfrc522.PICC_IsNewCardPresent() || !mfrc522.PICC_ReadCardSerial()) return;

  char uid[12];
  snprintf(uid, sizeof(uid), "%02X %02X %02X %02X",
    mfrc522.uid.uidByte[0], mfrc522.uid.uidByte[1],
    mfrc522.uid.uidByte[2], mfrc522.uid.uidByte[3]);
  Serial.printf("Card UID: %s\n", uid);

  bool granted = false;
  for (int i = 0; i < authorizedCount; i++) {
    if (memcmp(mfrc522.uid.uidByte, authorizedUIDs[i], 4) == 0) {
      granted = true;
      break;
    }
  }

  JsonDocument doc;
  doc["type"]    = "access";
  doc["uid"]     = uid;
  doc["granted"] = granted;
  sendToServer(doc);

  if (granted) {
    openGate();
  } else {
    Serial.println("ACCESS DENIED");
    startBuzzer(200, 350);
  }

  mfrc522.PICC_HaltA();
  mfrc522.PCD_StopCrypto1();
}

// --- SETUP ---
void setup() {
  Serial.begin(115200);
  delay(1000);

  esp_task_wdt_init(30, true);
  esp_task_wdt_add(NULL);

  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(RAIN_PIN,   INPUT);
  pinMode(FLAME_PIN,  INPUT);
  pinMode(GAS_PIN,    INPUT);

  // Servo on GPIO 25
  ESP32PWM::allocateTimer(0);
  gateServo.setPeriodHertz(50);
  gateServo.attach(SERVO_PIN, 544, 2400);  // SG90 calibrated pulse range
  gateServo.write(GATE_CLOSED);
  Serial.println("Servo ready — GPIO 25");
  delay(500);
  esp_task_wdt_reset();

  dht.begin();
  Serial.println("DHT ready");
  esp_task_wdt_reset();

  SPI.begin();
  mfrc522.PCD_Init();
  mfrc522.PCD_SetAntennaGain(mfrc522.RxGain_max);
  Serial.println("RFID ready");
  esp_task_wdt_reset();

  connectWiFi();
  esp_task_wdt_reset();

  httpQueue = xQueueCreate(10, sizeof(HttpPayload));
  xTaskCreatePinnedToCore(httpTask, "httpTask", 8192, NULL, 1, NULL, 0);

  startBuzzer(300, 1800);

  Serial.println("====================================");
  Serial.println("  Project Sentinel — System Online  ");
  Serial.println("====================================");
  Serial.printf("Server: http://%s:%d\n\n", SERVER_IP, SERVER_PORT);
}

// --- LOOP ---
void loop() {
  esp_task_wdt_reset();
  handleBuzzer();
  handleRFIDScanner();
  handleGateAutoClose();

  if (millis() - lastSensorReadTime >= SENSOR_INTERVAL) {
    lastSensorReadTime = millis();
    readEnvironmentalSensors();
  }
}