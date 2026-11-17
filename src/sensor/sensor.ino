/*
  ESP32 PWM Fan Controller with Serial Speed Adjustment
  Fan Model: Nidec G1238C12B8ZP-C1
  - PWM Pin: 17 (Blue wire / CONT)
  - TACH Pin: 18 (Yellow wire / SIG)
*/

const int pwmPin = 17;
const int tachPin = 18;

// PWM Configuration (Datasheet specifies nominal 25kHz)[cite: 2]
const int pwmFrequency = 25000; // 25 kHz
const int pwmResolution = 8;    // 8-bit resolution (0 - 255)

// Tachometer Variables
volatile unsigned long pulseCount = 0;
unsigned long lastTime = 0;
unsigned int rpm = 0;

// The datasheet specifies 4 pulses per fan revolution[cite: 4]
const float pulsesPerRevolution = 4.0;

// Default speed (75% duty cycle)
int currentDutyCycle = 191; 

// Interrupt Service Routine for Tachometer Pulses
void IRAM_ATTR countPulse() {
  pulseCount++;
}

void setup() {
  Serial.begin(115200);
  while (!Serial); // Wait for Serial Monitor to open

  // Configure Tachometer Pin with internal pull-up (Open-collector output)[cite: 4]
  pinMode(tachPin, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(tachPin), countPulse, FALLING);

  // Configure PWM (ESP32 Arduino Core v3.x syntax)
  if (!ledcAttach(pwmPin, pwmFrequency, pwmResolution)) {
    Serial.println("Error: LEDC initialization failed!");
  }

  // Apply initial speed
  ledcWrite(pwmPin, currentDutyCycle);

  Serial.println("Fan Controller Initialized.");
  Serial.println("Type a PWM value (0 - 255) or percentage (0 - 100 followed by '%') and press Enter:");
}

void loop() {
  // Check for serial input to adjust speed
  if (Serial.available() > 0) {
    String input = Serial.readStringUntil('\n');
    input.trim();

    if (input.length() > 0) {
      int val = input.toInt();
      
      // If user typed a percentage (e.g., "50%")
      if (input.endsWith("%")) {
        val = constrain(val, 0, 100);
        currentDutyCycle = map(val, 0, 100, 0, 255);
        Serial.print("Setting speed to: ");
        Serial.print(val);
        Serial.println("%");
      } 
      // Otherwise treat as a raw 0-255 PWM value
      else {
        currentDutyCycle = constrain(val, 0, 255);
        Serial.print("Setting PWM value to: ");
        Serial.println(currentDutyCycle);
      }

      // Update the PWM output
      ledcWrite(pwmPin, currentDutyCycle);
    }
  }

  // Calculate and print RPM every 1 second
  unsigned long currentTime = millis();
  if (currentTime - lastTime >= 1000) {
    // Temporarily detach interrupt to safely read and reset pulseCount
    detachInterrupt(digitalPinToInterrupt(tachPin));
    
    unsigned long pulses = pulseCount;
    pulseCount = 0;
    lastTime = currentTime;
    
    attachInterrupt(digitalPinToInterrupt(tachPin), countPulse, FALLING);

    // Calculate RPM: (Pulses in 1 second / Pulses per Rev) * 60 seconds
    rpm = (pulses / pulsesPerRevolution) * 60.0;

    // Output telemetry to Serial Monitor
    int percentage = (currentDutyCycle * 100) / 255;
    Serial.print("PWM Duty: ");
    Serial.print(percentage);
    Serial.print("% (Raw: ");
    Serial.print(currentDutyCycle);
    Serial.print(") | Fan Speed: ");
    Serial.print(rpm);
    Serial.println(" RPM");
  }
}