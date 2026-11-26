#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// --- Wi-Fi & Supabase Config ---
const char* WIFI_SSID       = "wheels";
const char* WIFI_PASS       = "wheels123456789";
const char* SUPABASE_KEY    = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6InZxYmVvbWN4empocGNsZWthYWhoIiwicm9sZSI6ImFub24iLCJpYXQiOjE3OTU1ODc1MzAsImV4cCI6MjExMTE2MzUzMH0.mW21dDySIhQW3U9Hv0rWBE4Ibad6ZNnw8oXmolXax-k";

// Sariling row ng Board 2 (hindi mag-o-overwrite sa Board 1)
const char* BOARD2_URL      = "https://vqbeomcxzjhpclekaahh.supabase.co/rest/v1/esp32_device?id=eq.esp32-devkit-2";
// Read-only URL para basahin ang hits mula sa Board 1
const char* BOARD1_READ_URL = "https://vqbeomcxzjhpclekaahh.supabase.co/rest/v1/esp32_device?id=eq.esp32-devkit-1&select=hit_seq,active_zone";

// --- OLED Config (I2C: SDA = 21, SCL = 22) ---
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

// --- L298N Motor Pins (Palitan kung iba ang nakakabit sa board mo) ---
const int MOTOR_IN1 = 26;
const int MOTOR_IN2 = 27;
const int MOTOR_ENA = 14;
const int PWM_CHANNEL = 0;
const int PWM_FREQ    = 1000;
const int PWM_RES     = 8; // 0 - 255

// --- Scoring & Motor Speed Rules ---
const int ZONE_POINTS[5] = {10, 20, 30, 40, 50}; // Points para sa Zone 1 hanggang Zone 5
const int BASE_MOTOR_PWM = 130;                  // Panimulang bilis (~51% duty cycle)
int currentMotorPwm      = BASE_MOTOR_PWM;

unsigned long lastSeenHitSeq = 0;
unsigned long totalScore     = 0;
int lastZone                 = 0;

const unsigned long POLL_INTERVAL_MS      = 350;
const unsigned long HEARTBEAT_INTERVAL_MS = 4000;
unsigned long lastPollMs      = 0;
unsigned long lastHeartbeatMs = 0;
unsigned long lastWifiRetry   = 0;

void setMotorPwm(int pwm) {
  currentMotorPwm = constrain(pwm, 0, 255);
  digitalWrite(MOTOR_IN1, HIGH);
  digitalWrite(MOTOR_IN2, LOW);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(MOTOR_ENA, currentMotorPwm);
#else
  ledcWrite(PWM_CHANNEL, currentMotorPwm);
#endif
}

void updateOled() {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println("WHEEL OF WINS");
  display.drawLine(0, 10, 127, 10, SSD1306_WHITE);

  display.setTextSize(2);
  display.setCursor(0, 16);
  display.printf("PTS:%lu", totalScore);

  display.setTextSize(1);
  display.setCursor(0, 38);
  display.printf("Last Zone : %d", lastZone);

  int speedPct = map(currentMotorPwm, 0, 255, 0, 100);
  display.setCursor(0, 50);
  display.printf("Hits:%lu  Spd:%d%%", lastSeenHitSeq, speedPct);

  display.display();
}

bool fetchBoard1State(unsigned long &remoteSeq, int &remoteZone) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;

  if (!http.begin(client, BOARD1_READ_URL)) return false;
  http.setTimeout(2500);
  http.addHeader("apikey", SUPABASE_KEY);
  http.addHeader("Authorization", String("Bearer ") + SUPABASE_KEY);

  int code = http.GET();
  if (code != 200) {
    http.end();
    return false;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, http.getString());
  http.end();

  if (err || doc.size() == 0) return false;
  remoteSeq  = doc[0]["hit_seq"] | 0;
  remoteZone = doc[0]["active_zone"] | 0;
  return true;
}

void sendBoard2Heartbeat() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;

  if (!http.begin(client, BOARD2_URL)) return;
  http.setTimeout(2500);
  http.addHeader("apikey", SUPABASE_KEY);
  http.addHeader("Authorization", String("Bearer ") + SUPABASE_KEY);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Prefer", "return=minimal");

  JsonDocument doc;
  doc["esp32_uptime_ms"] = millis();

  String payload;
  serializeJson(doc, payload);
  http.PATCH(payload);
  http.end();
}

void setup() {
  Serial.begin(115200);

  pinMode(MOTOR_IN1, OUTPUT);
  pinMode(MOTOR_IN2, OUTPUT);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(MOTOR_ENA, PWM_FREQ, PWM_RES);
#else
  ledcSetup(PWM_CHANNEL, PWM_FREQ, PWM_RES);
  ledcAttachPin(MOTOR_ENA, PWM_CHANNEL);
#endif
  setMotorPwm(BASE_MOTOR_PWM);

  Wire.begin(21, 22);
  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(0, 24);
    display.println("Connecting WiFi...");
    display.display();
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
    Serial.print(".");
  }
  Serial.println("\n[Board 2] WiFi Connected!");

  // I-sync ang kasalukuyang hit_seq sa boot para hindi mabilang ang mga lumang tama
  unsigned long initSeq = 0;
  int initZone = 0;
  if (fetchBoard1State(initSeq, initZone)) {
    lastSeenHitSeq = initSeq;
    Serial.printf("[Board 2] Starting at hit_seq #%lu\n", lastSeenHitSeq);
  }

  sendBoard2Heartbeat();
  updateOled();
}

void loop() {
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastWifiRetry >= 5000) {
      lastWifiRetry = now;
      WiFi.reconnect();
    }
    return;
  }

  // 1. Mag-check ng bagong dart hit mula sa Board 1
  if (now - lastPollMs >= POLL_INTERVAL_MS) {
    lastPollMs = now;
    unsigned long remoteSeq = 0;
    int remoteZone = 0;

    if (fetchBoard1State(remoteSeq, remoteZone)) {
      if (remoteSeq > lastSeenHitSeq) {
        unsigned long newHits = remoteSeq - lastSeenHitSeq;
        lastSeenHitSeq = remoteSeq;

        if (remoteZone >= 1 && remoteZone <= 5) {
          lastZone = remoteZone;
          totalScore += (unsigned long)ZONE_POINTS[remoteZone - 1] * newHits;
        } else {
          totalScore += 10 * newHits;
        }

        // Pabilisin ang DC motor nang +10% kada hit
        int boostedPwm = (int)(currentMotorPwm * 1.10f);
        setMotorPwm(boostedPwm);
        updateOled();

        Serial.printf("[Board 2] Hit #%lu | Zone %d | Score: %lu | Motor PWM: %d\n",
                      lastSeenHitSeq, lastZone, totalScore, currentMotorPwm);
      }
    }
  }

  // 2. Magpadala ng sariling uptime sa esp32-devkit-2
  if (now - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS) {
    lastHeartbeatMs = now;
    sendBoard2Heartbeat();
  }
}
