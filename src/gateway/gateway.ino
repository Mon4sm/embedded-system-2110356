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
#include <freertos/event_groups.h>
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
  // Index = NODE_ID - 1. Every node listed here is uploaded on every snapshot: a node
  // that has not sent a packet within NODE_TIMEOUT_MS goes up as "alive":false with
  // null readings, so the cloud always knows which nodes are offline.
  {0x80, 0xB5, 0x4E, 0xC3, 0x38, 0x8C},  // node 1, from the sensor's "Sensor MAC:" boot line
  {0x80, 0xB5, 0x4E, 0xC1, 0xAD, 0x04},  // node 2
  {0xD4, 0x05, 0x92, 0xE6, 0xBB, 0xAC},  // node 3
};

constexpr uint32_t CLUSTER_ID = 1;
constexpr bool MOCK = false;
// CSV training log: one row per received sensor packet; every other line starts with '#'.
constexpr bool CSV_LOG = true;
constexpr uint32_t CSV_HEADER_EVERY = 60;  // rows; the monitor usually attaches after boot
constexpr uint32_t NODE_TIMEOUT_MS = 10000;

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
// Overload rule on top of the model: the component must be this much hotter than the room
// (DHT11). Otherwise the room itself is hot, the fan cannot help, and it is treated as normal.
constexpr float OVERLOAD_MIN_DELTA_C = 5.0f;
constexpr int CLASS_NORMAL = 0, CLASS_OVERLOAD = 2;  // indices in CLASS_NAMES
constexpr size_t TENSOR_ARENA_SIZE = 8 * 1024;
constexpr uint32_t UPLOAD_INTERVAL_MS = 5000;
constexpr uint32_t ENV_INTERVAL_MS = 2000;   // DHT11 cannot be read faster than every 2 s
constexpr size_t BACKLOG_SIZE = 360;         // store-and-forward: 30 min of snapshots at 5 s
constexpr int MAX_UPLOADS_PER_CYCLE = 12;    // drain a backlog without starving new snapshots
constexpr size_t SENSOR_COUNT = sizeof(SENSOR_MAC) / sizeof(SENSOR_MAC[0]);

DHT dht(DHTPIN, DHTTYPE);

// RTOS objects:
//   readings : ESP-NOW callback -> control_task      (queue, 16 packets)
//   env      : env_task -> control_task              (1-slot mailbox, latest gateway sensors)
//   uploads  : control_task -> cloud_task            (1-slot mailbox, latest snapshot)
//   net_events: loop() supervisor -> cloud_task      (event group: Wi-Fi up, clock synced)
QueueHandle_t readings = nullptr, uploads = nullptr, env = nullptr;
EventGroupHandle_t net_events = nullptr;
constexpr EventBits_t NET_UP = BIT0;
constexpr EventBits_t TIME_SYNCED = BIT1;

// Sensor -> gateway packet; must match sensor.ino.
typedef struct{
  uint32_t id;
  uint32_t seq;  // +1 per new reading; a retransmission repeats it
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
  int8_t cls[SENSOR_COUNT];  // confirmed (debounced) class index, -1 = none yet; uploaded as "cls"
  struct timeval received_at;
  uint32_t snapshot_ms;  // millis() when control_task published this snapshot; liveness is judged here
  float humidity;
  float room_temperature;
  float voltage;
} telemetry;

typedef struct{
  float humidity;
  float room_temperature;
  float voltage;
} env_reading;

telemetry latest = {};

TaskHandle_t control_handle = nullptr, env_handle = nullptr, cloud_handle = nullptr;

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

// Manual overrides from the dashboard: every POST /data response lists the active ones
// (dashboard/main.py active_overrides). A node missing from the list has no override.
// Written by cloud_task, read by control() in control_task.
constexpr uint32_t OVERRIDE_CONTACT_TIMEOUT_MS = 3 * UPLOAD_INTERVAL_MS;  // no dashboard reply this long -> drop overrides
struct manual_override{
  bool active;
  int32_t duty;       // 0..100 %
  uint32_t until_ms;  // millis() when the dashboard's 5-minute request expires
};
manual_override overrides[SENSOR_COUNT] = {};
uint32_t last_dashboard_contact = 0;
portMUX_TYPE override_lock = portMUX_INITIALIZER_UNLOCKED;

// True (and sets duty) while node `id` has a live dashboard override.
bool manual_duty(uint32_t id, int32_t &duty){
  if(id == 0 || id > SENSOR_COUNT){
    return false;
  }
  const uint32_t now = millis();
  bool active = false;
  portENTER_CRITICAL(&override_lock);
  const manual_override &o = overrides[id - 1];
  if(o.active && (int32_t)(o.until_ms - now) > 0 &&
     now - last_dashboard_contact < OVERRIDE_CONTACT_TIMEOUT_MS){
    duty = o.duty;
    active = true;
  }
  portEXIT_CRITICAL(&override_lock);
  return active;
}

// Replace the override table with the one in a POST /data response body.
void apply_overrides(const String &body){
  JsonDocument doc;
  if(deserializeJson(doc, body)){
    status("override: unreadable dashboard response\n");
    return;
  }
  const uint32_t now = millis();
  manual_override fresh[SENSOR_COUNT] = {};
  for(JsonObject item : doc["overrides"].as<JsonArray>()){
    const uint32_t id = item["node_id"] | 0u;
    const int32_t duty = item["duty_cycle"] | -1;
    const int32_t remaining = item["remaining_ms"] | 0;
    if(id == 0 || id > SENSOR_COUNT || duty < 0 || duty > 100 || remaining <= 0){
      continue;
    }
    fresh[id - 1] = {true, duty, now + (uint32_t)remaining};
  }
  manual_override old[SENSOR_COUNT];
  portENTER_CRITICAL(&override_lock);
  memcpy(old, overrides, sizeof(old));
  memcpy(overrides, fresh, sizeof(fresh));
  last_dashboard_contact = now;
  portEXIT_CRITICAL(&override_lock);
  for(size_t i=0;i<SENSOR_COUNT;i++){
    if(fresh[i].active && (!old[i].active || old[i].duty != fresh[i].duty)){
      status("override node %u: %ld%% (%lu s left)\n", (unsigned)(i + 1), (long)fresh[i].duty,
        (unsigned long)((fresh[i].until_ms - now) / 1000));
    }
    else if(!fresh[i].active && old[i].active){
      status("override node %u: cleared, back to auto\n", (unsigned)(i + 1));
    }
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
// Check a model "overload" against dT = component - room temperature. Returns the class to
// act on: overload stays only if dT >= OVERLOAD_MIN_DELTA_C; without a room reading (NaN)
// the model is trusted, which errs on the side of cooling.
int check_overload(const packet &p, int cls, float room_c){
  static bool rejecting[SENSOR_COUNT] = {};
  if(p.id == 0 || p.id > SENSOR_COUNT){
    return cls;
  }
  bool &logged = rejecting[p.id - 1];
  if(cls != CLASS_OVERLOAD || isnan(room_c) || isnan(p.temperature)){
    logged = false;
    return cls;
  }
  const float delta = p.temperature - room_c;
  if(delta >= OVERLOAD_MIN_DELTA_C){
    logged = false;
    return cls;
  }
  if(!logged){  // once per streak, so the CSV log stays readable
    logged = true;
    status("overload rejected node %u: dT=%.1f C < %.1f C (room %.1f C) -> normal\n",
      (unsigned)p.id, delta, OVERLOAD_MIN_DELTA_C, room_c);
  }
  return CLASS_NORMAL;
}

// Returns the node's confirmed class (-1 = none yet), which is what gets uploaded as "cls".
int control(const packet &p, int cls){
  static control_state state[SENSOR_COUNT];
  if(p.id == 0 || p.id > SENSOR_COUNT){
    return -1;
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
  int32_t duty = node.duty;
  manual_duty(p.id, duty);  // a dashboard override beats the model
  const command cmd{p.id, duty};
  const esp_err_t err = esp_now_send(SENSOR_MAC[p.id - 1], reinterpret_cast<const uint8_t *>(&cmd), sizeof(cmd));
  if(err == ESP_OK){
    ++cmd_queued;
  }
  else{
    ++cmd_send_err;
    cmd_last_err = err;
  }
  return node.active;
}

// Per-node sequence statistics (control_task only): delivery rate = unique / sensor attempts.
struct seq_stats{
  bool seen;
  uint32_t last;
  uint32_t unique;
  uint32_t duplicates;
  uint32_t missed;
};
seq_stats rx_stats[SENSOR_COUNT] = {};

// False for a retransmission of a packet we already have (its ACK was lost).
bool accept_seq(const packet &p){
  if(p.id == 0 || p.id > SENSOR_COUNT){
    return false;
  }
  seq_stats &st = rx_stats[p.id - 1];
  if(st.seen && p.seq == st.last){
    ++st.duplicates;
    return false;
  }
  if(st.seen && p.seq > st.last){
    st.missed += p.seq - st.last - 1;
  }
  else if(st.seen && p.seq < st.last){
    status("node %u restarted (seq %lu -> %lu); counters reset\n", (unsigned)p.id,
      (unsigned long)st.last, (unsigned long)p.seq);
    st = {};
  }
  st.seen = true;
  st.last = p.seq;
  ++st.unique;
  return true;
}

// Medium priority: slow gateway sensors (DHT11 blocks ~20 ms with interrupts off),
// kept out of the control path and published as the latest value.
void env_task(void *param){
  const TickType_t interval = pdMS_TO_TICKS(ENV_INTERVAL_MS);
  TickType_t last_wake = xTaskGetTickCount();
  for(;;){
    const env_reading reading{read_humidity(), read_roomtemp(), read_voltage()};
    xQueueOverwrite(env, &reading);
    vTaskDelayUntil(&last_wake, interval);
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

// Store-and-forward backlog (cloud_task only). Snapshots are queued with `alive`
// already resolved, then uploaded oldest first; the server ignores duplicates
// (same cluster_id + timestamp), so a retried upload is harmless.
telemetry backlog[BACKLOG_SIZE];
size_t backlog_head = 0, backlog_count = 0;
uint32_t backlog_dropped = 0;

void backlog_push(const telemetry &snapshot){
  if(backlog_count == BACKLOG_SIZE){
    backlog_head = (backlog_head + 1) % BACKLOG_SIZE;  // full: drop the oldest
    --backlog_count;
    ++backlog_dropped;
  }
  backlog[(backlog_head + backlog_count) % BACKLOG_SIZE] = snapshot;
  ++backlog_count;
}

void build_payload(const telemetry &pkg, const char *timestamp, String &json){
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
    const bool node_alive = pkg.alive[i];  // resolved when the snapshot was captured
    item["id"] = pkg.readings[i].id;
    item["alive"] = node_alive;
    item["temperature"] = node_alive ? pkg.readings[i].temperature : NAN;
    item["vibration"] = node_alive ? pkg.readings[i].vibration : NAN;
    item["rpm"] = node_alive ? pkg.readings[i].rpm : NAN;
    if(node_alive){
      item["duty_cycle"] = pkg.readings[i].duty_cycle;
      item["seq"] = pkg.readings[i].seq;
    }
    else{
      item["duty_cycle"] = nullptr;
    }
    // Confirmed (debounced) class for the dashboard / Discord bot; omitted until known.
    if(node_alive && pkg.cls[i] >= 0 && pkg.cls[i] < CLASS_COUNT){
      item["cls"] = CLASS_NAMES[pkg.cls[i]];
    }
  }
  serializeJson(doc, json);
}

// Low priority: HTTPS can block for seconds and must never delay the control loop.
void cloud_task(void *param){
  telemetry pkg = {};
  char timestamp[28];
  // One TLS connection kept alive across uploads: a fresh client + handshake every
  // 5 s leaked ~250 B of heap per upload.
  WiFiClientSecure tls;
  tls.setCACert(ROOT_CA_PEM);
  HTTPClient http;
  http.setReuse(true);
  bool cloud_ok = true;
  const TickType_t interval = pdMS_TO_TICKS(UPLOAD_INTERVAL_MS);
  TickType_t last_wake = xTaskGetTickCount();
  for(;;){
    while(xQueueReceive(uploads, &pkg, 0) == pdTRUE){}
    vTaskDelayUntil(&last_wake, interval);

    // 1. Capture: queue the snapshot (liveness was already decided by control_task).
    if(xEventGroupGetBits(net_events) & TIME_SYNCED){
      if(make_timestamp(pkg.received_at, timestamp, sizeof(timestamp))){
        backlog_push(pkg);
      }
    }
    else{
      status("Reading skipped: NTP clock not synchronized\n");
    }

    // 2. Forward: oldest first; stop at the first failure and keep the rest for later.
    if(!(xEventGroupGetBits(net_events) & NET_UP)){
      if(cloud_ok){
        cloud_ok = false;
        status("cloud down (no Wi-Fi): buffering\n");
      }
      continue;
    }
    for(int sent = 0; sent < MAX_UPLOADS_PER_CYCLE && backlog_count > 0; ++sent){
      const telemetry &oldest = backlog[backlog_head];
      if(!make_timestamp(oldest.received_at, timestamp, sizeof(timestamp))){
        backlog_head = (backlog_head + 1) % BACKLOG_SIZE;  // cannot be uploaded: discard
        --backlog_count;
        continue;
      }
      String json;
      build_payload(oldest, timestamp, json);
      if(!http.begin(tls, "https://embedded.monasm.com/data")){
        status("HTTP begin failed\n");
        break;
      }
      http.setConnectTimeout(3000);
      http.setTimeout(3000);
      http.addHeader("Content-Type", "application/json");
      http.addHeader("Authorization", String("Bearer ") + GATEWAY_TOKEN);
      status("Attempting upload at %lu ms (backlog %u)\n", millis(), (unsigned)backlog_count);
      const int http_status = http.POST(json);
      const bool delivered = http_status == 200 || http_status == 201;
      if(delivered){
        apply_overrides(http.getString());  // read before end(): the response lists active overrides
      }
      http.end();  // with setReuse(true) this keeps the connection open
      if(http_status < 0){
        tls.stop();  // broken connection: reconnect cleanly on the next upload
      }
      status("Upload status: %d\n", http_status);
      status("Payload: %s\n", json.c_str());
      // Invalid payload (422 etc.): a retry can never succeed. Auth/rate-limit errors are kept.
      const bool rejected = http_status >= 400 && http_status < 500 && http_status != 401 &&
        http_status != 403 && http_status != 408 && http_status != 429;
      if(delivered || rejected){
        backlog_head = (backlog_head + 1) % BACKLOG_SIZE;
        --backlog_count;
      }
      if(rejected){
        continue;
      }
      if(!delivered){
        if(cloud_ok){
          cloud_ok = false;
          status("cloud down (status %d): buffering\n", http_status);
        }
        break;  // network error or server error: keep the snapshot, retry next cycle
      }
      if(!cloud_ok){
        cloud_ok = true;
        status("cloud back: flushing %u buffered snapshot(s)\n", (unsigned)backlog_count);
      }
    }
  }
}

// High priority: the closed loop (packet -> classify -> fan command) must not wait on
// slow sensors or the network.
void control_task(void *param){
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
    // Latest gateway sensors from env_task (NaN until the first reading).
    env_reading gateway_env{NAN, NAN, NAN};
    xQueuePeek(env, &gateway_env, 0);
    latest.humidity = gateway_env.humidity;
    latest.room_temperature = gateway_env.room_temperature;
    latest.voltage = gateway_env.voltage;
    auto record = [](const packet &p){
      if(!MOCK && !accept_seq(p)){
        return;  // retransmission of a packet already handled
      }
      package(latest, p);
      int cls = -1;
      float confidence = 0.0f;
      if(!classify(p, latest.voltage, cls, confidence)){
        cls = -1;
      }
      if(!MOCK){
        // The CSV keeps the raw model output; the dT-checked class drives control and upload.
        const int decided = cls >= 0 ? check_overload(p, cls, latest.room_temperature) : cls;
        const int confirmed = control(p, decided);
        if(p.id >= 1 && p.id <= SENSOR_COUNT){
          latest.cls[p.id - 1] = confirmed;
        }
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
          static_cast<uint32_t>(sample_number),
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
    // Liveness: a node is alive while its last packet is younger than NODE_TIMEOUT_MS,
    // decided here with the live clock, in the task that records the packets.
    const uint32_t now_ms = millis();
    for(uint32_t i=0;i<latest.node_count;i++){
      if(latest.alive[i] && now_ms - latest.last_seen[i] >= NODE_TIMEOUT_MS){
        latest.alive[i] = false;
      }
    }
    gettimeofday(&latest.received_at, nullptr);
    latest.snapshot_ms = now_ms;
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
    latest.cls[i] = -1;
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
  env = xQueueCreate(1, sizeof(env_reading));
  net_events = xEventGroupCreate();
  if(!readings || !uploads || !env || !net_events){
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
  // Priorities: control (closed loop) > env (slow local sensors) > cloud (blocking HTTPS).
  // loop() is the Wi-Fi/NTP supervisor at priority 1 and signals cloud_task via net_events.
  xTaskCreate(control_task, "control", 6144, nullptr, P_HIGH, &control_handle);
  xTaskCreate(env_task, "env", 3072, nullptr, P_MEDIUM, &env_handle);
  xTaskCreate(cloud_task, "cloud", 8192, nullptr, P_LOW, &cloud_handle);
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
  for(size_t i=0;i<SENSOR_COUNT;i++){
    if(rx_stats[i].seen){
      status("rx node %u: seq=%lu unique=%lu dup=%lu missed=%lu\n", (unsigned)(i + 1),
        (unsigned long)rx_stats[i].last, (unsigned long)rx_stats[i].unique,
        (unsigned long)rx_stats[i].duplicates, (unsigned long)rx_stats[i].missed);
    }
  }
  for(size_t i=0;i<SENSOR_COUNT;i++){
    status("node %u: alive=%d, last packet %lu ms ago\n", (unsigned)(i + 1), latest.alive[i] ? 1 : 0,
      latest.last_seen[i] ? (unsigned long)(millis() - latest.last_seen[i]) : 0UL);
  }
  status("backlog=%u dropped=%lu | heap free=%u min=%u largest=%u | stack free: control=%u env=%u cloud=%u | uptime=%lu\n",
    (unsigned)backlog_count, (unsigned long)backlog_dropped,
    static_cast<unsigned>(ESP.getFreeHeap()),
    static_cast<unsigned>(ESP.getMinFreeHeap()),
    static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
    control_handle ? static_cast<unsigned>(uxTaskGetStackHighWaterMark(control_handle)) : 0u,
    env_handle ? static_cast<unsigned>(uxTaskGetStackHighWaterMark(env_handle)) : 0u,
    cloud_handle ? static_cast<unsigned>(uxTaskGetStackHighWaterMark(cloud_handle)) : 0u,
    millis());
}

void loop(){
  static bool connected = false;
  static unsigned long last_reconnect = millis();
  heartbeat();
  if(net_events && time(nullptr) > 1577836800){  // clock set by NTP (after 2020-01-01)
    xEventGroupSetBits(net_events, TIME_SYNCED);
  }
  if(WiFi.status() != WL_CONNECTED){
    if(net_events){
      xEventGroupClearBits(net_events, NET_UP);
    }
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
  if(net_events){
    xEventGroupSetBits(net_events, NET_UP);
  }
  if(!connected){
    connected = true;
    status("Gateway MAC: %s | Wi-Fi channel: %d | IP: %s\n",WiFi.macAddress().c_str(),WiFi.channel(),WiFi.localIP().toString().c_str());
    configTime(0, 0, "pool.ntp.org");
  }
  delay(250);
}
