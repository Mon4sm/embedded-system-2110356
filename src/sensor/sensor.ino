// Fan model: Nidec G1238C12B8ZP-C1
#include <WiFi.h>
#include <Wire.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <math.h>

constexpr uint32_t NODE_ID = 1;
const uint8_t GATEWAY_MAC[] = {0x80, 0xB5, 0x4E, 0xC1, 0xBC, 0x50};

constexpr int MPU_SCL = 17;
constexpr int MPU_SDA = 18;
constexpr int TEMP_AO = 4;
constexpr int PWM_PIN = 40;   // fan CONT
constexpr int TACH_PIN = 1;  // fan SIG
constexpr int PWM_MAX = 255;
constexpr float TACH_PULSES_PER_REV = 4.0f;  // per fan datasheet
constexpr int VIBRATION_SAMPLES = 50;
constexpr unsigned long SAMPLE_INTERVAL_MS = 1000;
constexpr unsigned long GATEWAY_TIMEOUT_MS = 5000;  // no ESP-NOW ack for this long = offline
constexpr uint8_t SEND_RETRIES = 2;        // resend a NACKed packet this many times (same seq)
constexpr uint8_t HOP_AFTER_FAILURES = 3;  // consecutive failed sends before trying another channel

// Local PI controller (fallback while the gateway is unreachable).
// Error = temperature - setpoint, so a hotter component means a faster fan.
constexpr float PID_SETPOINT_C = 40.0f;
constexpr float PID_KP = 10.0f;      // % duty per degC (tune on the real heatsink)
constexpr float PID_KI = 0.2f;       // % duty per degC per second (tune on the real heatsink)
constexpr float PID_MIN_DUTY = 20.0f;  // %; the fan never fully stops under PID
constexpr float PID_MAX_DUTY = 100.0f; // %
constexpr float FAILSAFE_DUTY = 100.0f; // % when the temperature reading is invalid

// KY-028: VCC -- fixed resistance -- AO -- 10k NTC (B=3950) -- GND, powered from 3.3V.
// AO falls as temperature rises. KY028_FIXED_OHMS was calibrated from one point:
// AO ~540 mV at 21.7 C (gateway DHT11 reference, +/-2 C).
// Re-calibrate if the module's trim pot is turned.
// The DO comparator pin is not used.
constexpr float KY028_VCC_MV = 3300.0f;
constexpr float KY028_FIXED_OHMS = 59280.0f;
constexpr float KY028_NTC_OHMS_25C = 10000.0f;
constexpr float KY028_NTC_BETA = 3950.0f;

// Sensor -> gateway packet; must match gateway.ino.
struct Packet {
  uint32_t id;
  uint32_t seq;  // +1 per new reading; a retransmission repeats it
  float temperature;
  float vibration;  // mg
  float rpm;
  int32_t duty_cycle;
};

// Gateway -> sensor command; must match gateway.ino.
struct Command {
  uint32_t id;
  int32_t duty_pct;  // 0..100 = forced duty, -1 = local PID
};

portMUX_TYPE tach_lock = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE command_lock = portMUX_INITIALIZER_UNLOCKED;
int32_t command_duty = -1;
unsigned long command_at = 0;
bool command_received = false;
volatile uint32_t pulse_count = 0;
QueueHandle_t send_results = nullptr;
bool radio_ready = false;
bool send_pending = false;
Packet last_packet{};          // the packet being delivered (retries resend it unchanged)
uint32_t next_seq = 0;
uint8_t retries_left = 0;
bool retry_due = false;
uint8_t consecutive_failures = 0;
uint32_t send_attempts = 0;    // every esp_now_send call, retries included
uint32_t send_acked = 0;       // MAC-level ACKs from the gateway
bool i2c_ready = false;
uint8_t mpu_address = 0;
uint8_t channel = 1;
uint8_t first_channel = 1;
uint8_t last_channel = 11;
unsigned long last_sample = 0;
int duty_cycle = PWM_MAX / 2;
unsigned long last_ack = 0;  // millis() of the last successful send to the gateway
bool gateway_online = false;
bool pid_active = false;
float pid_integral = 0.0f;  // % duty

// One PI step. Returns the new duty in percent.
float pidStep(float temperature, float dt_s){
  if(isnan(temperature)){
    return FAILSAFE_DUTY;
  }
  const float error = temperature - PID_SETPOINT_C;
  const float proportional = PID_KP * error;
  if(!pid_active){
    // Bumpless start: continue from the duty the fan is already running at.
    pid_active = true;
    pid_integral = constrain(duty_cycle * 100.0f / PWM_MAX - proportional, 0.0f, PID_MAX_DUTY);
  }
  const float candidate = constrain(pid_integral + PID_KI * error * dt_s, 0.0f, PID_MAX_DUTY);
  const float output = proportional + candidate;
  // Anti-windup: only integrate when it does not push further into a saturated limit.
  if(output > PID_MAX_DUTY){
    if(error < 0.0f){
      pid_integral = candidate;
    }
    return PID_MAX_DUTY;
  }
  if(output < PID_MIN_DUTY){
    if(error > 0.0f){
      pid_integral = candidate;
    }
    return PID_MIN_DUTY;
  }
  pid_integral = candidate;
  return output;
}

void setDutyPercent(float percent){
  duty_cycle = lroundf(constrain(percent, 0.0f, 100.0f) * PWM_MAX / 100.0f);
  ledcWrite(PWM_PIN, duty_cycle);
}

void IRAM_ATTR countPulse(){
  portENTER_CRITICAL_ISR(&tach_lock);
  ++pulse_count;
  portEXIT_CRITICAL_ISR(&tach_lock);
}

bool writeMpuRegister(uint8_t address, uint8_t reg, uint8_t value){
  Wire.beginTransmission(address);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

float readVibration(){
  if(!i2c_ready){
    return NAN;
  }
  if(!mpu_address){
    for(uint8_t address = 0x68; address <= 0x69; ++address){
      if(writeMpuRegister(address, 0x6b, 0x00) &&
         writeMpuRegister(address, 0x1c, 0x00)){
        mpu_address = address;
        break;
      }
    }
    return NAN;
  }

  // Vibration = standard deviation of |acceleration| over a burst of samples, in mg.
  // This removes gravity and the sensor's static offset.
  float sum = 0.0f;
  float sum_squared = 0.0f;
  for(int sample = 0; sample < VIBRATION_SAMPLES; ++sample){
    Wire.beginTransmission(mpu_address);
    Wire.write(0x3b);
    if(Wire.endTransmission(false) != 0 || Wire.requestFrom(mpu_address, 6) != 6){
      mpu_address = 0;
      return NAN;
    }
    float magnitude_squared = 0.0f;
    for(int axis = 0; axis < 3; ++axis){
      const uint16_t high = Wire.read();
      const uint16_t low = Wire.read();
      const float acceleration = static_cast<int16_t>((high << 8) | low) / 16384.0f;
      magnitude_squared += acceleration * acceleration;
    }
    const float magnitude = sqrtf(magnitude_squared);
    sum += magnitude;
    sum_squared += magnitude * magnitude;
    delayMicroseconds(1000);
  }
  const float mean = sum / VIBRATION_SAMPLES;
  return 1000.0f * sqrtf(fmaxf(sum_squared / VIBRATION_SAMPLES - mean * mean, 0.0f));
}

float readTemperature(){
  float millivolts = 0.0f;
  for(int i = 0; i < 8; ++i){
    millivolts += analogReadMilliVolts(TEMP_AO);
  }
  millivolts /= 8.0f;
  if(millivolts < 20.0f || millivolts > 3050.0f){
    return NAN;  // AO near a rail: sensor unplugged or shorted
  }
  const float ntc_ohms = KY028_FIXED_OHMS * millivolts / (KY028_VCC_MV - millivolts);
  const float kelvin = 1.0f / (1.0f / 298.15f + logf(ntc_ohms / KY028_NTC_OHMS_25C) / KY028_NTC_BETA);
  return kelvin - 273.15f;
}

void onSend(const esp_now_send_info_t *, esp_now_send_status_t status){
  xQueueOverwrite(send_results, &status);
}

void onReceive(const esp_now_recv_info_t *, const uint8_t *data, int len){
  if(data == nullptr || len != sizeof(Command)){
    return;
  }
  Command command;
  memcpy(&command, data, sizeof(command));
  if(command.id != NODE_ID){
    return;
  }
  portENTER_CRITICAL(&command_lock);
  command_duty = command.duty_pct;
  command_at = millis();
  command_received = true;
  portEXIT_CRITICAL(&command_lock);
}

void tryNextChannel();

// A send failed (NACK or esp_now_send error): retry the same packet, and only hop
// channel after several failures in a row (a single lost ACK is not a channel problem).
void sendFailed(){
  if(++consecutive_failures >= HOP_AFTER_FAILURES){
    consecutive_failures = 0;
    tryNextChannel();
  }
  if(retries_left > 0){
    --retries_left;
    retry_due = true;
  }
}

void transmit(){
  ++send_attempts;
  send_pending = esp_now_send(GATEWAY_MAC,
    reinterpret_cast<const uint8_t *>(&last_packet), sizeof(last_packet)) == ESP_OK;
  if(!send_pending){
    sendFailed();
  }
}

void tryNextChannel(){
  for(uint8_t attempt = first_channel; attempt <= last_channel; ++attempt){
    channel = channel >= last_channel ? first_channel : channel + 1;
    if(esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE) == ESP_OK){
      Serial.printf("Trying gateway on channel %u\n", channel);
      return;
    }
  }
}

void setup(){
  Serial.begin(115200);
  i2c_ready = Wire.begin(MPU_SDA, MPU_SCL, 100000);
  analogSetPinAttenuation(TEMP_AO, ADC_11db);
  pinMode(TACH_PIN, INPUT_PULLUP);
  if(ledcAttach(PWM_PIN, 25000, 8)){
    ledcWrite(PWM_PIN, duty_cycle);
  }
  else{
    Serial.println("PWM initialization failed");
  }
  attachInterrupt(digitalPinToInterrupt(TACH_PIN), countPulse, FALLING);
  last_sample = millis();

  WiFi.mode(WIFI_STA);
  // Keep the radio awake: the gateway's command arrives tens of ms after our packet,
  // and with power save on the radio is asleep by then and the command is lost.
  WiFi.setSleep(false);
  wifi_country_t country{};
  if(esp_wifi_get_country(&country) == ESP_OK && country.schan && country.nchan){
    first_channel = country.schan;
    last_channel = min(13, country.schan + country.nchan - 1);
  }
  channel = first_channel;
  send_results = xQueueCreate(1, sizeof(esp_now_send_status_t));
  if(!send_results || esp_now_init() != ESP_OK || esp_now_register_send_cb(onSend) != ESP_OK ||
     esp_now_register_recv_cb(onReceive) != ESP_OK){
    Serial.println("ESP-NOW initialization failed");
    return;
  }

  esp_now_peer_info_t peer{};
  memcpy(peer.peer_addr, GATEWAY_MAC, sizeof(GATEWAY_MAC));
  peer.ifidx = WIFI_IF_STA;
  radio_ready = esp_now_add_peer(&peer) == ESP_OK;
  Serial.printf("Sensor MAC: %s | ESP-NOW ready: %s\n",
    WiFi.macAddress().c_str(), radio_ready ? "yes" : "no");
  esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
}

void loop(){
  esp_now_send_status_t status;
  if(send_pending && xQueueReceive(send_results, &status, 0) == pdTRUE){
    send_pending = false;
    if(status == ESP_NOW_SEND_SUCCESS){
      ++send_acked;
      consecutive_failures = 0;
      retries_left = 0;
      last_ack = millis();
      if(!gateway_online){
        gateway_online = true;
        Serial.println("Gateway reachable");
      }
    }
    else{
      sendFailed();
    }
  }
  if(retry_due && radio_ready && !send_pending){
    retry_due = false;
    transmit();
  }
  if(gateway_online && millis() - last_ack >= GATEWAY_TIMEOUT_MS){
    gateway_online = false;
    Serial.println("Gateway unreachable: local PID control");
  }

  const unsigned long now = millis();
  const unsigned long elapsed = now - last_sample;
  if(elapsed < SAMPLE_INTERVAL_MS){
    delay(5);
    return;
  }
  last_sample = now;
  portENTER_CRITICAL(&tach_lock);
  const uint32_t pulses = pulse_count;
  pulse_count = 0;
  portEXIT_CRITICAL(&tach_lock);

  const int32_t measured_duty_pct = duty_cycle * 100 / PWM_MAX;
  const float temperature = readTemperature();
  // A fresh gateway command (0..100 %) overrides the PID. A release (-1) or no command
  // for GATEWAY_TIMEOUT_MS hands control back to the local PID.
  portENTER_CRITICAL(&command_lock);
  const int32_t commanded = command_duty;
  const unsigned long command_age = millis() - command_at;  // fresh millis(): command_at may be newer than `now`
  const bool command_fresh = command_received && command_age < GATEWAY_TIMEOUT_MS;
  portEXIT_CRITICAL(&command_lock);
  static int32_t logged_command = -2;
  if(command_received && commanded != logged_command){
    logged_command = commanded;
    if(commanded >= 0){
      Serial.printf("Gateway command: duty %ld%%\n", static_cast<long>(commanded));
    }
    else{
      Serial.println("Gateway command: local PID");
    }
  }
  const bool gateway_control = command_fresh && commanded >= 0;
  if(gateway_control){
    setDutyPercent(commanded);
    pid_active = false;  // the PID restarts bumplessly on the next fallback
  }
  else{
    setDutyPercent(pidStep(temperature, elapsed / 1000.0f));
  }

  const Packet reading{NODE_ID, ++next_seq, temperature, readVibration(),
    pulses * 60000.0f / (TACH_PULSES_PER_REV * elapsed),
    measured_duty_pct};
// Serial.printf("Temp %.2f C (AO %u mV) | Vibration %.1f mg | RPM %.0f | Duty %ld%% | Gateway %s\n",
  Serial.printf("Temp %.2f C (AO %u mV) | Vibration %.1f mg | RPM %.0f | Duty %ld%% | Gateway %s | Mode %s | seq %lu | acked %lu/%lu\n",
    reading.temperature, static_cast<unsigned>(analogReadMilliVolts(TEMP_AO)), reading.vibration, reading.rpm, static_cast<long>(reading.duty_cycle),
    gateway_online ? "online" : "offline", gateway_control ? "gateway" : "PID",
    static_cast<unsigned long>(reading.seq), static_cast<unsigned long>(send_acked),
    static_cast<unsigned long>(send_attempts));
  // A new reading replaces any packet still being retried.
  last_packet = reading;
  retries_left = SEND_RETRIES;
  if(radio_ready){
    if(send_pending){
      retry_due = true;  // send as soon as the previous send's result arrives
    }
    else{
      retry_due = false;
      transmit();
    }
  }
}
