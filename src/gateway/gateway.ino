#include <WiFi.h>
#include <esp_now.h>
#include <SPI.h>
#include <SD.h>
#include "secrets.h"

constexpr int SD_CS = 5;
constexpr int SPI_SCK = 3;
constexpr int SPI_MISO = 8;
constexpr int SPI_MOSI = 4;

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

void receive(const esp_now_recv_info_t *info, const uint8_t *data, int len){
  if(len != sizeof(packet)){
    Serial.printf("Received packet with unexpected size: %d bytes\n", len);
    return;
  }
  packet incoming;
  memcpy(&incoming, data, sizeof(incoming));
  Serial.printf(
    "Received from node %lu | Temperature: %.2f | Vibration: %.2f | "
    "RPM: %.0f | Duty cycle: %ld%%\n",
    (unsigned long)incoming.id, incoming.temperature, incoming.vibration,
    incoming.rpm, (long)incoming.duty_cycle
  );
}

void setup(){
  Serial.begin(115200);
  SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, SD_CS);
  if(!SD.begin(SD_CS)){
    Serial.printf("SD initialization failed");
  }
  else{
    Serial.printf("SD module initialized");
  }
  WiFi.mode(WIFI_STA);
  Serial.printf("Gateway MAC: %s\n", WiFi.macAddress().c_str());
  if(esp_now_init() != ESP_OK){
    Serial.printf("ESP-NOW initialization failed");
    return;
  }
  esp_now_register_recv_cb(receive);
  for(size_t i=0;i<SENSOR_COUNT;i++){
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, SENSOR_MAC[i], 6);
    peer.channel = 0;
    peer.encrypt = false;
    if(esp_now_add_peer(&peer) != ESP_OK){
      Serial.printf("Failed to add sensor peer %u\n", (unsigned)i);
    }
    else{
      Serial.printf("Added sensor peer %u\n", (unsigned)i);
    }
  }
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.printf(".");
  }
  Serial.printf("\nConnected!\n");
  Serial.printf("IP address: %s\n", WiFi.localIP().toString().c_str());
}

void loop(){
  delay(1000);
  Serial.println("Looping");
}
