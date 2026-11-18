// Fan Model: Nidec G1238C12B8ZP-C1
#include <WiFi.h>
#include <esp_now.h>

#define NODE_ID 1

uint8_t GATEWAY_MAC[6] = {0x80, 0xB5, 0x4E, 0xC1, 0xBC, 0x50};

const int pwm_pin = 17;
const int tach_pin = 18;
const int pwm_freq = 25000;
const int pwm_res = 8;
const float PPR = 4.0;
const int duty_cycle_max = (1<<pwm_res)-1;
volatile unsigned long pulse_cnt = 0;
unsigned long last_time = 0;
unsigned long long rpm = 0;
int duty_cycle = duty_cycle_max/2;

typedef struct{
  uint32_t id;
  float temperature;
  float vibration;
  float rpm;
  int32_t duty_cycle;
} packet;

packet outgoing;

void IRAM_ATTR pulse_count(){
  pulse_cnt++;
}

void package_data(){
  outgoing.id = NODE_ID;
  outgoing.temperature = 76.76;  // Replace with real stuff later
  outgoing.vibration = 67.67;    // Replace with real stuff later
  outgoing.rpm = (float)rpm;
  outgoing.duty_cycle = (duty_cycle * 100) / duty_cycle_max;
}

void receive(const esp_now_recv_info_t *info, const uint8_t *data, int len){
  if(len != sizeof(packet)){
    Serial.println("Received packet with unexpected size");
    return;
  }
  packet incoming;
  memcpy(&incoming, data, sizeof(incoming));
  incoming.duty_cycle = constrain(incoming.duty_cycle, 0, 100);
  Serial.printf("Gateway command: Set PWM duty cycle = %d\n", incoming.duty_cycle);
  // implement set later
  // If connected use "incoming.duty_cycle" if not use default PID in the sensor node to maintain ideal temperature
}

void send(){
  package_data();
  esp_err_t result = esp_now_send(GATEWAY_MAC, (uint8_t *)&outgoing, sizeof(outgoing));
  if(result == ESP_OK){
    Serial.printf("Packet queued\n");
  }
  else{
    Serial.printf("ESP-NOW send error: %d\n", result);
  }
}

void setup(){
  Serial.begin(115200);
  delay(1500);
  pinMode(tach_pin, INPUT_PULLUP);
  Serial.println("Before WiFi");
  WiFi.mode(WIFI_STA);
  Serial.println("After WiFi");
  Serial.printf("Node MAC: %s\n", WiFi.macAddress().c_str());
  attachInterrupt(digitalPinToInterrupt(tach_pin), pulse_count, FALLING);
  if(!ledcAttach(pwm_pin, pwm_freq, pwm_res)){
    Serial.printf("Error: LEDC initialization failed!\n");
  }
  if(esp_now_init() != ESP_OK){
    Serial.printf("ESP-NOW init failed\n");
    //return;
  }
  esp_now_register_recv_cb(receive);
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, GATEWAY_MAC, 6);
  peer.channel = 0;
  peer.encrypt = false;
  if(esp_now_add_peer(&peer) != ESP_OK){
    Serial.printf("Failed to add gateway peer\n");
    //return;
  }
  ledcWrite(pwm_pin, duty_cycle);
}

void loop(){
  if(Serial.available() > 0){
    String input = Serial.readStringUntil('\n');
    input.trim();
    if(input.length() > 0){
      int val = constrain(input.toInt(), 0, 100);
      duty_cycle = map(val, 0, 100, 0, duty_cycle_max);
      Serial.printf("Setting speed to: %d%%\n", val);
      ledcWrite(pwm_pin, duty_cycle);
    }
  }
  unsigned long current_time = millis();
  if(current_time - last_time >= 1000){
    detachInterrupt(digitalPinToInterrupt(tach_pin));
    unsigned long pulses = pulse_cnt;
    pulse_cnt = 0;
    last_time = current_time;
    attachInterrupt(digitalPinToInterrupt(tach_pin), pulse_count, FALLING);
    rpm = (pulses*60UL)/PPR;
    int percentage = (duty_cycle*100)/duty_cycle_max;
    Serial.printf("PWM Duty: %d%% | Fan Speed: %llu RPM\n", percentage, rpm);
    send();
  }
}
