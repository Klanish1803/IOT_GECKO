#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <DHT.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ILI9341.h>

// Pin sensor
#define DHT_PIN      4
#define DS18B20_PIN  5
#define SOIL_PIN     6

// Pin TFT
#define TFT_CS   10
#define TFT_DC    9
#define TFT_RST   8
#define TFT_MOSI 11
#define TFT_SCLK 12
#define TFT_MISO 13

// WiFi
const char* WIFI_SSID = "Laboratorium I & C";
const char* WIFI_PASS = "tanyamasgani";

// EMQX
const char* MQTT_HOST  = "fa43a130.aka.eu-central-1.emqxsl.com";
const int   MQTT_PORT  = 8883;
const char* MQTT_USER  = "esp32_gecko";
const char* MQTT_PASS  = "esp_123";
const char* MQTT_TOPIC = "gecko/kandang01/telemetry";

// Kalibrasi soil moisture
const int SOIL_DRY = 3000;
const int SOIL_WET = 1300;

const unsigned long INTERVAL = 5000;

WiFiClientSecure secureClient;
PubSubClient mqtt(secureClient);
DHT dht(DHT_PIN, DHT22);
OneWire oneWire(DS18B20_PIN);
DallasTemperature soilTemp(&oneWire);
Adafruit_ILI9341 tft(&SPI, TFT_DC, TFT_CS, TFT_RST);

float airTemp = NAN, airHum = NAN, groundTemp = NAN;
int soilRaw = 0, soilPercent = 0;
unsigned long lastRead = 0, lastReconnect = 0;

int readSoilRaw() {
  long total = 0;
  for (int i = 0; i < 10; i++) {
    total += analogRead(SOIL_PIN);
    delay(5);
  }
  return total / 10;
}

void readSensors() {
  airTemp = dht.readTemperature();
  airHum  = dht.readHumidity();

  soilTemp.requestTemperatures();
  float t = soilTemp.getTempCByIndex(0);
  groundTemp = (t == DEVICE_DISCONNECTED_C) ? NAN : t;

  soilRaw = readSoilRaw();
  soilPercent = constrain(map(soilRaw, SOIL_DRY, SOIL_WET, 0, 100), 0, 100);
}

void showData() {
  tft.setCursor(0, 10);
  tft.println("SMART GECKO CAGE\n");
  tft.printf("Suhu udara : %.1f C   \n\n", airTemp);
  tft.printf("RH udara   : %.1f %%   \n\n", airHum);
  tft.printf("Suhu tanah : %.1f C   \n\n", groundTemp);
  tft.printf("RH tanah   : %d %%   \n\n", soilPercent);
  tft.printf("MQTT       : %s\n", mqtt.connected() ? "Online " : "Offline");
}

String jsonValue(float v) {
  return isnan(v) ? String("null") : String(v, 1);
}

void publishData() {
  String payload = "{\"air_temp\":" + jsonValue(airTemp) +
                   ",\"air_hum\":" + jsonValue(airHum) +
                   ",\"soil_temp\":" + jsonValue(groundTemp) +
                   ",\"soil_moisture\":" + String(soilPercent) + "}";

  bool ok = mqtt.publish(MQTT_TOPIC, payload.c_str());
  Serial.println((ok ? "Terkirim: " : "Gagal kirim: ") + payload);
}

void connectMQTT() {
  String clientId = "gecko-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  Serial.print("Menghubungkan MQTT... ");
  if (mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS)) {
    Serial.println("berhasil");
  } else {
    Serial.printf("gagal, kode %d\n", mqtt.state());
  }
}

void setup() {
  Serial.begin(115200);

  SPI.begin(TFT_SCLK, TFT_MISO, TFT_MOSI, TFT_CS);
  tft.begin();
  tft.setRotation(1);
  tft.fillScreen(ILI9341_BLACK);
  tft.setTextColor(ILI9341_WHITE, ILI9341_BLACK);
  tft.setTextSize(2);
  tft.println("Memulai...");

  dht.begin();
  soilTemp.begin();
  analogReadResolution(12);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  secureClient.setInsecure();   // untuk pengujian
  mqtt.setServer(MQTT_HOST, MQTT_PORT);

  delay(2000);
  tft.fillScreen(ILI9341_BLACK);
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!mqtt.connected() && millis() - lastReconnect >= 5000) {
      lastReconnect = millis();
      connectMQTT();
    }
    mqtt.loop();
  }

  if (millis() - lastRead >= INTERVAL) {
    lastRead = millis();
    readSensors();
    showData();
    if (mqtt.connected()) publishData();
    else Serial.printf("Offline (status WiFi %d)\n", WiFi.status());
  }
}