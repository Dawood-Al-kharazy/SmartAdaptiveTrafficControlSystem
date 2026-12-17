#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <esp_now.h>

// ====================================================================
// 1. إعدادات الشبكة و MQTT
// ====================================================================
#define WIFI_SSID "*****"
#define WIFI_PASSWORD "12121212"

// عنوان سيرفر MQTT (اللابتوب الحالي)
const char* mqtt_server = "192.168.43.99"; 
const int   mqtt_port   = 1883;

const char* TOPIC_DATA    = "sanad/traffic/data";
const char* TOPIC_COMMAND = "sanad/traffic/command";

WiFiClient espClient;
PubSubClient client(espClient);

// ====================================================================
// 2. تعريف منافذ إشارات المرور
// ====================================================================
// [المسار: 0=شمال, 1=شرق, 2=جنوب, 3=غرب][اللون: 0=أحمر, 1=أصفر, 2=أخضر]
const uint8_t L[4][3] = {
  {15, 2,  4 }, // North (Red=15, Yellow=2,  Green=4 )
  {5,  18, 19}, // East  (Red=5,  Yellow=18, Green=19)
  {21, 22, 23}, // South (Red=21, Yellow=22, Green=23)
  {25, 26, 27}  // West  (Red=25, Yellow=26, Green=27)
};

// ====================================================================
// 3. تعريف منافذ حساسات الكثافة IR
// ====================================================================
// [المسار][0=حساس خط التوقف Stop-Line, 1=حساس نهاية المسار Queue-Tail]
const uint8_t IR_PINS[4][2] = {
  {13, 12}, // North: Stop=13, Tail=12
  {14, 16}, // East:  Stop=14, Tail=16
  {34, 35}, // South: Stop=34, Tail=35 (Input Only)
  {32, 33}  // West:  Stop=32, Tail=33
};

// ====================================================================
// 4. تعريف منفذ حساس المغناطيس للطوارئ
// ====================================================================
const uint8_t REED_PIN = 17; // TX2

// ====================================================================
// 5. متغيرات النظام وحساب الكثافة
// ====================================================================
enum DensityLevel { EMPTY = 0, LOW_DENSITY = 1, MEDIUM_DENSITY = 2, HIGH_DENSITY = 3 };

DensityLevel laneDensity[4] = {EMPTY, EMPTY, EMPTY, EMPTY};
long allocatedGreenTime[4]  = {3000, 3000, 3000, 3000};

unsigned long stopDetectTime[4] = {0, 0, 0, 0};
unsigned long tailDetectTime[4] = {0, 0, 0, 0};

int currentState = 0;
int interruptedState = 0;
unsigned long prevMillis = 0;
long currentGreenDuration = 5000;
const long Y_TIME = 2000;

const unsigned long GAP_OUT_CONFIRM_MS = 2000;
unsigned long gapOutStartTime = 0;
bool gapOutTiming = false;

int emLane = 0;
bool isEmMode = false;
bool isRemoteEmergency = false;

// ====================================================================
// 6. الدوال المساعدة للإشارات والطوارئ
// ====================================================================
void applyLights(int state) {
  int activeLane = state / 2;
  bool isYellow = state % 2 != 0;

  for (int i = 0; i < 4; i++) {
    if (i == activeLane) {
      digitalWrite(L[i][0], LOW);
      digitalWrite(L[i][1], isYellow);
      digitalWrite(L[i][2], !isYellow);
    } else {
      digitalWrite(L[i][0], HIGH);
      digitalWrite(L[i][1], LOW);
      digitalWrite(L[i][2], LOW);
    }
  }
}

void transitionTo(int next) {
  currentState = next;
  prevMillis = millis();
  // تعديل وقت الفجوة
  gapOutTiming = false;
  gapOutStartTime = 0;

  applyLights(currentState);
}

void startEmGreen() {
  int target = (emLane - 1) * 2;
  currentState = target;
  prevMillis = millis();

  gapOutTiming = false;
  gapOutStartTime = 0;

  applyLights(currentState);
}

void triggerEmergency(int lane) {
  if (isEmMode && emLane == lane) return;
  emLane = lane;
  isEmMode = true;
  interruptedState = currentState;
  Serial.print("Emergency Triggered for Lane: ");
  Serial.println(lane);

  int targetState = (lane - 1) * 2;
  if (currentState == targetState) {
    prevMillis = millis();
  } else {
    if (currentState % 2 == 0) transitionTo(currentState + 1);
    else startEmGreen();
  }
}

// ====================================================================
// 7. دالة استقبال أوامر MQTT
// ====================================================================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg = "";
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];
  msg.trim();
  Serial.print("Received MQTT Command: ");
  Serial.println(msg);

  if (String(topic) == TOPIC_COMMAND) {
    isRemoteEmergency = false;
    // دعم أسماء المسارات
    if (msg.equalsIgnoreCase("North") || msg == "1") triggerEmergency(1);
    else if (msg.equalsIgnoreCase("East") || msg == "2") triggerEmergency(2);
    else if (msg.equalsIgnoreCase("South") || msg == "3") triggerEmergency(3);
    else if (msg.equalsIgnoreCase("West") || msg == "4") triggerEmergency(4);
    // دعم أوامر الـ JSON من الـ API وتطبيق الموبايل
    else if (msg.startsWith("{")) {
      JsonDocument cmdDoc;
      if (!deserializeJson(cmdDoc, msg)) {
        int l = cmdDoc["lane"] | cmdDoc["emergencyLane"] | 0;
        if (l >= 1 && l <= 4) triggerEmergency(l);
      }
    }
  }
}

// ====================================================================
// 8. استقبال إشارات الريموت (ESP-NOW)
// ====================================================================
typedef struct struct_message {
  bool emergency;
  int lane;
} struct_message;

#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void OnDataRecv(const esp_now_recv_info_t *recv_info, const uint8_t *incomingData, int len) {
#else
void OnDataRecv(const uint8_t * mac, const uint8_t *incomingData, int len) {
#endif
  struct_message* payload = (struct_message*) incomingData;
  if (payload->emergency && !isEmMode) {
    isRemoteEmergency = true;
    Serial.println("Remote Emergency ON");
    triggerEmergency(payload->lane);
  } else if (!payload->emergency && isEmMode && isRemoteEmergency) {
    isRemoteEmergency = false;
    Serial.println("Remote Emergency OFF");
    int targetYellow = ((emLane - 1) * 2) + 1;
    transitionTo(targetYellow);
  }
}

// ====================================================================
// 9. خوارزمية قياس الكثافة
// ====================================================================
void updateDensities() {
  unsigned long now = millis();

  for (int i = 0; i < 4; i++) {
    bool stopActive = (digitalRead(IR_PINS[i][0]) == LOW);
    bool tailActive = (digitalRead(IR_PINS[i][1]) == LOW);

    if (stopActive) {
      if (stopDetectTime[i] == 0) stopDetectTime[i] = now;
    } else {
      stopDetectTime[i] = 0;
    }

    if (tailActive) {
      if (tailDetectTime[i] == 0) tailDetectTime[i] = now;
    } else {
      tailDetectTime[i] = 0;
    }

    if (tailActive && (now - tailDetectTime[i] >= 2000)) {
      laneDensity[i] = HIGH_DENSITY;
      allocatedGreenTime[i] = 15000;
    } else if (stopActive && (now - stopDetectTime[i] >= 3000)) {
      laneDensity[i] = MEDIUM_DENSITY;
      allocatedGreenTime[i] = 10000;
    } else if (stopActive) {
      laneDensity[i] = LOW_DENSITY;
      allocatedGreenTime[i] = 6000;
    } else {
      laneDensity[i] = EMPTY;
      allocatedGreenTime[i] = 3000;
    }
  }
}

// ====================================================================
// 10. فحص حساس المغناطيس
// ====================================================================
void checkReedSwitch() {
  if (isEmMode) return;
  if (digitalRead(REED_PIN) == LOW) {
    Serial.println("Magnetic Sensor Triggered!");
    isRemoteEmergency = false;
    triggerEmergency(3); // يفتح الجنوب
    delay(500);
  }
}

// ====================================================================
// 11. الإعداد الأولي (Setup)
// ====================================================================
void setup() {
  Serial.begin(115200);
  Serial.println("\n--- Starting Traffic Light System ---");

  for (int i = 0; i < 4; i++) {
    for (int c = 0; c < 3; c++) pinMode(L[i][c], OUTPUT);
    pinMode(IR_PINS[i][0], INPUT_PULLUP);
    pinMode(IR_PINS[i][1], INPUT_PULLUP);
  }

  pinMode(REED_PIN, INPUT_PULLUP);

  // الاتصال بالواي فاي
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println(" Connected!");
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());

  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(OnDataRecv);
    Serial.println("ESP-NOW Initialized.");
  }

  client.setServer(mqtt_server, mqtt_port);
  client.setCallback(mqttCallback);

  applyLights(0);
}

// ====================================================================
// 12. الحلقة الرئيسية (Loop)
// ====================================================================
void loop() {
  updateDensities();
  checkReedSwitch();

  unsigned long now = millis();

  // --- وضع الطوارئ ---
  if (isEmMode) {
    int targetGreen = (emLane - 1) * 2;
    int targetYellow = targetGreen + 1;

    if (currentState == targetGreen) {
      if (!isRemoteEmergency && (now - prevMillis >= 10000)) {
        transitionTo(targetYellow);
      }
    } else if (currentState == targetYellow && now - prevMillis >= Y_TIME) {
      isEmMode = false;
      transitionTo(interruptedState);
    } else if (currentState != targetGreen && currentState != targetYellow) {
      if (now - prevMillis >= Y_TIME) startEmGreen();
    }
  }

  // --- الدورة الطبيعية للإشارات مع ميزة Gap-Out ---
  if (!isEmMode || (isEmMode && currentState % 2 != 0)) {
    long waitTime = (currentState % 2 != 0) ? Y_TIME : currentGreenDuration;
    int currentActiveLane = currentState / 2;

// تعديل القاب اوت
if (currentState % 2 == 0 && now - prevMillis >= 4000) {

  if (laneDensity[currentActiveLane] == EMPTY) {

    if (!gapOutTiming) {
      gapOutStartTime = now;
      gapOutTiming = true;
    }

    if (now - gapOutStartTime >= GAP_OUT_CONFIRM_MS) {
      waitTime = 0;
    }

  } else {
    gapOutTiming = false;
    gapOutStartTime = 0;
  }
}

    if (now - prevMillis >= waitTime) {
      int next = (currentState + 1) % 8;
      if (currentState % 2 != 0) {
        int nextLaneIndex = next / 2;
        currentGreenDuration = allocatedGreenTime[nextLaneIndex];
      }
      transitionTo(next);
    }
  }

  // =========================================================
  // 13. إرسال البيانات للـ MQTT واستقبال الأوامر
  // =========================================================
  static unsigned long lastSync = 0;
  if (now - lastSync >= 1000) {
    if (WiFi.status() == WL_CONNECTED) {
      if (!client.connected()) {
        Serial.print("Connecting to MQTT Server...");
        if (client.connect("ESP32_Traffic_System")) {
          Serial.println(" Connected!");
          client.subscribe(TOPIC_COMMAND);
        } else {
          Serial.print(" Failed, rc=");
          Serial.println(client.state());
        }
      }

      client.loop();

      if (client.connected()) {
        JsonDocument doc;
        const char* densityNames[] = {"EMPTY", "LOW", "MEDIUM", "HIGH"};

        // تحويل الكثافة لأرقام تناسب المجسم (من 0 إلى 6)
        int estCars[4];
        for (int i = 0; i < 4; i++) {
          if (laneDensity[i] == EMPTY) estCars[i] = 0;
          else if (laneDensity[i] == LOW_DENSITY) estCars[i] = 2;
          else if (laneDensity[i] == MEDIUM_DENSITY) estCars[i] = 4;
          else if (laneDensity[i] == HIGH_DENSITY) estCars[i] = 6;
        }

        doc["nDensity"] = densityNames[laneDensity[0]]; doc["nTime"] = allocatedGreenTime[0] / 1000;
        doc["eDensity"] = densityNames[laneDensity[1]]; doc["eTime"] = allocatedGreenTime[1] / 1000;
        doc["sDensity"] = densityNames[laneDensity[2]]; doc["sTime"] = allocatedGreenTime[2] / 1000;
        doc["wDensity"] = densityNames[laneDensity[3]]; doc["wTime"] = allocatedGreenTime[3] / 1000;

        doc["nCars"] = estCars[0];
        doc["eCars"] = estCars[1];
        doc["sCars"] = estCars[2];
        doc["wCars"] = estCars[3];

        doc["state"] = currentState;
        doc["activeLane"] = currentState / 2;
        doc["emergencyLane"] = isEmMode ? emLane : 0;

        char jsonString[300];
        serializeJson(doc, jsonString);
        client.publish(TOPIC_DATA, jsonString);

        // طباعة البيانات في السيريال للتأكد
        Serial.println("Data Sent -> " + String(jsonString));
      }
    }
    lastSync = now;
  }
}
