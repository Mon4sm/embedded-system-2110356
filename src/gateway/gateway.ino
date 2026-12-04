#include <WiFi.h>
#include <DHT.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <esp_now.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <math.h>
#include <stdarg.h>
#include <time.h>
#include <sys/time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include "secrets.h"
#include "root_ca.h"

#define DHTPIN 4
#define DHTTYPE DHT11
#define INA226_SDA 46
#define INA226_SCL 9
#define INA226_ALERT 6
#define P_HIGH 3
#define P_MEDIUM 2
#define P_LOW 1

uint8_t SENSOR_MAC[][6] = {
  {0x80, 0xB5, 0x4E, 0xC1, 0xAF, 0x90}
};

constexpr uint32_t CLUSTER_ID = 1;
constexpr bool MOCK = false;
// CSV training log: one row per received sensor packet; every other line starts with '#'.
constexpr bool CSV_LOG = true;
constexpr uint32_t CSV_HEADER_EVERY = 60;  // rows; the monitor usually attaches after boot
constexpr uint32_t NODE_TIMEOUT_MS = 60000;
constexpr uint32_t UPLOAD_INTERVAL_MS = 5000;
constexpr size_t SENSOR_COUNT = sizeof(SENSOR_MAC) / sizeof(SENSOR_MAC[0]);

DHT dht(DHTPIN, DHTTYPE);

QueueHandle_t readings = nullptr, uploads = nullptr;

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
  uint32_t last_seen[SENSOR_COUNT];
  bool alive[SENSOR_COUNT];
  struct timeval received_at;
  float humidity;
  float room_temperature;
  float voltage;
} telemetry;

telemetry latest = {};

TaskHandle_t receive_task = nullptr, upload_task = nullptr;

// Status/debug line. In CSV mode it is prefixed with "# " so CSV readers skip it.
// Formatted on the stack (no malloc, so it still prints when the heap is exhausted)
// and written at once so it cannot interleave with a CSV row. Long lines are truncated.
void status(const char *fmt, ...){
  char line[512];
  size_t used = 0;
  if(CSV_LOG){
    line[0] = '#';
    line[1] = ' ';
    used = 2;
  }
  va_list args;
  va_start(args, fmt);
  const int length = vsnprintf(line + used, sizeof(line) - used, fmt, args);
  va_end(args);
  if(length < 0){
    return;
  }
  used += length;
  if(used >= sizeof(line)){
    used = sizeof(line) - 1;
    line[used - 1] = '\n';  // truncated: keep the line terminated
  }
  Serial.write(reinterpret_cast<const uint8_t *>(line), used);
}

float read_humidity(){
  float humidity = dht.readHumidity();
  return humidity;
}

float read_roomtemp(){
  float temperature = dht.readTemperature();
  return temperature;
}

constexpr uint8_t INA226_ADDR = 0x40;      // A0 = A1 = GND
constexpr uint8_t INA226_REG_BUS_V = 0x02; // bus voltage register
constexpr float INA226_BUS_LSB_V = 1.25e-3f;

bool ina226_read_reg(uint8_t reg, uint16_t &value){
  Wire.beginTransmission(INA226_ADDR);
  Wire.write(reg);
  if(Wire.endTransmission(false) != 0){
    return false;
  }
  if(Wire.requestFrom(INA226_ADDR, (uint8_t)2) != 2){
    return false;
  }
  value = ((uint16_t)Wire.read() << 8) | Wire.read();
  return true;
}

float read_voltage(){
  uint16_t raw = 0;
  if(!ina226_read_reg(INA226_REG_BUS_V, raw)){
    return NAN;
  }
  return (raw & 0x7FFF) * INA226_BUS_LSB_V;
}

void package(telemetry &pkg, const packet &incoming){
  if(incoming.id == 0 || incoming.id > pkg.node_count){
    return;
  }
  const size_t index = incoming.id - 1;
  pkg.readings[index] = incoming;
  pkg.last_seen[index] = millis();
  pkg.alive[index] = true;
}

void receive(const esp_now_recv_info_t *info, const uint8_t *data, int len){
  if(data == nullptr || len != sizeof(packet) || !readings){
    return;
  }
  packet incoming;
  memcpy(&incoming, data, sizeof(incoming));
  xQueueSend(readings, &incoming, 0);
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

void print_csv_row(const packet &p, float ambient, float humidity, float voltage){
  static uint32_t rows = 0;
  if(rows++ % CSV_HEADER_EVERY == 0){
    Serial.print("uptime_ms,utc,node_id,temperature_c,vibration_mg,rpm,duty_pct,ambient_c,humidity_pct,bus_voltage_v\n");
  }
  struct timeval now;
  gettimeofday(&now, nullptr);
  char utc[28];
  if(!make_timestamp(now, utc, sizeof(utc))){
    utc[0] = '\0';  // NTP not synced yet
  }
  // Stack buffer instead of Serial.printf, which mallocs for lines over 64 chars.
  char row[160];
  const int length = snprintf(row, sizeof(row), "%lu,%s,%lu,%.2f,%.1f,%.0f,%ld,%.1f,%.1f,%.3f\n",
    millis(), utc, static_cast<unsigned long>(p.id), p.temperature, p.vibration, p.rpm,
    static_cast<long>(p.duty_cycle), ambient, humidity, voltage);
  if(length > 0 && length < static_cast<int>(sizeof(row))){
    Serial.write(reinterpret_cast<const uint8_t *>(row), length);
  }
}

void cloud_send(void *param){
  telemetry pkg = {};
  char timestamp[28];
  // One TLS connection kept alive across uploads: a fresh client + handshake every
  // 5 s leaked ~250 B of heap per upload.
  WiFiClientSecure tls;
  tls.setCACert(ROOT_CA_PEM);
  HTTPClient http;
  http.setReuse(true);
  const TickType_t interval = pdMS_TO_TICKS(UPLOAD_INTERVAL_MS);
  TickType_t last_wake = xTaskGetTickCount();
  for(;;){
    while(xQueueReceive(uploads, &pkg, 0) == pdTRUE){}
    vTaskDelayUntil(&last_wake, interval);
    if(!make_timestamp(pkg.received_at, timestamp, sizeof(timestamp))){
      status("Reading skipped: NTP clock not synchronized\n");
      continue;
    }
    JsonDocument doc;
    doc["cluster_id"] = pkg.cluster_id;
    doc["timestamp"] = timestamp;
    doc["node_count"] = pkg.node_count;
    doc["humidity"] = pkg.humidity;
    doc["room_temperature"] = pkg.room_temperature;
    doc["voltage"] = pkg.voltage;
    JsonArray array = doc["readings"].to<JsonArray>();
    for(uint32_t i=0;i<pkg.node_count;i++){
      JsonObject item = array.add<JsonObject>();
      bool node_alive = pkg.alive[i] && (uint32_t)(millis() - pkg.last_seen[i]) < NODE_TIMEOUT_MS;
      item["id"] = pkg.readings[i].id;
      item["alive"] = node_alive;
      item["temperature"] = node_alive ? pkg.readings[i].temperature : NAN;
      item["vibration"] = node_alive ? pkg.readings[i].vibration : NAN;
      item["rpm"] = node_alive ? pkg.readings[i].rpm : NAN;
      if(node_alive){
        item["duty_cycle"] = pkg.readings[i].duty_cycle;
      }
      else{
        item["duty_cycle"] = nullptr;
      }
    }
    String json;
    serializeJson(doc, json);
    if(!http.begin(tls, "https://embedded.monasm.com/data")){
      status("HTTP begin failed\n");
      continue;
    }
    http.setConnectTimeout(3000);
    http.setTimeout(3000);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", String("Bearer ") + GATEWAY_TOKEN);
    status("Attempting upload at %lu ms\n", millis());
    int http_status = http.POST(json);
    http.end();  // with setReuse(true) this keeps the connection open
    if(http_status < 0){
      tls.stop();  // broken connection: reconnect cleanly on the next upload
    }
    status("Upload status: %d\n", http_status);
    status("Payload: %s\n",json.c_str());
  }
}

void sensor_receive(void *param){
  packet incoming;
  static uint32_t last_mock = 0;
  static unsigned sample_number = 0;
  for(;;){
    bool have_packet = false;
    if(MOCK){
      vTaskDelay(pdMS_TO_TICKS(1000));
      have_packet = millis() - last_mock >= 5000;
    }
    else{
      have_packet = xQueueReceive(readings, &incoming, pdMS_TO_TICKS(UPLOAD_INTERVAL_MS)) == pdTRUE;
    }
    // Read the gateway's own sensors once per wake-up; every packet in this batch shares them.
    latest.humidity = read_humidity();
    latest.room_temperature = read_roomtemp();
    latest.voltage = read_voltage();
    auto record = [](const packet &p){
      package(latest, p);
      if(CSV_LOG){
        print_csv_row(p, latest.room_temperature, latest.humidity, latest.voltage);
      }
    };
    if(MOCK && have_packet){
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
        record(mock_reading);
      }
    }
    else if(have_packet){
      record(incoming);
      while(xQueueReceive(readings, &incoming, 0) == pdTRUE){
        record(incoming);
      }
    }
    gettimeofday(&latest.received_at, nullptr);
    xQueueOverwrite(uploads, &latest);
  }
}

void setup(){
  Serial.begin(115200);
  status("setup started!!\n");
  // 1=power-on 3=software 4=panic 5=int WDT 6=task WDT 7=other WDT 9=brownout (esp_reset_reason_t)
  status("reset reason: %d\n", static_cast<int>(esp_reset_reason()));
  dht.begin();
  Wire.begin(INA226_SDA, INA226_SCL, 100000);
  latest.cluster_id = CLUSTER_ID;
  latest.node_count = SENSOR_COUNT;
  for(uint32_t i=0;i<latest.node_count;i++){
    latest.readings[i].id = i + 1;
  }
  WiFi.mode(WIFI_STA);
  // Keep the radio awake: modem sleep makes the gateway miss most ESP-NOW packets,
  // and every missed ACK sends the sensor hopping to another channel.
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  status("Connecting to Wi-Fi\n");
  readings = xQueueCreate(16, sizeof(packet));
  uploads = xQueueCreate(1, sizeof(telemetry));
  if(!readings || !uploads){
    status("Queue creation failed\n");
    return;
  }
  if(!MOCK){
    if(esp_now_init() != ESP_OK || esp_now_register_recv_cb(receive) != ESP_OK){
      status("ESP-NOW receiver initialization failed\n");
      return;
    }
    for(size_t i=0;i<SENSOR_COUNT;i++){
      esp_now_peer_info_t peer = {};
      memcpy(peer.peer_addr, SENSOR_MAC[i], 6);
      peer.channel = 0;
      peer.encrypt = false;
      if(esp_now_add_peer(&peer) != ESP_OK){
        status("Failed to add sensor peer %u\n", (unsigned)i);
      }
    }
    status("ESP-NOW receiver ready\n");
  }
  else{
    status("Mock mode: uploading dummy cluster readings\n");
  }
  xTaskCreate(sensor_receive, "sensor_receive", 4096, nullptr, P_MEDIUM, &receive_task);
  xTaskCreate(cloud_send, "cloud_send", 8192, nullptr, P_LOW, &upload_task);
}

// Health line every 10 s: falling heap = leak/fragmentation, stack near 0 = overflow risk.
void heartbeat(){
  static unsigned long last = 0;
  if(millis() - last < 10000){
    return;
  }
  last = millis();
  status("heap free=%u min=%u largest=%u | stack free: rx=%u up=%u | uptime=%lu\n",
    static_cast<unsigned>(ESP.getFreeHeap()),
    static_cast<unsigned>(ESP.getMinFreeHeap()),
    static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
    receive_task ? static_cast<unsigned>(uxTaskGetStackHighWaterMark(receive_task)) : 0u,
    upload_task ? static_cast<unsigned>(uxTaskGetStackHighWaterMark(upload_task)) : 0u,
    millis());
}

void loop(){
  static bool connected = false;
  static unsigned long last_reconnect = millis();
  heartbeat();
  if(WiFi.status() != WL_CONNECTED){
    if(connected){
      connected = false;
      status("Wi-Fi disconnected; waiting to reconnect\n");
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
    status("Gateway MAC: %s | Wi-Fi channel: %d | IP: %s\n",WiFi.macAddress().c_str(),WiFi.channel(),WiFi.localIP().toString().c_str());
    configTime(0, 0, "pool.ntp.org");
  }
  delay(250);
}
