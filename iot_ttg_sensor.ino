/*
  Smart Gecko Cage - Sensor + Publisher EMQX + HMI TFT 2.4" + Kontrol Kipas
  Board   : ESP32-S3
  Library : TFT_eSPI, PubSubClient, DHT, OneWire, DallasTemperature

  Kontrol kipas melalui relay:
    - Otomatis : relay ON/OFF berdasarkan aturan siang / malam / kelembapan
    - Manual   : lewat tombol fisik (GPIO 14) atau perintah MQTT dari dashboard web
    - Tombol   : tekan berulang -> Manual ON -> Manual OFF -> Otomatis
    - Relay    : pin kontrol GPIO 15 (sesuaikan level aktif dengan modul relay)

  Penyimpanan database (Firebase Realtime Database, via REST API / HTTPS):
    - /telemetry/<key-otomatis> : satu record per pengiriman (sensor + status kipas)
    - Sesuai rules: hanya boleh MENAMBAH data baru (POST), tidak boleh menimpa.
  Tidak perlu library tambahan (memakai HTTPClient bawaan ESP32).
*/
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <PubSubClient.h>
#include <DHT.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <TFT_eSPI.h>
#include <time.h>

// ===== PIN =====
#define DHT_PIN      4
#define DS18B20_PIN  5
#define SOIL_PIN     6
#define RELAY_PIN    15   // IN modul relay; kontak relay menyambung/memutus daya kipas
#define BTN_PIN      14   // tombol ke GND (INPUT_PULLUP)
#define RELAY_ACTIVE LOW  // kebanyakan modul relay aktif-LOW; ubah ke HIGH jika modul aktif-HIGH
#define RELAY_INACTIVE (RELAY_ACTIVE == LOW ? HIGH : LOW)

// ===== KONFIGURASI WIFI & EMQX =====
const char* WIFI_SSID  = "Laboratorium I & C";
const char* WIFI_PASS  = "tanyamasgani";
const char* MQTT_HOST  = "fa43a130.aka.eu-central-1.emqxsl.com";
const uint16_t MQTT_PORT = 8883;
const char* MQTT_USER  = "esp32_gecko";
const char* MQTT_PASS  = "esp_123";
const char* MQTT_TOPIC      = "gecko/kandang01/telemetry";
const char* FAN_CMD_TOPIC   = "gecko/kandang01/fan";         // perintah dari dashboard web
const char* FAN_STATUS_TOPIC = "gecko/kandang01/fan/status"; // status kipas dari ESP32

// ===== KONFIGURASI FIREBASE REALTIME DATABASE =====
const char* FB_URL  = "https://iot-ttg-gecko5a-default-rtdb.firebaseio.com";
const char* FB_PATH = "/telemetry";   // node di database (sesuai Rules)
const char* FB_AUTH = "";             // opsional: Database Secret / ID token jika rules tidak publik
const unsigned long FB_INTERVAL = 9000;   // ~tiap 10 detik (dicek tiap siklus sensor 5 dtk)

// Kalibrasi soil moisture
const int SOIL_DRY = 3000;
const int SOIL_WET = 1300;
const unsigned long SENSOR_INTERVAL = 5000;

// ===== OBJEK =====
WiFiClientSecure net;
WiFiClientSecure fbNet;   // koneksi terpisah untuk Firebase (HTTPS)
PubSubClient mqtt(net);
DHT dht(DHT_PIN, DHT22);
OneWire oneWire(DS18B20_PIN);
DallasTemperature soilTemp(&oneWire);
TFT_eSPI tft = TFT_eSPI();
TFT_eSprite strip = TFT_eSprite(&tft);

uint16_t C_YEL, C_CARD, C_GRAY;

// ===== DATA SENSOR =====
float airT = NAN, airH = NAN, soilT = NAN, soilM = NAN;
bool dirty = true;

// ===== STATUS KIPAS =====
bool autoMode = true;
bool manualOn = false;
bool fanOnNow = false;       // status ON/OFF relay
bool fanDirty = true;
bool rDay = false, rNight = false, rHum = false;  // status histeresis
bool autoFanOn = false;

// ===== LAYOUT HMI =====
const int CW = 148, CH = 60;
struct Card { const char* label; int x, y; };
Card cards[4] = {
  {"Suhu Udara", 6,   36},
  {"RH Udara",   166, 36},
  {"Suhu Tanah", 6,   102},
  {"RH Tanah",   166, 102}
};
const int MQTT_Y = 168, STRIP_Y = 194, STRIP_H = 46;

// 0 = WiFi putus, 1 = menghubungkan MQTT, 2 = terhubung
int connState = 0, shownState = -1;

// ---------------------------------------------------------------
// Kendali relay kipas (ON/OFF)
void relayWrite(bool on) {
  digitalWrite(RELAY_PIN, on ? RELAY_ACTIVE : RELAY_INACTIVE);
}

// ---------------------------------------------------------------
int readSoilRaw() {
  long total = 0;
  for (int i = 0; i < 10; i++) {
    total += analogRead(SOIL_PIN);
    delay(2);
  }
  return total / 10;
}

void readSensors() {
  airT = dht.readTemperature();
  airH = dht.readHumidity();

  soilTemp.requestTemperatures();
  float t = soilTemp.getTempCByIndex(0);
  soilT = (t == DEVICE_DISCONNECTED_C) ? NAN : t;

  int soilRaw = readSoilRaw();
  soilM = constrain(map(soilRaw, SOIL_DRY, SOIL_WET, 0, 100), 0, 100);
  dirty = true;
}

String jsonValue(float v) {
  return isnan(v) ? String("null") : String(v, 1);
}

// ---------------------------------------------------------------
// FIREBASE (REST API)
// method: "PUT" = tulis/timpa, "POST" = tambah item baru dengan key otomatis
bool fbSend(const char* method, const String& path, const String& body) {
  if (WiFi.status() != WL_CONNECTED) return false;

  String url = String(FB_URL) + path + ".json";
  if (strlen(FB_AUTH) > 0) url += "?auth=" + String(FB_AUTH);

  HTTPClient http;
  http.begin(fbNet, url);
  http.setTimeout(4000);
  http.addHeader("Content-Type", "application/json");
  int code = http.sendRequest(method, body);
  if (code < 200 || code >= 300) {
    Serial.printf("Firebase %s %s gagal, HTTP %d (%s)\n", method, path.c_str(), code,
                  code < 0 ? http.errorToString(code).c_str() : http.getString().c_str());
  }
  http.end();
  return code >= 200 && code < 300;
}

// ts = timestamp server Firebase (milidetik sejak epoch), tidak bergantung pada NTP ESP32
String sensorJson() {
  return "{\"air_temp\":" + jsonValue(airT) +
         ",\"air_hum\":" + jsonValue(airH) +
         ",\"soil_temp\":" + jsonValue(soilT) +
         ",\"soil_moisture\":" + String((int)soilM) +
         ",\"fan\":\"" + (fanOnNow ? "ON" : "OFF") + "\"" +
         ",\"mode\":\"" + (autoMode ? "auto" : "manual") + "\"" +
         ",\"ts\":{\".sv\":\"timestamp\"}}";
}

// Rules hanya mengizinkan data baru -> pakai POST (key unik otomatis)
void firebaseSaveSensors() {
  bool ok = fbSend("POST", String(FB_PATH), sensorJson());
  Serial.println(ok ? "Firebase: data tersimpan" : "Firebase: GAGAL simpan");
}

void publishData() {
  String payload = "{\"air_temp\":" + jsonValue(airT) +
                   ",\"air_hum\":" + jsonValue(airH) +
                   ",\"soil_temp\":" + jsonValue(soilT) +
                   ",\"soil_moisture\":" + String((int)soilM) + "}";

  bool ok = mqtt.publish(MQTT_TOPIC, payload.c_str());
  Serial.println((ok ? "Terkirim: " : "Gagal kirim: ") + payload);
}

// ---------------------------------------------------------------
// LOGIKA KIPAS
bool isDaytime() {
  struct tm t;
  if (!getLocalTime(&t, 0)) return true;   // jam belum sinkron -> anggap siang
  return t.tm_hour >= 6 && t.tm_hour < 18;
}

void computeAuto() {
  bool day = isDaytime();
  bool soilOk = !isnan(soilT), airOk = !isnan(airT), humOk = !isnan(airH);

  // Siang: ON jika soil > 34.0 atau air > 31.0, OFF jika soil <= 32.5 dan air <= 29.5
  if (day) {
    if ((soilOk && soilT > 34.0f) || (airOk && airT > 31.0f)) rDay = true;
    else if ((!soilOk || soilT <= 32.5f) && (!airOk || airT <= 29.5f)) rDay = false;
  } else rDay = false;

  // Malam: ON jika air > 24.0, OFF jika air <= 22.5
  if (!day) {
    if (airOk && airT > 24.0f) rNight = true;
    else if (!airOk || airT <= 22.5f) rNight = false;
  } else rNight = false;

  // Kelembapan (kapan saja, selama air > 21): ON jika RH > 50, OFF jika RH <= 42
  if (humOk && airOk && airT > 21.0f) {
    if (airH > 50.0f) rHum = true;
    else if (airH <= 42.0f) rHum = false;
  } else rHum = false;

  autoFanOn = rDay || rNight || rHum;
}

void publishFanStatus() {
  if (!mqtt.connected()) return;
  String p = String("{\"mode\":\"") + (autoMode ? "auto" : "manual") +
             "\",\"fan\":\"" + (fanOnNow ? "ON" : "OFF") + "}";
  mqtt.publish(FAN_STATUS_TOPIC, p.c_str(), true);
}

void updateFan() {
  static bool lastFanOn = false;
  static bool lastAuto = true;

  if (autoMode) computeAuto();
  bool targetOn = autoMode ? autoFanOn : manualOn;

  if (targetOn != lastFanOn || autoMode != lastAuto) {
    lastFanOn = targetOn;
    lastAuto = autoMode;
    fanOnNow = targetOn;
    relayWrite(targetOn);
    fanDirty = true;
    publishFanStatus();
    Serial.printf("Kipas: %s | Relay %s\n", autoMode ? "AUTO" : "MANUAL", targetOn ? "ON" : "OFF");
  }
}

// Tombol: Otomatis -> Manual ON -> Manual OFF -> Otomatis
void handleButton() {
  static bool lastState = HIGH;
  static uint32_t lastChange = 0;
  bool s = digitalRead(BTN_PIN);
  if (s != lastState && millis() - lastChange > 60) {
    lastChange = millis();
    lastState = s;
    if (s == LOW) {
      if (autoMode)      { autoMode = false; manualOn = true; }
      else if (manualOn) { manualOn = false; }
      else               { autoMode = true; }
      updateFan();
    }
  }
}

// Perintah dari dashboard web: {"mode":"manual","fan":"ON"}
void onMessage(char* topic, byte* payload, unsigned int len) {
  String s;
  for (unsigned int i = 0; i < len; i++) s += (char)payload[i];

  if (s.indexOf("\"manual\"") >= 0) {
    autoMode = false;
    manualOn = s.indexOf("\"ON\"") >= 0;
  } else {
    autoMode = true;           // mode otomatis: ESP32 menghitung sendiri
  }
  updateFan();
}

// ---------------------------------------------------------------
// TAMPILAN
void drawCard(int i, float v, bool isTemp, int decimals, bool alert) {
  const Card &c = cards[i];
  uint16_t border = alert ? TFT_RED : C_YEL;
  uint16_t valCol = alert ? TFT_WHITE : C_YEL;

  tft.fillRoundRect(c.x, c.y, CW, CH, 8, C_CARD);
  tft.drawRoundRect(c.x, c.y, CW, CH, 8, border);

  tft.setTextColor(C_GRAY, C_CARD);
  tft.drawString(c.label, c.x + 10, c.y + 6, 2);

  char buf[12];
  if (isnan(v)) strcpy(buf, "--");
  else snprintf(buf, sizeof(buf), "%.*f", decimals, v);

  tft.setTextColor(valCol, C_CARD);
  int w  = tft.drawString(buf, c.x + 10, c.y + 26, 4);
  int ux = c.x + 10 + w + 4;
  if (isTemp) {
    tft.drawCircle(ux + 2, c.y + 30, 2, valCol);
    ux += 8;
  }
  tft.drawString(isTemp ? "C" : "%", ux, c.y + 32, 2);
}

void drawAllCards() {
  drawCard(0, airT,  true,  1, !isnan(airT)  && (airT > 33 || airT < 21));
  drawCard(1, airH,  false, 1, !isnan(airH)  && (airH > 55 || airH < 25));
  drawCard(2, soilT, true,  1, !isnan(soilT) && (soilT > 36 || soilT < 30));
  drawCard(3, soilM, false, 0, !isnan(soilM) && (soilM < 60));
}

void drawStatic() {
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0, 0, 320, 30, C_YEL);
  tft.setTextColor(TFT_BLACK, C_YEL);
  tft.drawString("Smart Gecko Cage", 10, 2, 4);

  // Bar bawah: kiri = MQTT, kanan = Kipas
  tft.fillRoundRect(6, MQTT_Y, 148, 22, 6, C_CARD);
  tft.drawRoundRect(6, MQTT_Y, 148, 22, 6, C_YEL);
  tft.fillRoundRect(166, MQTT_Y, 148, 22, 6, C_CARD);
  tft.drawRoundRect(166, MQTT_Y, 148, 22, 6, C_YEL);
  drawAllCards();
}

uint16_t stateColor() {
  return connState == 2 ? TFT_GREEN : (connState == 1 ? C_YEL : TFT_RED);
}

void drawMqttText() {
  const char* t[] = {"WiFi putus", "Menghubungkan", "MQTT Terhubung"};
  tft.fillRect(32, MQTT_Y + 3, 118, 16, C_CARD);
  tft.setTextColor(stateColor(), C_CARD);
  tft.drawString(t[connState], 32, MQTT_Y + 3, 2);
}

void drawMqttDot(uint32_t ms) {
  int r = 5;
  if (connState == 2) r = 4 + (int)(1.6f * (sinf(ms / 250.0f) + 1.0f));
  tft.fillCircle(19, MQTT_Y + 11, 8, C_CARD);
  tft.fillCircle(19, MQTT_Y + 11, r, stateColor());
}

void drawFanText() {
  char buf[24];
  const char* m = autoMode ? "" : " M";      // "M" = mode manual
  if (fanOnNow) snprintf(buf, sizeof(buf), "Kipas ON%s", m);
  else          snprintf(buf, sizeof(buf), "Kipas OFF%s", m);
  tft.fillRect(194, MQTT_Y + 3, 116, 16, C_CARD);
  tft.setTextColor(fanOnNow ? C_YEL : C_GRAY, C_CARD);
  tft.drawString(buf, 194, MQTT_Y + 3, 2);
}

// Ikon baling-baling: bergerak saat relay mengaktifkan kipas
float fanAngle = 0;
void drawFanIcon() {
  const int cx = 180, cy = MQTT_Y + 11;
  tft.fillCircle(cx, cy, 9, C_CARD);
  if (fanOnNow) fanAngle += 0.12f;
  uint16_t col = fanOnNow ? C_YEL : C_GRAY;
  for (int k = 0; k < 4; k++) {
    float a = fanAngle + k * HALF_PI;
    tft.drawLine(cx, cy, cx + (int)(8 * cosf(a)), cy + (int)(8 * sinf(a)), col);
  }
  tft.fillCircle(cx, cy, 2, col);
}

// ---------------------------------------------------------------
// Animasi gecko berjalan bolak-balik di bagian bawah
float gx = 40, dir = 1, phase = 0;
uint32_t frame = 0;

void drawGecko() {
  strip.fillSprite(TFT_BLACK);
  for (int x = 0; x < 320; x += 8) strip.drawFastHLine(x, 41, 4, C_GRAY);

  gx += dir * 1.6f;
  if (gx > 285) dir = -1;
  if (gx < 35)  dir = 1;
  phase += 0.35f;
  frame++;
  int x = (int)gx, y = 30;
  int d = (int)dir;

  for (int i = 1; i <= 9; i++) {
    int tx = x - d * (14 + i * 5);
    int ty = y + 2 + (int)(sinf(phase * 0.8f + i * 0.6f) * 3);
    strip.fillCircle(tx, ty, max(1, 5 - i / 2), C_YEL);
  }

  for (int pair = 0; pair < 2; pair++) {
    int lx = x + d * (pair == 0 ? 9 : -9);
    for (int s = 0; s < 2; s++) {
      float ph = phase + (s ? PI : 0) + (pair ? PI / 2 : 0);
      int fx = lx + (int)(sinf(ph) * 5);
      int fy = y + 10 - (int)(max(0.0f, cosf(ph)) * 3);
      strip.drawLine(lx, y + 3, fx, fy, C_YEL);
      strip.drawLine(lx + 1, y + 3, fx + 1, fy, C_YEL);
      strip.fillCircle(fx, fy, 2, C_YEL);
    }
  }

  strip.fillEllipse(x, y, 17, 7, C_YEL);
  strip.fillCircle(x + d * 20, y - 1, 7, C_YEL);
  strip.fillCircle(x + d * 26, y, 4, C_YEL);
  strip.fillCircle(x + d * 22, y - 4, 2, TFT_WHITE);
  strip.fillCircle(x + d * 22, y - 4, 1, TFT_BLACK);
  strip.fillCircle(x - 7, y - 2, 2, TFT_BLACK);
  strip.fillCircle(x + 1, y - 3, 2, TFT_BLACK);
  strip.fillCircle(x + 9, y - 1, 2, TFT_BLACK);

  if ((frame % 160) < 8)
    strip.drawLine(x + d * 29, y + 1, x + d * 38, y + 1, TFT_RED);

  strip.pushSprite(0, STRIP_Y);
}

// ---------------------------------------------------------------
void maintainConnection() {
  static uint32_t lastTry = 0;
  uint32_t now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    connState = 0;
    if (now - lastTry > 8000) {
      lastTry = now;
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
    return;
  }
  if (!mqtt.connected()) {
    connState = 1;
    if (now - lastTry > 5000) {
      lastTry = now;
      String id = "GeckoHMI-" + String((uint32_t)esp_random() & 0xFFFF, HEX);
      if (mqtt.connect(id.c_str(), MQTT_USER, MQTT_PASS)) {
        mqtt.subscribe(FAN_CMD_TOPIC, 1);
        publishFanStatus();
      }
    }
    return;
  }
  connState = 2;
}

void setup() {
  Serial.begin(115200);
  dht.begin();
  soilTemp.begin();
  analogReadResolution(12);

  pinMode(BTN_PIN, INPUT_PULLUP);
  pinMode(RELAY_PIN, OUTPUT);
  relayWrite(false);

  tft.init();
  tft.setRotation(1);
  C_YEL  = tft.color565(255, 214, 10);
  C_CARD = tft.color565(28, 28, 28);
  C_GRAY = tft.color565(170, 170, 170);
  strip.setColorDepth(16);
  strip.createSprite(320, STRIP_H);
  drawStatic();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTime(7 * 3600, 0, "pool.ntp.org", "time.google.com");  // WIB (GMT+7)
  net.setInsecure();
  fbNet.setInsecure();   // sertifikat tidak diverifikasi (sama seperti koneksi EMQX)
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMessage);
}

void loop() {
  static uint32_t lastFrame = 0;
  static uint32_t lastSensorRead = 0;
  static uint32_t lastFanCheck = 0;
  static uint32_t lastFbHistory = 0;
  static bool firstFb = true;

  maintainConnection();
  mqtt.loop();
  handleButton();

  uint32_t now = millis();

  if (now - lastSensorRead >= SENSOR_INTERVAL) {
    lastSensorRead = now;
    readSensors();
    if (mqtt.connected()) publishData();
    updateFan();

    // Simpan ke Firebase tiap FB_INTERVAL
    if (WiFi.status() == WL_CONNECTED && (firstFb || now - lastFbHistory >= FB_INTERVAL)) {
      firebaseSaveSensors();
      lastFbHistory = now;
      firstFb = false;
    }
  }
  if (now - lastFanCheck >= 500) {
    lastFanCheck = now;
    updateFan();
  }

  if (dirty) { drawAllCards(); dirty = false; }
  if (connState != shownState) { shownState = connState; drawMqttText(); }
  if (fanDirty) { drawFanText(); fanDirty = false; }

  if (now - lastFrame >= 33) {
    lastFrame = now;
    drawGecko();
    drawMqttDot(now);
    drawFanIcon();
  }
}
