#include <WiFi.h>
#include <ArduinoJson.h>
#include <esp_now.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <math.h>
#include <time.h>
#include <sys/time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include "secrets.h"
#include "root_ca.h"

uint8_t SENSOR_MAC[][6] = {
  {0x80, 0xB5, 0x4E, 0xC1, 0xAF, 0x90}
};

constexpr uint32_t CLUSTER_ID = 1;
constexpr bool MOCK = false;
constexpr size_t SENSOR_COUNT = sizeof(SENSOR_MAC) / sizeof(SENSOR_MAC[0]);

QueueHandle_t readings = nullptr;

typedef struct{
  uint32_t id;
  float temperature;
  float vibration;
  float rpm;
  int32_t duty_cycle;
} packet;

typedef struct{
  uint32_t cluster_id;
  uint32_t node_count;
  packet readings[SENSOR_COUNT];
  struct timeval received_at;
  float humidity;
  float room_temperature;
  float voltage;
} telemetry;

telemetry latest = {};

float read_humidity(){
  // plz implement
  return NAN;
}

float read_roomtemp(){
  // plz implement
  return NAN;
}

float read_voltage(){
  // plz implement
  return NAN;
}

void package(telemetry &pkg, const packet &incoming){
  for(uint32_t i=0;i<pkg.node_count;i++){
    if(pkg.readings[i].id == incoming.id){
      pkg.readings[i] = incoming;
      return;
    }
  }
  if(pkg.node_count < SENSOR_COUNT){
    pkg.readings[pkg.node_count++] = incoming;
  }
}

void receive(const esp_now_recv_info_t *info, const uint8_t *data, int len){
  if(data == nullptr || len != sizeof(packet) || !readings){
    return;
  }
  packet incoming;
  memcpy(&incoming, data, sizeof(incoming));
  xQueueSend(readings, &incoming, 0);
}

int send(const telemetry& pkg, const char* timestamp){
  JsonDocument doc;
  doc["cluster_id"] = pkg.cluster_id;
  doc["timestamp"] = timestamp;
  doc["node_count"] = pkg.node_count;
  doc["humidity"] = isfinite(pkg.humidity) ? JsonVariant(pkg.humidity) : nullptr;
  doc["room_temperature"] = isfinite(pkg.room_temperature) ? JsonVariant(pkg.room_temperature) : nullptr;
  doc["voltage"] = isfinite(pkg.voltage) ? JsonVariant(pkg.voltage) : nullptr;
  JsonArray array = doc["readings"].to<JsonArray>();
  for(uint32_t i=0;i<pkg.node_count;i++){
    JsonObject item = array.add<JsonObject>();
    item["id"] = pkg.readings[i].id;
    item["temperature"] = isfinite(pkg.readings[i].temperature) ? JsonVariant(pkg.readings[i].temperature) : nullptr;
    item["vibration"] = isfinite(pkg.readings[i].vibration) ? JsonVariant(pkg.readings[i].vibration) : nullptr;
    item["rpm"] = isfinite(pkg.readings[i].rpm) ? JsonVariant(pkg.readings[i].rpm) : nullptr;
    item["duty_cycle"] = pkg.readings[i].duty_cycle;
  }
  String json;
  serializeJson(doc, json);
  WiFiClientSecure tls;
  tls.setCACert(ROOT_CA_PEM);
  HTTPClient http;
  if(!http.begin(tls, "https://embedded.monasm.com/data")){
    return 0;
  }
  http.setConnectTimeout(3000);
  http.setTimeout(3000);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + GATEWAY_TOKEN);
  int status = http.POST(json);
  http.end();
  return status;
}

bool make_timestamp(const struct timeval& received_at, char* timestamp, size_t size){
  struct tm utc;
  if(!gmtime_r(&received_at.tv_sec, &utc) || utc.tm_year < 120){
    return false;
  }
  char sec[20];
  if(!strftime(sec, sizeof(sec), "%Y-%m-%dT%H:%M:%S", &utc)){
    return false;
  }
  int length = snprintf(timestamp, size, "%s.%06ldZ",sec, static_cast<long>(received_at.tv_usec));
  return length > 0 && length < static_cast<int>(size);
}

void setup(){
  Serial.begin(115200);
  latest.cluster_id = CLUSTER_ID;
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to Wi-Fi\n");
  if(MOCK){
    Serial.printf("Mock mode: uploading dummy cluster readings\n");
    return;
  }
  readings = xQueueCreate(16, sizeof(packet));
  if(!readings || esp_now_init() != ESP_OK || esp_now_register_recv_cb(receive) != ESP_OK){
    Serial.printf("ESP-NOW receiver initialization failed\n");
    return;
  }
  for(size_t i=0;i<SENSOR_COUNT;i++){
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, SENSOR_MAC[i], 6);
    peer.channel = 0;
    peer.encrypt = false;
    if(esp_now_add_peer(&peer) != ESP_OK){
      Serial.printf("Failed to add sensor peer %u\n", (unsigned)i);
    }
  }
  Serial.printf("ESP-NOW receiver ready\n");
}

void loop(){
  static bool connected = false;
  static unsigned long last_reconnect = millis();
  static unsigned long last_mock = 0;
  static unsigned sample_number = 0;
  if(WiFi.status() != WL_CONNECTED){
    if(connected){
      connected = false;
      Serial.printf("Wi-Fi disconnected; waiting to reconnect\n");
    }
    if(millis() - last_reconnect >= 15000){
      last_reconnect = millis();
      WiFi.reconnect();
    }
    delay(250);
    return;
  }
  if(!connected){
    connected = true;
    Serial.printf("Gateway MAC: %s | Wi-Fi channel: %d | IP: %s\n", WiFi.macAddress().c_str(), WiFi.channel(), WiFi.localIP().toString().c_str());
    configTime(0, 0, "pool.ntp.org");
  }
  packet incoming;
  bool updated = false;
  if(MOCK){
    if(millis() - last_mock >= 5000){
      last_mock = millis();
      const unsigned offset = sample_number++ % 10;
      for(uint32_t i=0;i<SENSOR_COUNT;i++){
        packet mock_reading = {
          i + 1,
          39.0f + offset * 0.4f + i,
          0.25f + offset * 0.02f,
          1100.0f + offset * 25.0f,
          static_cast<int32_t>(45 + offset)
        };
        package(latest, mock_reading);
      }
      updated = true;
    }
  }
  else if(readings && xQueueReceive(readings, &incoming, pdMS_TO_TICKS(250)) == pdTRUE){
    package(latest, incoming);
    updated = true;
    while(xQueueReceive(readings, &incoming, 0) == pdTRUE){
      package(latest, incoming);
    }
  }
  if(!updated){
    return;
  }
  latest.humidity = read_humidity();
  latest.room_temperature = read_roomtemp();
  latest.voltage = read_voltage();
  gettimeofday(&latest.received_at, nullptr);

  char timestamp[28];
  if(!make_timestamp(latest.received_at, timestamp, sizeof(timestamp))){
    Serial.printf("Reading skipped: NTP clock not synchronized\n");
    return;
  }

  int status = send(latest, timestamp);
  Serial.printf("Cluster %lu | nodes: %lu | %s | Upload status: %d\n",
    static_cast<unsigned long>(latest.cluster_id),
    static_cast<unsigned long>(latest.node_count),
    timestamp, status);
}
