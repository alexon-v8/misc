/*
 * ============================================================================
 *  2WD Goal-Scoring Robot Firmware (Arduino Uno / ATmega328P)
 *  Designed for: 2WD Differential-Drive Chassis with Front Ball-Pocket Cutout
 *  Motor Driver: L298N or L293D Dual H-Bridge (BO Gear Motors)
 * ============================================================================
 *
 *  MODES (select ONE below via ROBOT_MODE):
 *    1 = MODE_AUTONOMOUS_TIMED      : Zero sensors required. Countdown -> capture
 *                                     ball -> sprint -> momentum-brake shot.
 *    2 = MODE_AUTONOMOUS_ULTRASONIC : Front HC-SR04 scans, locks onto ball,
 *                                     dribbles forward, executes momentum shot.
 *    3 = MODE_BLUETOOTH_RC          : Smartphone RC via HC-05/HC-06 with
 *                                     one-tap Momentum Shot ('K') & failsafe.
 *
 *  WIRING (Arduino Uno):
 *    L298N / L293D:
 *      ENA -> D5 (PWM)   | IN1 -> D7  | IN2 -> D8   (Left BO Motor)
 *      ENB -> D6 (PWM)   | IN3 -> D4  | IN4 -> D12  (Right BO Motor)
 *      GND -> Uno GND    | +12V -> 7.4V-12V Battery Pack (2S/3S Li-ion)
 *
 *    Optional HC-SR04 (Mode 2):
 *      TRIG -> A0        | ECHO -> A1 | VCC -> 5V   | GND -> GND
 *
 *    Optional HC-05 / HC-06 Bluetooth (Mode 3):
 *      HC-05 TX -> D2    | HC-05 RX -> D3 (via 1k/2k resistor divider to 3.3V!)
 *      VCC -> 5V         | GND -> GND
 * ============================================================================
 */

#include <Arduino.h>
#include <SoftwareSerial.h>

// ============================================================================
// 1. MODE SELECTION (Change to 1, 2, or 3)
// ============================================================================
#define MODE_AUTONOMOUS_TIMED       1
#define MODE_AUTONOMOUS_ULTRASONIC  2
#define MODE_BLUETOOTH_RC           3

#ifndef ROBOT_MODE
#define ROBOT_MODE MODE_AUTONOMOUS_TIMED
#endif

// ============================================================================
// 2. PIN DEFINITIONS
// ============================================================================
// Left BO Motor (Timer0 PWM on D5 -> keeps Timer1 D9/D10 free for a Servo)
const uint8_t PIN_ENA       = 5;
const uint8_t PIN_IN1       = 7;
const uint8_t PIN_IN2       = 8;

// Right BO Motor (Timer0 PWM on D6 -> symmetric 980 Hz PWM with Left Motor)
const uint8_t PIN_ENB       = 6;
const uint8_t PIN_IN3       = 4;
const uint8_t PIN_IN4       = 12;

// Optional Sensors / Comms
const uint8_t PIN_TRIG      = A0;
const uint8_t PIN_ECHO      = A1;
const uint8_t PIN_BT_RX     = 2;   // Connect to HC-05 TX
const uint8_t PIN_BT_TX     = 3;   // Connect to HC-05 RX (through voltage divider)

// Status LED (built-in Uno LED)
const uint8_t PIN_LED       = LED_BUILTIN;

// ============================================================================
// 3. CALIBRATION & TUNING PARAMETERS (Tune on your floor!)
// ============================================================================
// Flip to 'true' if a wheel spins backward when commanded forward
const bool INVERT_LEFT_MOTOR   = false;
const bool INVERT_RIGHT_MOTOR  = false;

// BO motor RPM trim (0.50 to 1.00). Reduce the FASTER wheel to drive straight.
// Example: if robot drifts LEFT, right motor is faster -> lower RIGHT_MOTOR_TRIM.
const float LEFT_MOTOR_TRIM    = 1.00f;
const float RIGHT_MOTOR_TRIM   = 1.00f;

// PWM Speeds (0 - 255). BO motors typically stall below ~100 PWM on 7.4V.
const uint8_t SPEED_DRIBBLE    = 155;  // Gentle capture so ball stays in U-pocket
const uint8_t SPEED_CRUISE     = 190;  // Normal RC / approach speed
const uint8_t SPEED_TURN       = 160;  // In-place pivot speed
const uint8_t SPEED_SHOOT      = 255;  // Max burst before active-brake release

// Momentum-Shot Tuning (works with front U-cutout without a mechanical kicker)
const uint16_t SHOOT_SURGE_MS         = 420;  // Full-speed acceleration burst
const uint16_t SHOOT_REVERSE_PULSE_MS = 65;   // Brief reverse snap to launch ball
const uint16_t SHOOT_BRAKE_HOLD_MS    = 300;  // Active short-brake hold

// Mode 1 (Timed Autonomous) Durations — measure on your field and adjust!
const uint16_t AUTO_START_DELAY_MS    = 3000; // 3 s safety countdown before moving
const uint16_t TIMED_APPROACH_MS      = 900;  // Time to reach and cradle the ball
const uint16_t TIMED_DRIBBLE_MS       = 1100; // Time to carry ball toward goal
const uint16_t TIMED_RETREAT_MS       = 400;  // Back away after scoring

// Mode 2 (Ultrasonic Autonomous) Tuning
const uint16_t BALL_DETECT_CM         = 45;   // Max range to lock onto ball
const uint16_t BALL_CAPTURE_CM        = 10;   // Distance when ball enters U-pocket
const uint16_t SCAN_TIMEOUT_MS        = 5000; // Stop scanning if nothing found
const uint16_t US_POLL_INTERVAL_MS    = 60;   // Avoid ultrasonic echo overlap

// Mode 3 (Bluetooth RC) Tuning
const uint32_t BT_BAUD_RATE           = 9600;
const uint16_t BT_FAILSAFE_MS         = 600;  // Auto-stop if signal lost (0 = off)

// ============================================================================
// 4. LOW-LEVEL MOTOR DRIVER ABSTRACTION
// ============================================================================
static inline uint8_t clampPwm(int16_t val) {
  if (val < 0) return 0;
  if (val > 255) return 255;
  return static_cast<uint8_t>(val);
}

void setSingleMotor(uint8_t pinEn, uint8_t pinA, uint8_t pinB,
                    int16_t speed, bool invert, float trim) {
  if (invert) {
    speed = -speed;
  }

  if (speed == 0) {
    // Coast stop (high-impedance / freewheel)
    digitalWrite(pinA, LOW);
    digitalWrite(pinB, LOW);
    analogWrite(pinEn, 0);
    return;
  }

  bool forward = (speed > 0);
  uint16_t mag = static_cast<uint16_t>(forward ? speed : -speed);
  uint8_t pwm = clampPwm(static_cast<int16_t>(mag * trim + 0.5f));

  digitalWrite(pinA, forward ? HIGH : LOW);
  digitalWrite(pinB, forward ? LOW : HIGH);
  analogWrite(pinEn, pwm);
}

// Drive both wheels independently: -255 (full reverse) to +255 (full forward)
void driveMotors(int16_t leftSpeed, int16_t rightSpeed) {
  setSingleMotor(PIN_ENA, PIN_IN1, PIN_IN2, leftSpeed, INVERT_LEFT_MOTOR, LEFT_MOTOR_TRIM);
  setSingleMotor(PIN_ENB, PIN_IN3, PIN_IN4, rightSpeed, INVERT_RIGHT_MOTOR, RIGHT_MOTOR_TRIM);
}

// Freewheel coast stop
void motorsCoast() {
  driveMotors(0, 0);
}

// Active electronic brake (shorts motor terminals via H-bridge)
// Essential for stopping dead so ball inertia fires it into the goal!
void motorsBrake() {
  digitalWrite(PIN_IN1, HIGH);
  digitalWrite(PIN_IN2, HIGH);
  analogWrite(PIN_ENA, 255);

  digitalWrite(PIN_IN3, HIGH);
  digitalWrite(PIN_IN4, HIGH);
  analogWrite(PIN_ENB, 255);
}

// ============================================================================
// 5. NON-BLOCKING MOMENTUM-SHOT CONTROLLER (Shared across all modes)
// ============================================================================
enum ShotPhase : uint8_t {
  SHOT_IDLE = 0,
  SHOT_SURGE,
  SHOT_REVERSE_SNAP,
  SHOT_BRAKE_HOLD,
  SHOT_DONE
};

struct ShotController {
  ShotPhase phase = SHOT_IDLE;
  uint32_t phaseStartMs = 0;

  void start(uint32_t now) {
    phase = SHOT_SURGE;
    phaseStartMs = now;
    driveMotors(SPEED_SHOOT, SPEED_SHOOT);
  }

  bool isActive() const {
    return (phase != SHOT_IDLE && phase != SHOT_DONE);
  }

  bool isFinished() const {
    return (phase == SHOT_DONE);
  }

  void reset() {
    phase = SHOT_IDLE;
  }

  void update(uint32_t now) {
    uint32_t elapsed = now - phaseStartMs;

    switch (phase) {
      case SHOT_SURGE:
        if (elapsed >= SHOOT_SURGE_MS) {
          phase = SHOT_REVERSE_SNAP;
          phaseStartMs = now;
          driveMotors(-SPEED_SHOOT, -SPEED_SHOOT);
        }
        break;

      case SHOT_REVERSE_SNAP:
        if (elapsed >= SHOOT_REVERSE_PULSE_MS) {
          phase = SHOT_BRAKE_HOLD;
          phaseStartMs = now;
          motorsBrake();
        }
        break;

      case SHOT_BRAKE_HOLD:
        if (elapsed >= SHOOT_BRAKE_HOLD_MS) {
          motorsCoast();
          phase = SHOT_DONE;
        }
        break;

      case SHOT_IDLE:
      case SHOT_DONE:
      default:
        break;
    }
  }
};

ShotController shotCtrl;

// ============================================================================
// 6. MODE 1: AUTONOMOUS TIMED GOAL SCORER (Zero Sensors)
// ============================================================================
#if ROBOT_MODE == MODE_AUTONOMOUS_TIMED

enum TimedState : uint8_t {
  T_COUNTDOWN = 0,
  T_APPROACH_BALL,
  T_DRIBBLE_TO_GOAL,
  T_EXECUTE_SHOT,
  T_RETREAT,
  T_FINISHED
};

TimedState timedState = T_COUNTDOWN;
uint32_t stateStartMs = 0;

void modeSetup() {
  stateStartMs = millis();
  Serial.println(F("[MODE 1] Autonomous Timed Goal Scorer armed."));
}

void modeLoop(uint32_t now) {
  uint32_t elapsed = now - stateStartMs;

  switch (timedState) {
    case T_COUNTDOWN:
      // Blink onboard LED at 4 Hz during safety countdown
      digitalWrite(PIN_LED, ((now / 125) & 1) ? HIGH : LOW);
      if (elapsed >= AUTO_START_DELAY_MS) {
        digitalWrite(PIN_LED, HIGH);
        Serial.println(F("-> Approaching ball"));
        driveMotors(SPEED_DRIBBLE, SPEED_DRIBBLE);
        timedState = T_APPROACH_BALL;
        stateStartMs = now;
      }
      break;

    case T_APPROACH_BALL:
      if (elapsed >= TIMED_APPROACH_MS) {
        Serial.println(F("-> Dribbling toward goal"));
        driveMotors(SPEED_CRUISE, SPEED_CRUISE);
        timedState = T_DRIBBLE_TO_GOAL;
        stateStartMs = now;
      }
      break;

    case T_DRIBBLE_TO_GOAL:
      if (elapsed >= TIMED_DRIBBLE_MS) {
        Serial.println(F("-> Executing Momentum Shot!"));
        shotCtrl.start(now);
        timedState = T_EXECUTE_SHOT;
        stateStartMs = now;
      }
      break;

    case T_EXECUTE_SHOT:
      shotCtrl.update(now);
      if (shotCtrl.isFinished()) {
        Serial.println(F("-> Shot complete, retreating"));
        driveMotors(-SPEED_DRIBBLE, -SPEED_DRIBBLE);
        timedState = T_RETREAT;
        stateStartMs = now;
      }
      break;

    case T_RETREAT:
      if (elapsed >= TIMED_RETREAT_MS) {
        motorsCoast();
        digitalWrite(PIN_LED, LOW);
        Serial.println(F("-> GOAL SEQUENCE COMPLETE. Press Reset to run again."));
        timedState = T_FINISHED;
      }
      break;

    case T_FINISHED:
    default:
      break;
  }
}

// ============================================================================
// 7. MODE 2: AUTONOMOUS ULTRASONIC GOAL SCORER (HC-SR04)
// ============================================================================
#elif ROBOT_MODE == MODE_AUTONOMOUS_ULTRASONIC

enum UsState : uint8_t {
  U_COUNTDOWN = 0,
  U_SCAN_FOR_BALL,
  U_APPROACH_BALL,
  U_DRIBBLE_TO_GOAL,
  U_EXECUTE_SHOT,
  U_FINISHED
};

UsState usState = U_COUNTDOWN;
uint32_t stateStartMs = 0;
uint32_t lastPingMs = 0;
uint16_t distBuf[3] = {999, 999, 999};
uint8_t distIdx = 0;

uint16_t readUltrasonicSingleCm() {
  digitalWrite(PIN_TRIG, LOW);
  delayMicroseconds(2);
  digitalWrite(PIN_TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(PIN_TRIG, LOW);

  // Timeout 15,000 us (~250 cm max range) so loop stays responsive
  uint32_t duration = pulseIn(PIN_ECHO, HIGH, 15000UL);
  if (duration == 0) {
    return 999; // Out of range
  }
  return static_cast<uint16_t>(duration / 58UL);
}

// Median-of-3 filter rejects single ultrasonic glitches
uint16_t getFilteredDistanceCm() {
  uint16_t a = distBuf[0];
  uint16_t b = distBuf[1];
  uint16_t c = distBuf[2];
  if ((a >= b && a <= c) || (a <= b && a >= c)) return a;
  if ((b >= a && b <= c) || (b <= a && b >= c)) return b;
  return c;
}

void modeSetup() {
  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);
  digitalWrite(PIN_TRIG, LOW);
  stateStartMs = millis();
  Serial.println(F("[MODE 2] Autonomous Ultrasonic Goal Scorer armed."));
}

void modeLoop(uint32_t now) {
  // Poll ultrasonic periodically during sensing states
  if ((usState == U_SCAN_FOR_BALL || usState == U_APPROACH_BALL) &&
      (now - lastPingMs >= US_POLL_INTERVAL_MS)) {
    lastPingMs = now;
    distBuf[distIdx] = readUltrasonicSingleCm();
    distIdx = (distIdx + 1) % 3;
  }

  uint32_t elapsed = now - stateStartMs;
  uint16_t distCm = getFilteredDistanceCm();

  switch (usState) {
    case U_COUNTDOWN:
      digitalWrite(PIN_LED, ((now / 125) & 1) ? HIGH : LOW);
      if (elapsed >= AUTO_START_DELAY_MS) {
        digitalWrite(PIN_LED, HIGH);
        Serial.println(F("-> Scanning for ball"));
        // Slow pivot scan
        driveMotors(SPEED_TURN, -SPEED_TURN);
        usState = U_SCAN_FOR_BALL;
        stateStartMs = now;
      }
      break;

    case U_SCAN_FOR_BALL:
      if (distCm <= BALL_DETECT_CM) {
        Serial.print(F("-> Ball locked at cm: "));
        Serial.println(distCm);
        driveMotors(SPEED_DRIBBLE, SPEED_DRIBBLE);
        usState = U_APPROACH_BALL;
        stateStartMs = now;
      } else if (elapsed >= SCAN_TIMEOUT_MS) {
        Serial.println(F("-> Scan timeout, stopping safely."));
        motorsCoast();
        usState = U_FINISHED;
      }
      break;

    case U_APPROACH_BALL:
      if (distCm <= BALL_CAPTURE_CM) {
        Serial.println(F("-> Ball captured in U-pocket! Driving to goal."));
        driveMotors(SPEED_CRUISE, SPEED_CRUISE);
        usState = U_DRIBBLE_TO_GOAL;
        stateStartMs = now;
      } else if (distCm > BALL_DETECT_CM + 15) {
        // Lost track of ball -> re-scan
        Serial.println(F("-> Lost lock, re-scanning."));
        driveMotors(SPEED_TURN, -SPEED_TURN);
        usState = U_SCAN_FOR_BALL;
        stateStartMs = now;
      }
      break;

    case U_DRIBBLE_TO_GOAL:
      if (elapsed >= TIMED_DRIBBLE_MS) {
        Serial.println(F("-> Shooting!"));
        shotCtrl.start(now);
        usState = U_EXECUTE_SHOT;
        stateStartMs = now;
      }
      break;

    case U_EXECUTE_SHOT:
      shotCtrl.update(now);
      if (shotCtrl.isFinished()) {
        motorsCoast();
        digitalWrite(PIN_LED, LOW);
        Serial.println(F("-> Shot complete."));
        usState = U_FINISHED;
      }
      break;

    case U_FINISHED:
    default:
      break;
  }
}

// ============================================================================
// 8. MODE 3: BLUETOOTH REMOTE CONTROL (HC-05 / HC-06 RoboSoccer)
// ============================================================================
#elif ROBOT_MODE == MODE_BLUETOOTH_RC

SoftwareSerial btSerial(PIN_BT_RX, PIN_BT_TX);
uint8_t rcSpeed = SPEED_CRUISE;
uint32_t lastCmdMs = 0;
bool failsafeTripped = false;

void handleRcCommand(char cmd, uint32_t now) {
  // Any command cancels active shot only if it's an explicit stop ('S')
  if (cmd == 'S' || cmd == 's') {
    shotCtrl.reset();
    motorsBrake();
    return;
  }

  // While momentum shot macro is running, ignore directional jitter
  if (shotCtrl.isActive()) {
    return;
  }

  int16_t spd = static_cast<int16_t>(rcSpeed);
  int16_t halfSpd = spd / 2;

  switch (cmd) {
    case 'F': case 'f': driveMotors(spd, spd);          break; // Forward
    case 'B': case 'b': driveMotors(-spd, -spd);        break; // Backward
    case 'L': case 'l': driveMotors(-spd, spd);         break; // Pivot Left
    case 'R': case 'r': driveMotors(spd, -spd);         break; // Pivot Right
    case 'G': case 'g': driveMotors(halfSpd, spd);      break; // Forward-Left curve
    case 'I': case 'i': driveMotors(spd, halfSpd);      break; // Forward-Right curve
    case 'H': case 'h': driveMotors(-halfSpd, -spd);    break; // Back-Left curve
    case 'J': case 'j': driveMotors(-spd, -halfSpd);    break; // Back-Right curve
    case 'K': case 'k':
    case 'X': case 'x':
      // One-tap Momentum Shot!
      shotCtrl.start(now);
      break;

    // Speed gear selection (standard Arduino Bluetooth RC Car app convention)
    case '0': rcSpeed = 110; break;
    case '1': rcSpeed = 125; break;
    case '2': rcSpeed = 140; break;
    case '3': rcSpeed = 155; break;
    case '4': rcSpeed = 170; break;
    case '5': rcSpeed = 185; break;
    case '6': rcSpeed = 200; break;
    case '7': rcSpeed = 215; break;
    case '8': rcSpeed = 230; break;
    case '9': rcSpeed = 245; break;
    case 'q': case 'Q': rcSpeed = 255; break;

    default:
      break;
  }
}

void modeSetup() {
  btSerial.begin(BT_BAUD_RATE);
  lastCmdMs = millis();
  Serial.println(F("[MODE 3] Bluetooth RC RoboSoccer ready (9600 baud on D2/D3)."));
  Serial.println(F("Commands: F/B/L/R/G/I/H/J, S=Brake, K/X=Momentum Shot, 0-9/q=Speed"));
}

void modeLoop(uint32_t now) {
  if (shotCtrl.isActive()) {
    shotCtrl.update(now);
    if (shotCtrl.isFinished()) {
      shotCtrl.reset();
    }
  }

  // Accept commands from Bluetooth OR USB Serial Monitor (great for bench testing!)
  while (btSerial.available() > 0) {
    char cmd = static_cast<char>(btSerial.read());
    lastCmdMs = now;
    failsafeTripped = false;
    digitalWrite(PIN_LED, HIGH);
    handleRcCommand(cmd, now);
  }

  while (Serial.available() > 0) {
    char cmd = static_cast<char>(Serial.read());
    lastCmdMs = now;
    failsafeTripped = false;
    digitalWrite(PIN_LED, HIGH);
    handleRcCommand(cmd, now);
  }

  // Connection-loss failsafe (only when not executing a shot macro)
  if (BT_FAILSAFE_MS > 0 && !shotCtrl.isActive() && !failsafeTripped) {
    if ((now - lastCmdMs) >= BT_FAILSAFE_MS) {
      motorsCoast();
      digitalWrite(PIN_LED, LOW);
      failsafeTripped = true;
    }
  }
}

#else
#error "Invalid ROBOT_MODE! Set ROBOT_MODE to 1, 2, or 3."
#endif

// ============================================================================
// 9. ARDUINO ENTRY POINTS
// ============================================================================
void setup() {
  // Configure motor pins and force motors OFF immediately to prevent boot jerks
  pinMode(PIN_ENA, OUTPUT);
  pinMode(PIN_IN1, OUTPUT);
  pinMode(PIN_IN2, OUTPUT);
  pinMode(PIN_ENB, OUTPUT);
  pinMode(PIN_IN3, OUTPUT);
  pinMode(PIN_IN4, OUTPUT);
  pinMode(PIN_LED, OUTPUT);

  motorsCoast();
  digitalWrite(PIN_LED, LOW);

  Serial.begin(115200);
  modeSetup();
}

void loop() {
  uint32_t now = millis();
  modeLoop(now);
}
