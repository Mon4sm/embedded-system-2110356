#include <WiFi.h>
#include <esp_now.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include <sys/time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include "secrets.h"
#include "root_ca.h"

constexpr bool USE_MOCK_DATA = true;
constexpr uint32_t MOCK_NODE_ID = UINT32_MAX;
constexpr unsigned long MOCK_INTERVAL_MS = 5000;

uint8_t SENSOR_MAC[][6] = {
  {0x80, 0xB5, 0x4E, 0xC1, 0xAF, 0x90}
};

constexpr size_t SENSOR_COUNT = sizeof(SENSOR_MAC) / sizeof(SENSOR_MAC[0]);

typedef struct{
  uint32_t id;
  float temperature;
  float vibration;
  float rpm;
  int32_t duty_cycle;
} packet;

struct QueuedReading {
  packet reading;
  timeval received_at;
};

QueueHandle_t readings = nullptr;

void receive(const esp_now_recv_info_t *info, const uint8_t *data, int len){
  if(len != sizeof(packet)){
    Serial.printf("Received packet with unexpected size: %d bytes\n", len);
    return;
  }
  QueuedReading incoming{};
  memcpy(&incoming.reading, data, sizeof(incoming.reading));
  gettimeofday(&incoming.received_at, nullptr);
  xQueueSend(readings, &incoming, 0);
}

int send(const packet& reading, const char* timestamp){
  char json[192];
  char mock_fields[64] = "";
  if(USE_MOCK_DATA){
    snprintf(mock_fields, sizeof(mock_fields), ",\"temperature\":%.2f,\"vibration\":%.2f",
      reading.temperature, reading.vibration);
  }
  int length = snprintf(json, sizeof(json),
    "{\"id\":%lu,\"timestamp\":\"%s\",\"rpm\":%.2f,\"duty_cycle\":%ld%s}",
    static_cast<unsigned long>(reading.id), timestamp, reading.rpm,
    static_cast<long>(reading.duty_cycle), mock_fields);
  if(length < 0 || length >= static_cast<int>(sizeof(json))){
    return 0;
  }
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
  int status = http.POST(String(json));
  http.end();
  return status;
}

void setup(){
  Serial.begin(115200);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.printf(".");
  }
  Serial.printf("\nConnected!\n");
  Serial.printf("IP address: %s\n", WiFi.localIP().toString().c_str());
  Serial.printf("Gateway MAC: %s | Wi-Fi channel: %d\n",
    WiFi.macAddress().c_str(), WiFi.channel());
  configTime(0, 0, "pool.ntp.org");
  Serial.println("Waiting for NTP before uploading readings");
  if(USE_MOCK_DATA){
    Serial.println("Mock mode: uploading dummy readings every 5 seconds");
    return;
  }
  readings = xQueueCreate(8, sizeof(QueuedReading));
  if(!readings || esp_now_init() != ESP_OK || esp_now_register_recv_cb(receive) != ESP_OK){
    Serial.println("ESP-NOW receiver initialization failed");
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
  Serial.println("ESP-NOW receiver ready");
}

void loop(){
  if(WiFi.status() != WL_CONNECTED){
    delay(250);
    return;
  }

  QueuedReading incoming{};
  if(USE_MOCK_DATA){
    static unsigned long last_attempt = millis() - MOCK_INTERVAL_MS;
    static unsigned sample_number = 0;
    const unsigned long now = millis();
    if(now - last_attempt < MOCK_INTERVAL_MS){
      delay(50);
      return;
    }
    last_attempt = now;
    const unsigned offset = sample_number++ % 10;
    incoming.reading = {MOCK_NODE_ID, 39.0f + offset * 0.4f,
      0.25f + offset * 0.02f, 1100.0f + offset * 25.0f,
      static_cast<int32_t>(45 + offset)};
    gettimeofday(&incoming.received_at, nullptr);
  }
  else if(!readings || xQueueReceive(readings, &incoming, pdMS_TO_TICKS(250)) != pdTRUE){
    if(!readings){
      delay(250);
    }
    return;
  }

  struct tm utc;
  if(!gmtime_r(&incoming.received_at.tv_sec, &utc) || utc.tm_year < 120){
    Serial.println("Reading skipped: NTP clock not synchronized at reception");
    return;
  }
  char seconds[20];
  if(!strftime(seconds, sizeof(seconds), "%Y-%m-%dT%H:%M:%S", &utc)){
    return;
  }
  char timestamp[28];
  snprintf(timestamp, sizeof(timestamp), "%s.%06ldZ",
    seconds, static_cast<long>(incoming.received_at.tv_usec));
  int status = send(incoming.reading, timestamp);
  Serial.printf("Node %lu | %s | Upload status: %d\n",
    static_cast<unsigned long>(incoming.reading.id), timestamp, status);
}
