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
#include <Chirale_TensorFlowLite.h>
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/schema/schema_generated.h"
#include "model.h"

#define DHTPIN 4
#define DHTTYPE DHT11
#define INA226_SDA 46
#define INA226_SCL 9
#define INA226_ALERT 6
#define P_HIGH 3
#define P_MEDIUM 2
#define P_LOW 1

uint8_t SENSOR_MAC[][6] = {
  {0x80, 0xB5, 0x4E, 0xC3, 0x38, 0x8C},  // node 1 (index = NODE_ID - 1); from the sensor's "Sensor MAC:" boot line
  {0x80, 0xB5, 0x4E, 0xC1, 0xAD, 0x04},
};

constexpr uint32_t CLUSTER_ID = 1;
constexpr bool MOCK = false;
// CSV training log: one row per received sensor packet; every other line starts with '#'.
constexpr bool CSV_LOG = true;
constexpr uint32_t CSV_HEADER_EVERY = 60;  // rows; the monitor usually attaches after boot
constexpr uint32_t NODE_TIMEOUT_MS = 60000;

// Fault classifier (model.h): 5 standardized features -> 5 class logits.
constexpr int FEATURE_COUNT = 5;
constexpr int CLASS_COUNT = 5;
// Must match train.py: FEATURES = (Temperature, Vibration, Voltage, RPM, DutyCycle)
//                      STATES   = (normal, imbalance, overload, fan_stall, closed)
// StandardScaler (scaler_mean / scaler_scale) from the SAME training run as model.h
// (currently src/training_report.json). Update both together on every retrain. Same order:
//                                            temperature_c, vibration_mg,  bus_voltage_v, rpm,           duty_pct
constexpr float FEATURE_MEAN[FEATURE_COUNT] = {36.88762256f, 146.21869123f, 9.58820696f, 1851.47254902f, 63.33294118f};
constexpr float FEATURE_STD[FEATURE_COUNT]  = { 6.25074284f, 171.46759669f, 4.29313244f, 1425.04756970f, 31.93560821f};
const char *const CLASS_NAMES[CLASS_COUNT] = {"normal", "imbalance", "overload", "fan_stall", "closed"};
// Fan control per predicted class (same order). PID = let the sensor run its local PID.
constexpr int32_t PID = -1;
constexpr int32_t CLASS_DUTY[CLASS_COUNT] = {PID /*normal*/, 0 /*imbalance*/, 100 /*overload*/, PID /*fan_stall*/, PID /*closed*/};
constexpr bool CLASS_ALERT[CLASS_COUNT] = {false, false, false, true, true};
constexpr int CONFIRM_COUNT = 3;  // identical predictions in a row before the command changes
constexpr size_t TENSOR_ARENA_SIZE = 8 * 1024;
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

// Gateway -> sensor command; must match sensor.ino.
typedef struct{
  uint32_t id;
  int32_t duty_pct;  // 0..100 = forced duty, -1 = local PID
} command;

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

alignas(16) uint8_t tensor_arena[TENSOR_ARENA_SIZE];
tflite::MicroInterpreter *interpreter = nullptr;  // nullptr = classification disabled

void model_setup(){
  const tflite::Model *tfl_model = tflite::GetModel(model);
  if(tfl_model->version() != TFLITE_SCHEMA_VERSION){
    status("model error: schema %lu, expected %d\n", static_cast<unsigned long>(tfl_model->version()), TFLITE_SCHEMA_VERSION);
    return;
  }
  static tflite::MicroMutableOpResolver<1> resolver;
  resolver.AddFullyConnected();
  static tflite::MicroInterpreter static_interpreter(tfl_model, resolver, tensor_arena, TENSOR_ARENA_SIZE);
  if(static_interpreter.AllocateTensors() != kTfLiteOk){
    status("model error: AllocateTensors failed\n");
    return;
  }
  const TfLiteTensor *in = static_interpreter.input(0);
  const TfLiteTensor *out = static_interpreter.output(0);
  if(in->type != kTfLiteInt8 || out->type != kTfLiteInt8 ||
     in->dims->size != 2 || in->dims->data[1] != FEATURE_COUNT ||
     out->dims->size != 2 || out->dims->data[1] != CLASS_COUNT){
    status("model error: expected int8 [1,%d] -> [1,%d]\n", FEATURE_COUNT, CLASS_COUNT);
    return;
  }
  interpreter = &static_interpreter;
  status("model ready: arena used=%u bytes\n", static_cast<unsigned>(interpreter->arena_used_bytes()));
  bool placeholders = true;
  for(int i = 0; i < FEATURE_COUNT; ++i){
    placeholders = placeholders && FEATURE_MEAN[i] == 0.0f && FEATURE_STD[i] == 1.0f;
  }
  if(placeholders){
    status("model: scaler placeholders, predictions are meaningless\n");
  }
}

// Runs the classifier on one reading. Returns false (no prediction) if the model
// is unavailable or any input is NaN.
bool classify(const packet &p, float voltage, int &cls, float &confidence){
  if(!interpreter){
    return false;
  }
  const float features[FEATURE_COUNT] = {
    p.temperature, p.vibration, voltage, p.rpm, static_cast<float>(p.duty_cycle)};
  TfLiteTensor *in = interpreter->input(0);
  const float in_scale = in->params.scale;
  const int in_zero = in->params.zero_point;
  for(int i = 0; i < FEATURE_COUNT; ++i){
    if(isnan(features[i])){
      return false;
    }
    const float z = (features[i] - FEATURE_MEAN[i]) / FEATURE_STD[i];
    const long q = lrintf(z / in_scale) + in_zero;  // np.rint, as in train.py evaluate_int8
    in->data.int8[i] = static_cast<int8_t>(q < -128 ? -128 : (q > 127 ? 127 : q));
  }
  if(interpreter->Invoke() != kTfLiteOk){
    return false;
  }
  const TfLiteTensor *out = interpreter->output(0);
  float logits[CLASS_COUNT];
  cls = 0;
  for(int i = 0; i < CLASS_COUNT; ++i){
    logits[i] = (out->data.int8[i] - out->params.zero_point) * out->params.scale;
    if(logits[i] > logits[cls]){
      cls = i;
    }
  }
  float sum = 0.0f;
  for(int i = 0; i < CLASS_COUNT; ++i){
    sum += expf(logits[i] - logits[cls]);
  }
  confidence = 1.0f / sum;  // softmax probability of the winning class
  return true;
}

// cls < 0 = no prediction (prediction columns left empty).
// Command counters, printed in the heartbeat (boot-time lines are lost before the monitor attaches).
// acked/no_ack are MAC-level ACKs from the sensor radio, counted in the Wi-Fi task.
volatile uint32_t cmd_queued = 0, cmd_send_err = 0, cmd_acked = 0, cmd_no_ack = 0;
volatile esp_err_t cmd_last_err = ESP_OK;
void command_sent(const esp_now_send_info_t *, esp_now_send_status_t result){
  if(result == ESP_NOW_SEND_SUCCESS){
    ++cmd_acked;
  }
  else{
    ++cmd_no_ack;
  }
}

struct control_state{
  int candidate = -1;
  int streak = 0;
  int active = -1;
  int32_t duty = PID;
};

// Debounce the prediction, update the node's command on a confirmed change, and send it.
// Sent after every packet so the sensor's 5 s command timeout doesn't expire.
void control(const packet &p, int cls){
  static control_state state[SENSOR_COUNT];
  if(p.id == 0 || p.id > SENSOR_COUNT){
    return;
  }
  control_state &node = state[p.id - 1];
  if(cls >= 0){
    if(cls == node.candidate){
      if(node.streak < CONFIRM_COUNT){
        ++node.streak;
      }
    }
    else{
      node.candidate = cls;
      node.streak = 1;
    }
    if(node.streak >= CONFIRM_COUNT && cls != node.active){
      node.active = cls;
      node.duty = CLASS_DUTY[cls];
      if(node.duty == PID){
        status("control node %u: %s -> duty PID\n", (unsigned)p.id, CLASS_NAMES[cls]);
      }
      else{
        status("control node %u: %s -> duty %ld%%\n", (unsigned)p.id, CLASS_NAMES[cls], (long)node.duty);
      }
      if(CLASS_ALERT[cls]){
        status("ALERT node %u: %s\n", (unsigned)p.id, CLASS_NAMES[cls]);
      }
    }
  }
  const command cmd{p.id, node.duty};
  const esp_err_t err = esp_now_send(SENSOR_MAC[p.id - 1], reinterpret_cast<const uint8_t *>(&cmd), sizeof(cmd));
  if(err == ESP_OK){
    ++cmd_queued;
  }
  else{
    ++cmd_send_err;
    cmd_last_err = err;
  }
}

void print_csv_row(const packet &p, float ambient, float humidity, float voltage, int cls, float confidence){
  static uint32_t rows = 0;
  if(rows++ % CSV_HEADER_EVERY == 0){
    Serial.print("uptime_ms,utc,node_id,temperature_c,vibration_mg,rpm,duty_pct,ambient_c,humidity_pct,bus_voltage_v,predicted,confidence\n");
  }
  struct timeval now;
  gettimeofday(&now, nullptr);
  char utc[28];
  if(!make_timestamp(now, utc, sizeof(utc))){
    utc[0] = '\0';  // NTP not synced yet
  }
  char prediction[32] = ",";
  if(cls >= 0){
    snprintf(prediction, sizeof(prediction), "%s,%.2f", CLASS_NAMES[cls], confidence);
  }
  // Stack buffer instead of Serial.printf, which mallocs for lines over 64 chars.
  char row[192];
  const int length = snprintf(row, sizeof(row), "%lu,%s,%lu,%.2f,%.1f,%.0f,%ld,%.1f,%.1f,%.3f,%s\n",
    millis(), utc, static_cast<unsigned long>(p.id), p.temperature, p.vibration, p.rpm,
    static_cast<long>(p.duty_cycle), ambient, humidity, voltage, prediction);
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
      int cls = -1;
      float confidence = 0.0f;
      if(!classify(p, latest.voltage, cls, confidence)){
        cls = -1;
      }
      if(!MOCK){
        control(p, cls);
      }
      if(CSV_LOG){
        print_csv_row(p, latest.room_temperature, latest.humidity, latest.voltage, cls, confidence);
      }
      else if(cls >= 0){
        status("class: %s (%.2f)\n", CLASS_NAMES[cls], confidence);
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
  model_setup();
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
    if(esp_now_init() != ESP_OK || esp_now_register_recv_cb(receive) != ESP_OK ||
       esp_now_register_send_cb(command_sent) != ESP_OK){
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
  xTaskCreate(sensor_receive, "sensor_receive", 6144, nullptr, P_MEDIUM, &receive_task);
  xTaskCreate(cloud_send, "cloud_send", 8192, nullptr, P_LOW, &upload_task);
}

// Health line every 10 s: falling heap = leak/fragmentation, stack near 0 = overflow risk.
void heartbeat(){
  static unsigned long last = 0;
  if(millis() - last < 10000){
    return;
  }
  last = millis();
  status("cmd: queued=%lu send_err=%lu (%s) acked=%lu no_ack=%lu\n",
    (unsigned long)cmd_queued, (unsigned long)cmd_send_err, esp_err_to_name(cmd_last_err),
    (unsigned long)cmd_acked, (unsigned long)cmd_no_ack);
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
