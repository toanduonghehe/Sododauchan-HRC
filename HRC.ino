#include <Arduino.h>

// Nano ATmega328P. Mat 1..8 noi A0..A7.
constexpr uint8_t SENSOR_PINS[] = {A0, A1, A2, A3, A4, A5, A6, A7};
constexpr uint8_t SENSOR_COUNT = sizeof(SENSOR_PINS);
constexpr bool SENSOR_1_ON_LEFT = true;  // Nhin theo huong xe tien

// TB6612FNG. STBY noi 5V.
constexpr uint8_t PWMA = 5, AIN1 = 2, AIN2 = 11;   // Dong co phai
constexpr uint8_t PWMB = 10, BIN1 = 4, BIN2 = 3;  // Dong co trai
constexpr bool RIGHT_INVERTED = true;
constexpr bool LEFT_INVERTED = false;

constexpr int BASE_PWM = 100;
constexpr int MAX_PWM = 180;
constexpr float KP = 30.0f;
constexpr float KI = 6.0f;
constexpr float KD = 0.8f;
constexpr float MAX_I_PWM = 15.0f;
constexpr uint32_t PID_PERIOD_US = 10000;  // 10 ms

// Tren cum cam bien nay, mat doc ADC thap tren den va cao tren trang.
constexpr int BLACK_ON_ADC = 160;   // Nhan vach den khi ADC < 160
constexpr int BLACK_OFF_ADC = 180;  // Tro ve nen trang khi ADC >= 180
constexpr bool SENSOR_TEST_MODE = false;  // false: chay xe; true: in cam bien va dung dong co
static_assert(BLACK_ON_ADC >= 0 && BLACK_ON_ADC < BLACK_OFF_ADC && BLACK_OFF_ADC <= 1023, "Invalid line thresholds");

// Bo qua nhanh ngang dau tien sau moi lan RESET.
constexpr uint8_t CENTER_MASK = 0x18;  // Mat 4 va 5
constexpr uint8_t CONFIRM_SAMPLES = 3;
constexpr uint32_t JUNCTION_TIMEOUT_US = 250000UL;
constexpr uint32_t CORNER_TIMEOUT_US = 250000UL;
constexpr uint32_t LINE_GAP_US = 60000UL;      // Giu lenh cu khi tin hieu dut ngan
constexpr uint32_t SIDE_MEMORY_US = 120000UL;  // Nho phia lech qua vai mau o giua

enum class Motion { Waiting, Tracking, Gap, Searching };
Motion motion = Motion::Waiting;
bool firstJunctionPassed = false;
bool crossing = false;
uint8_t approachSamples = 0;
uint32_t lastNarrow = 0;
uint8_t exitSamples = 0;
uint8_t sideOnlySamples = 0;
uint8_t wideSamples = 0;
int cornerSide = 0;  // -1 trai, +1 phai
uint32_t crossingStart = 0;
uint32_t lastSeen = 0;
uint32_t lastSideSeen = 0;
uint32_t lastUpdate = 0;
float previousError = 0.0f;
float filteredDerivative = 0.0f;
float integralPwm = 0.0f;

void setMotorDirection(uint8_t in1, uint8_t in2, bool inverted) {
  digitalWrite(in1, inverted ? LOW : HIGH);
  digitalWrite(in2, inverted ? HIGH : LOW);
}

void stopMotors() {
  analogWrite(PWMA, 0);
  analogWrite(PWMB, 0);
}

uint8_t readLine(int adc[], float &error) {
  static uint8_t previousMask = 0;
  uint8_t mask = 0;
  uint8_t lineCount = 0;
  float positionSum = 0.0f;

  for (uint8_t i = 0; i < SENSOR_COUNT; ++i) {
    adc[i] = analogRead(SENSOR_PINS[i]);
    const uint8_t bitMask = uint8_t(1U << i);
    const int threshold = (previousMask & bitMask) ? BLACK_OFF_ADC : BLACK_ON_ADC;
    const bool onLine = adc[i] < threshold;
    if (onLine) {  // Vach den = 1, nen trang = 0
      mask |= bitMask;
      ++lineCount;
      positionSum += float(i) - 3.5f;  // S1..S8: -3.5, -2.5, ... +2.5, +3.5
    }
  }
  previousMask = mask;
  error = 0.0f;
  if (lineCount > 0) {
    error = (SENSOR_1_ON_LEFT ? positionSum : -positionSum) / lineCount;
  }
  return mask;
}

void printSensorValues() {
  int adc[SENSOR_COUNT];
  float error;
  const uint8_t mask = readLine(adc, error);
  for (uint8_t i = 0; i < SENSOR_COUNT; ++i) {
    Serial.print(adc[i]);
    Serial.print('\t');
  }
  Serial.print(F("S1..S8="));
  for (uint8_t i = 0; i < SENSOR_COUNT; ++i) Serial.print((mask >> i) & 1);
  Serial.print(F("  error="));
  if (mask) Serial.println(error, 2);
  else Serial.println(F("lost"));
}

void resetPid(float error) {
  previousError = error;
  filteredDerivative = 0.0f;
  integralPwm = 0.0f;
}

// Chi xac nhan nga ba khi ra khoi nhanh ngang va gap lai vach hep o giua.
// Neu do la cua vuong (khong co vach di thang), van giu quyen xu ly nga ba sau.
bool handleFirstJunction(uint8_t mask, float error, uint32_t now) {
  if (firstJunctionPassed) {
    return false;
  }
  const bool leftHalf = (mask & 0x0F) == 0x0F;
  const bool rightHalf = (mask & 0xF0) == 0xF0;
  const bool wide = leftHalf || rightHalf;
  // Vach chinh cham mat 4/5 va chi nam trong vung bon mat trong cung.
  const bool narrow = (mask & CENTER_MASK) && !(mask & 0xC3) && mask != 0x3C;
  if (!crossing) {
    const bool approachReady = approachSamples >= CONFIRM_SAMPLES && now - lastNarrow <= 80000UL;
    if (!(wide && approachReady)) {
      if (narrow) {
        if (now - lastNarrow > 80000UL) approachSamples = 0;
        if (approachSamples < CONFIRM_SAMPLES) ++approachSamples;
        lastNarrow = now;
      } else if (!(mask & CENTER_MASK) || now - lastNarrow > 80000UL) {
        approachSamples = 0;
      }
      return false;
    }
    crossing = true;
    crossingStart = now;
    exitSamples = 0;
    wideSamples = 0;
    sideOnlySamples = 0;
  }

  if (wide && wideSamples < 2) ++wideSamples;
  if (leftHalf != rightHalf) {
    cornerSide = (leftHalf == SENSOR_1_ON_LEFT) ? -1 : 1;
    lastSideSeen = now;
  }
  exitSamples = narrow ? exitSamples + 1 : 0;
  sideOnlySamples = (mask && !(mask & CENTER_MASK)) ? sideOnlySamples + 1 : 0;
  if (exitSamples >= CONFIRM_SAMPLES || sideOnlySamples >= 2 ||
      now - crossingStart >= JUNCTION_TIMEOUT_US) {
    firstJunctionPassed = (wideSamples >= 2 && exitSamples >= CONFIRM_SAMPLES);
    if (firstJunctionPassed) cornerSide = 0;  // Khong tim lai nhanh ngang da bo qua
    crossing = false;
    approachSamples = 0;
    resetPid(error);
    return false;
  }

  // Giu nguyen huong toi, khong lay tam cua ca vach chinh va nhanh ngang.
  analogWrite(PWMA, BASE_PWM);
  analogWrite(PWMB, BASE_PWM);
  return true;
}

void restoreForwardDirection() {
  setMotorDirection(AIN1, AIN2, RIGHT_INVERTED);
  setMotorDirection(BIN1, BIN2, LEFT_INVERTED);
}

void handleMissingLine(uint32_t now) {
  const uint32_t lostFor = now - lastSeen;
  if (motion == Motion::Tracking) motion = Motion::Gap;
  exitSamples = 0;
  if (lostFor <= LINE_GAP_US) return;  // PWM va huong hien tai van co hieu luc

  crossing = false;
  approachSamples = 0;
  if (cornerSide != 0 && lostFor < LINE_GAP_US + CORNER_TIMEOUT_US) {
    if (motion != Motion::Searching) {
      stopMotors();
      setMotorDirection(AIN1, AIN2, RIGHT_INVERTED ^ (cornerSide > 0));
      setMotorDirection(BIN1, BIN2, LEFT_INVERTED ^ (cornerSide < 0));
      analogWrite(PWMA, BASE_PWM);
      analogWrite(PWMB, BASE_PWM);
      motion = Motion::Searching;
    }
    return;
  }

  stopMotors();
  restoreForwardDirection();
  motion = Motion::Waiting;
}

void setup() {
  pinMode(PWMA, OUTPUT);
  pinMode(PWMB, OUTPUT);
  stopMotors();
  pinMode(AIN1, OUTPUT);
  pinMode(AIN2, OUTPUT);
  pinMode(BIN1, OUTPUT);
  pinMode(BIN2, OUTPUT);
  restoreForwardDirection();
  Serial.begin(115200);
  if (SENSOR_TEST_MODE) {
    Serial.println(F("ADC mat 1 den 8. Vach den=1, nen trang=0. Dong co dung."));
  } else {
    Serial.println(F("Cho 3 giay. Xe chay khi vach den o giua."));
    delay(3000);
  }
  lastUpdate = micros();
}

void loop() {
  if (SENSOR_TEST_MODE) {
    printSensorValues();
    delay(100);
    return;
  }

  const uint32_t now = micros();
  const uint32_t elapsed = now - lastUpdate;
  if (elapsed < PID_PERIOD_US) {
    return;
  }
  lastUpdate = now;
  const float dt = elapsed * 0.000001f;

  int adc[SENSOR_COUNT];
  float error;
  const uint8_t mask = readLine(adc, error);
  if (motion == Motion::Waiting) {
    if (!(mask & CENTER_MASK)) return;
    cornerSide = 0;
  }

  if (!mask) {
    handleMissingLine(now);
    return;
  }

  if (motion == Motion::Searching) {
    stopMotors();
    restoreForwardDirection();
  }
  if (motion != Motion::Tracking) resetPid(error);
  motion = Motion::Tracking;
  lastSeen = now;
  if (now - lastSideSeen > SIDE_MEMORY_US) cornerSide = 0;
  if (handleFirstJunction(mask, error, now)) return;
  if (error < -1.0f || error > 1.0f) {
    cornerSide = error < 0.0f ? -1 : 1;
    lastSideSeen = now;
  }

  const float derivative = (error - previousError) / dt;
  filteredDerivative += 0.25f * (derivative - filteredDerivative);
  previousError = error;

  integralPwm = constrain(integralPwm + KI * error * dt, -MAX_I_PWM, MAX_I_PWM);
  const float correction = KP * error + integralPwm + KD * filteredDerivative;

  // Vach lech phai: tang PWM trai, giam PWM phai.
  const int leftPwm = int(constrain(BASE_PWM + correction, 0.0f, float(MAX_PWM)));
  const int rightPwm = int(constrain(BASE_PWM - correction, 0.0f, float(MAX_PWM)));
  analogWrite(PWMB, leftPwm);
  analogWrite(PWMA, rightPwm);
}
