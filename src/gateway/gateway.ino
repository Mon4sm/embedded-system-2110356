#include <WiFi.h>
#include <esp_now.h>
#include "secrets.h"

typedef struct{
  uint32_t id;
  float temperature;
  float vibration;
  float rpm;
} sensor_packet;

void setup(){
  Serial.begin(115200);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Gateway MAC: %s\n",WiFi.macAddress().c_str());
  Serial.printf("Connecting to Wi-Fi");
  while(WiFi.status() != WL_CONNECTED){
    delay(500);
    Serial.printf(".");
  }
  Serial.printf("\nConnected!\n");
  Serial.printf("IP address: %s\n",WiFi.localIP().toString().c_str());
}

void loop(){
  Serial.print("Wi-Fi status: ");
  Serial.println(WiFi.status());
  delay(1000);
}
