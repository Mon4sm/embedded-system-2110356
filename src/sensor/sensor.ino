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
constexpr int PWM_PIN = 41;
constexpr int TACH_PIN = 40;
constexpr int PWM_MAX = 255;
constexpr float TACH_PULSES_PER_REV = 2.0f;   // standard PC/server fan tach
constexpr uint32_t TACH_MIN_PULSE_US = 1000;   // ignore PWM noise edges (<1 ms apart)
constexpr int VIBRATION_SAMPLES = 50;
constexpr unsigned long SAMPLE_INTERVAL_MS = 1000;

// KY-028: VCC -- 10k NTC (B=3950) -- AO -- fixed resistor -- GND, powered from 3.3V.
// AO rises as temperature rises. KY028_FIXED_OHMS was calibrated from one reading
// (AO ~630 mV at ~22 C); tweak it if the temperature is consistently off.
// The DO comparator pin is not used.
constexpr float KY028_VCC_MV = 3300.0f;
constexpr float KY028_FIXED_OHMS = 2700.0f;
constexpr float KY028_NTC_OHMS_25C = 10000.0f;
constexpr float KY028_NTC_BETA = 3950.0f;

struct Packet {
  uint32_t id;
  float temperature;
  float vibration;
  float rpm;
  int32_t duty_cycle;
};

portMUX_TYPE tach_lock = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t pulse_count = 0;
volatile uint32_t last_pulse_us = 0;
QueueHandle_t send_results = nullptr;
bool radio_ready = false;
bool send_pending = false;
bool i2c_ready = false;
uint8_t mpu_address = 0;
uint8_t channel = 1;
uint8_t first_channel = 1;
uint8_t last_channel = 11;
unsigned long last_sample = 0;
int duty_cycle = PWM_MAX / 2;

void IRAM_ATTR countPulse(){
  if(digitalRead(TACH_PIN)){
    return;  // spike already gone: PWM noise, not a real tach pulse
  }
  const uint32_t now = micros();
  portENTER_CRITICAL_ISR(&tach_lock);
  if(now - last_pulse_us >= TACH_MIN_PULSE_US){
    last_pulse_us = now;
    ++pulse_count;
  }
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

  // Vibration = standard deviation of |acceleration| over a burst of samples.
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
  return sqrtf(fmaxf(sum_squared / VIBRATION_SAMPLES - mean * mean, 0.0f));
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
  const float ntc_ohms = KY028_FIXED_OHMS * (KY028_VCC_MV - millivolts) / millivolts;
  const float kelvin = 1.0f / (1.0f / 298.15f + logf(ntc_ohms / KY028_NTC_OHMS_25C) / KY028_NTC_BETA);
  return kelvin - 273.15f;
}

void onSend(const esp_now_send_info_t *, esp_now_send_status_t status){
  xQueueOverwrite(send_results, &status);
}

void tryNextChannel(){
  for(uint8_t attempt = first_channel; attempt <= last_channel; ++attempt){
    channel = channel >= last_channel ? first_channel : channel + 1;
    if(esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE) == ESP_OK){
      Serial0.printf("Trying gateway on channel %u\n", channel);
      return;
    }
  }
}

void setup(){
  Serial0.begin(115200);
  Serial0.setTimeout(50);
  i2c_ready = Wire.begin(MPU_SDA, MPU_SCL, 100000);
  analogSetPinAttenuation(TEMP_AO, ADC_11db);
  pinMode(TACH_PIN, INPUT_PULLUP);
  if(ledcAttach(PWM_PIN, 25000, 8)){
    ledcWrite(PWM_PIN, duty_cycle);
  }
  else{
    Serial0.println("PWM initialization failed");
  }
  attachInterrupt(digitalPinToInterrupt(TACH_PIN), countPulse, FALLING);
  last_sample = millis();

  WiFi.mode(WIFI_STA);
  wifi_country_t country{};
  if(esp_wifi_get_country(&country) == ESP_OK && country.schan && country.nchan){
    first_channel = country.schan;
    last_channel = min(13, country.schan + country.nchan - 1);
  }
  channel = first_channel;
  send_results = xQueueCreate(1, sizeof(esp_now_send_status_t));
  if(!send_results || esp_now_init() != ESP_OK || esp_now_register_send_cb(onSend) != ESP_OK){
    Serial0.println("ESP-NOW initialization failed");
    return;
  }

  esp_now_peer_info_t peer{};
  memcpy(peer.peer_addr, GATEWAY_MAC, sizeof(GATEWAY_MAC));
  peer.ifidx = WIFI_IF_STA;
  radio_ready = esp_now_add_peer(&peer) == ESP_OK;
  Serial0.printf("Sensor MAC: %s | ESP-NOW ready: %s\n",
    WiFi.macAddress().c_str(), radio_ready ? "yes" : "no");
  esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
}

void loop(){
  if(Serial0.available()){
    String input = Serial0.readStringUntil('\n');
    input.trim();
    if(input.length()){
      const int percent = constrain(input.toInt(), 0, 100);
      duty_cycle = map(percent, 0, 100, 0, PWM_MAX);
      ledcWrite(PWM_PIN, duty_cycle);
    }
  }

  esp_now_send_status_t status;
  if(send_pending && xQueueReceive(send_results, &status, 0) == pdTRUE){
    send_pending = false;
    if(status != ESP_NOW_SEND_SUCCESS){
      tryNextChannel();
    }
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

  const Packet reading{NODE_ID, readTemperature(), readVibration(),
    pulses * 60000.0f / (TACH_PULSES_PER_REV * elapsed),
    duty_cycle * 100 / PWM_MAX};
  Serial0.printf("Temp %.2f C (AO %u mV) | Vibration %.3f g | RPM %.0f | Duty %ld%%\n",
    reading.temperature, static_cast<unsigned>(analogReadMilliVolts(TEMP_AO)), reading.vibration, reading.rpm, static_cast<long>(reading.duty_cycle));
  if(radio_ready && !send_pending){
    send_pending = esp_now_send(GATEWAY_MAC,
      reinterpret_cast<const uint8_t *>(&reading), sizeof(reading)) == ESP_OK;
    if(!send_pending){
      tryNextChannel();
    }
  }
}
