// Fan Model: Nidec G1238C12B8ZP-C1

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

void IRAM_ATTR pulse_count(){
  pulse_cnt++;
}

void setup(){
  Serial.begin(115200);
  pinMode(tach_pin, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(tach_pin), pulse_count, FALLING);
  if(!ledcAttach(pwm_pin, pwm_freq, pwm_res)){
    Serial.println("Error: LEDC initialization failed!");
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
  }
}
