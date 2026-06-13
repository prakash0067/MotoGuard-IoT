#include <Wire.h>
#include <MPU6050.h>
#include <LiquidCrystal_I2C.h>
#include <HardwareSerial.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// ================= CONFIG =================

// #define TESTING_MODE   // COMMENT for real-world

#ifdef TESTING_MODE
const float TILT_THRESHOLD_DEG = 30.0;
const float IMPACT_ACC_G = 1.5;
const float JERK_DELTA_G = 0.5;
#else
const float TILT_THRESHOLD_DEG = 60.0;
const float IMPACT_ACC_G = 2.8;
const float JERK_DELTA_G = 1.5;
#endif

// 🌟 MATCHED TO REACT NATIVE APP
const String BT_NAME = "RapidGuard_ESP32"; 
const unsigned long COUNTDOWN_MS = 10000;  // 10 seconds

#define BUZZER_PIN 32
#define EMERGENCY_BTN 4
#define BT_BTN 5

// ================= BLE SETUP =================
BLEServer *pServer = NULL;
BLECharacteristic *pTxCharacteristic;
bool deviceConnected = false;
bool btEnabled = false; // Moved up so callbacks can see it

// 🌟 MATCHED TO REACT NATIVE APP
#define SERVICE_UUID "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define CHARACTERISTIC_UUID_TX "beb5483e-36e1-4688-b7f5-ea07361b26a8"

class MyServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *pServer) {
    deviceConnected = true;
  };
  void onDisconnect(BLEServer *pServer) {
    deviceConnected = false;
    // 🌟 SAFEGUARD: Only restart advertising if the user toggle is still ON
    if (btEnabled) {
      pServer->getAdvertising()->start();
    }
  }
};

// ==========================================

MPU6050 mpu;
LiquidCrystal_I2C lcd(0x27, 16, 2);
HardwareSerial gpsSerial(1);

// States
enum SysState { IDLE, COUNTDOWN, ALERT };
SysState sysState = IDLE;

// Timing
unsigned long lastSample = 0;
unsigned long countdownStart = 0;
unsigned long lastLCD = 0;
unsigned long lastCountdownLCD = 0;

// Filters
float filteredAccel = 1.0;
float prevAccel = 1.0;
const float ALPHA = 0.25;
int confirmCount = 0;

// GPS
String nmea = "";
double lat = 0, lon = 0;
bool gpsFix = false;

// Non-blocking Button debounce
bool lastEmergencyState = HIGH;
bool lastBTState = HIGH;
unsigned long lastBTDebounce = 0;
unsigned long lastEmDebounce = 0;
const unsigned long DEBOUNCE_DELAY = 250;

// ==========================================

void setup() {
  Serial.begin(115200);

  lcd.init();
  lcd.backlight();

  Wire.begin(21, 22);
  mpu.initialize();

  gpsSerial.begin(9600, SERIAL_8N1, 16, 17);

  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(EMERGENCY_BTN, INPUT_PULLUP);
  pinMode(BT_BTN, INPUT_PULLUP);

  digitalWrite(BUZZER_PIN, LOW);

  // Initialize BLE Hardware
  BLEDevice::init(BT_NAME.c_str());
  pServer = BLEDevice::createServer();
  pServer->setCallbacks(new MyServerCallbacks());
  
  BLEService *pService = pServer->createService(SERVICE_UUID);
  pTxCharacteristic = pService->createCharacteristic(
    CHARACTERISTIC_UUID_TX,
    BLECharacteristic::PROPERTY_NOTIFY);
  pTxCharacteristic->addDescriptor(new BLE2902());
  
  pService->start();

  // 🌟 THE FIX: Configure the Advertising Packet for Android!
  BLEAdvertising *pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(SERVICE_UUID);
  pAdvertising->setScanResponse(true);
  pAdvertising->setMinPreferred(0x06);  // Helps stabilize Android connections
  pAdvertising->setMinPreferred(0x12);  // Helps stabilize Android connections
  // Note: We DO NOT start advertising here, because your physical BT button handles that.

  lcd.print("System Ready");
  delay(1500);
  lcd.clear();
}

// ==========================================

void loop() {
  unsigned long now = millis();

  // ===== BLUETOOTH BUTTON (Non-blocking) =====
  bool btReading = digitalRead(BT_BTN);
  if (btReading == LOW && lastBTState == HIGH && (now - lastBTDebounce > DEBOUNCE_DELAY)) {
    lastBTDebounce = now;
    btEnabled = !btEnabled;

    if (btEnabled) {
      pServer->getAdvertising()->start();
      lcd.clear();
      lcd.print("BLE ON");
      lcd.setCursor(0, 1);
      lcd.print("Pair Phone");
    } else {
      pServer->getAdvertising()->stop();
      if (deviceConnected) pServer->disconnect(0);
      lcd.clear();
      lcd.print("BLE OFF");
    }
    delay(1000);  // Short UI pause
    lcd.clear();
  }
  lastBTState = btReading;

  // ===== EMERGENCY BUTTON (Non-blocking) =====
  bool emReading = digitalRead(EMERGENCY_BTN);
  if (emReading == LOW && lastEmergencyState == HIGH && (now - lastEmDebounce > DEBOUNCE_DELAY)) {
    lastEmDebounce = now;
    if (sysState == IDLE) {
      startCountdown();  // Trigger manual panic
    } else if (sysState == COUNTDOWN) {
      cancelAlert();  // Cancel false alarm
    } else if (sysState == ALERT) {
      resetSystem();  // Restart system after crash handled
    }
  }
  lastEmergencyState = emReading;

  // ===== GPS =====
  while (gpsSerial.available()) {
    char c = gpsSerial.read();
    if (c == '\n') {
      parseGPS(nmea);
      nmea = "";
    } else {
      nmea += c;
    }
  }

  // ===== MPU =====
  if (now - lastSample > 60) {
    lastSample = now;

    int16_t ax, ay, az;
    mpu.getAcceleration(&ax, &ay, &az);

    float axf = ax / 16384.0;
    float ayf = ay / 16384.0;
    float azf = az / 16384.0;

    float total = sqrt(axf * axf + ayf * ayf + azf * azf);

    filteredAccel = ALPHA * total + (1 - ALPHA) * filteredAccel;
    float delta = abs(filteredAccel - prevAccel);
    prevAccel = filteredAccel;

    float tilt = atan2(axf, azf) * 180 / PI;

    if (sysState == IDLE) updateLCD(tilt, filteredAccel);

    bool crash = ((filteredAccel > IMPACT_ACC_G) || (delta > JERK_DELTA_G) || (abs(tilt) > TILT_THRESHOLD_DEG && filteredAccel > 1.2));

    if (crash && sysState == IDLE) {
      confirmCount++;
      if (confirmCount >= 3)
        startCountdown();
    } else if (confirmCount > 0) {
      confirmCount--;
    }
  }

  // ===== COUNTDOWN =====
  if (sysState == COUNTDOWN) {
    // Grab a fresh timestamp to prevent math underflows
    unsigned long currentMillis = millis();

    // Update the LCD every 1 second
    if (currentMillis - lastCountdownLCD >= 1000) {
      lastCountdownLCD = currentMillis;

      // Calculate remaining seconds safely
      unsigned long elapsed = currentMillis - countdownStart;
      int sec = (elapsed >= COUNTDOWN_MS) ? 0 : (COUNTDOWN_MS - elapsed) / 1000;

      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("Cancel: ");
      lcd.print(sec);
      lcd.print("s ");
      lcd.setCursor(0, 1);
      lcd.print("Beeping...");
    }

    // Trigger accident if 10 seconds have passed
    if (currentMillis - countdownStart >= COUNTDOWN_MS) {
      confirmAccident();
    }
  }

  updateBuzzer();
}

// ==========================================

void startCountdown() {
  sysState = COUNTDOWN;
  countdownStart = millis();

  // Set the LCD update timer to now, so it waits exactly 1 second
  // before overwriting the "Impact Detected" message below.
  lastCountdownLCD = millis();
  confirmCount = 0;

  lcd.clear();
  lcd.print("Impact Detected!");
}

void cancelAlert() {
  sysState = IDLE;
  confirmCount = 0;
  digitalWrite(BUZZER_PIN, LOW);

  lcd.clear();
  lcd.print("Alert Canceled");
  delay(1000);
  lcd.clear();
}

void resetSystem() {
  sysState = IDLE;
  confirmCount = 0;
  digitalWrite(BUZZER_PIN, LOW);

  lcd.clear();
  lcd.print("System Reset");
  lcd.setCursor(0, 1);
  lcd.print("Resuming...");
  delay(1500);
  lcd.clear();
}

void confirmAccident() {
  sysState = ALERT;

  lcd.clear();
  lcd.print("Accident!");
  lcd.setCursor(0, 1);
  lcd.print("Sending...");

  // 🌟 MATCHED TO REACT NATIVE APP
  // The app explicitly listens for this exact string to trigger the SOS!
  String msg = "CRASH_DETECTED";

  if (btEnabled && deviceConnected) {
    pTxCharacteristic->setValue(msg.c_str());
    pTxCharacteristic->notify();
    Serial.println("Sent to App: CRASH_DETECTED");
  } else {
    // Fallback: If phone isn't connected, print GPS link to serial monitor
    Serial.println("Phone not connected. Local GPS:");
    Serial.println("https://maps.google.com/?q=" + String(lat, 6) + "," + String(lon, 6));
  }

  // Leave a static message on the screen so the user knows to reset it
  delay(1000);
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Alert Sent!");
  lcd.setCursor(0, 1);
  lcd.print("Btn to Reset ->");
}

// ==========================================

void updateBuzzer() {
  unsigned long now = millis();

  // ONLY beep during the countdown. Remain silent in IDLE and ALERT states.
  if (sysState == COUNTDOWN) {
    digitalWrite(BUZZER_PIN, (now % 1000 < 300));
  } else {
    digitalWrite(BUZZER_PIN, LOW);
  }
}

// ==========================================

void updateLCD(float tilt, float acc) {
  if (millis() - lastLCD < 1000) return;
  lastLCD = millis();

  lcd.clear();

  lcd.setCursor(0, 0);
  lcd.print("T:");
  lcd.print((int)tilt);
  lcd.print(" A:");
  lcd.print(acc, 1);

  lcd.setCursor(0, 1);
  lcd.print(gpsFix ? "GPS:Y " : "GPS:N ");

  if (btEnabled)
    lcd.print(deviceConnected ? "BLE:CON" : "BLE:ON ");
  else
    lcd.print("BLE:OFF");
}

// ==========================================

void parseGPS(String line) {
  if (line.startsWith("$GPRMC")) {
    String parts[12];
    int index = 0;
    int start = 0;

    for (int i = 0; i <= line.length(); i++) {
      if (i == line.length() || line[i] == ',') {
        parts[index++] = line.substring(start, i);
        start = i + 1;
      }
    }

    if (parts[2] == "A") {
      lat = convert(parts[3]);
      lon = convert(parts[5]);
      gpsFix = true;
    }
  }
}

double convert(String val) {
  if (val.length() < 3) return 0;
  double v = val.toFloat();
  int deg = int(v / 100);
  double min = v - deg * 100;
  return deg + (min / 60.0);
}