/*
  Cold Chain Monitor — контроль холодильника с лекарствами (Arduino Uno)
  Курс CSS-4009 (Internet of Things), Narxoz University
  Узбекова Айдана, группа 6

  Цепочка IoT:
    DHT11 (температура) + кнопка (дверь) -> Arduino Uno
    -> USB-кабель (Serial, 115200) -> Python-шлюз на ноутбуке (gateway.py)
    -> MQTT-брокер -> дашборд, журнал, отчёт за сутки, Telegram-бот

  У Arduino Uno нет Wi-Fi, поэтому в сеть данные отправляет ноутбук.
  Но решение о тревоге принимает сама плата (edge): если ноутбук выключат,
  светодиоды и пищалка всё равно сработают.

  Что передаётся по USB (одна строка = одно сообщение):
    плата -> ноутбук:
      TELEMETRY {json}   состояние раз в 2 с
      JOURNAL {json}     важное событие; повторяется каждые 5 с, пока нет подтверждения
    ноутбук -> плата:
      {"cmd":"ack","boot":N,"aid":N}         событие сохранено, можно убрать из очереди
      {"cmd":"silence"}                       выключить звук на 2 минуты
      {"cmd":"set_range","lo":2,"hi":8}       новая норма температуры

  Экран LCD 16x2 (без I2C-модуля, 4-битный режим, DB0-DB3 не подключаем):
    LCD_ON_A_PINS 0:  RS -> D12, E -> D11, DB4 -> D10, DB5 -> D9, DB6 -> D7, DB7 -> D3
    LCD_ON_A_PINS 1:  RS -> A0,  E -> A1,  DB4 -> A2,  DB5 -> A3, DB6 -> A4, DB7 -> A5
    VSS -> GND, VDD -> 5V, V0 -> GND (или средняя ножка потенциометра 10 кОм),
    RW -> GND, A (LED+) -> 5V через 220 Ом, K (LED-) -> GND

  Библиотеки: DHT sensor library (Adafruit), LiquidCrystal и EEPROM (встроенные).
*/

#include <DHT.h>
#include <EEPROM.h>
#include <LiquidCrystal.h>

// ---------- Пины Arduino Uno ----------
const int PIN_DOOR = 2;      // кнопка "дверь": нажали — открыта, нажали ещё раз — закрыта (INPUT_PULLUP)
const int PIN_DHT = 4;       // DHT11, вывод S
const int PIN_GREEN = 5;     // зелёный светодиод "норма" (через 220 Ом)
const int PIN_RED = 6;       // красный светодиод "тревога" (через 220 Ом)
const int PIN_BUZZER = 8;    // пищалка
// Пины D0 и D1 заняты USB (Serial) — их не трогаем.

// Куда подключён экран: 0 = пины D12, D11, D10, D9, D7, D3;  1 = пины A0...A5
#define LCD_ON_A_PINS 0
#if LCD_ON_A_PINS
LiquidCrystal lcd(A0, A1, A2, A3, A4, A5);  // RS, E, DB4, DB5, DB6, DB7
#else
LiquidCrystal lcd(12, 11, 10, 9, 7, 3);     // RS, E, DB4, DB5, DB6, DB7
#endif
const unsigned long LCD_MS = 500;          // экран обновляем раз в 0,5 с
const unsigned long LCD_REINIT_MS = 10000; // раз в 10 с заново настраиваем экран:
                                           // если провод на миг отошёл, экран сам восстановится
unsigned long lastLcd = 0;
unsigned long lastLcdInit = 0;

// ---------- Настройки логики ----------
// Норма хранения лекарств и вакцин: +2...+8 °C (рекомендации ВОЗ).
// DEMO_ROOM = 0 — настоящий режим холодильника: норма 2...8 °C.
// DEMO_ROOM = 1 — режим показа в комнате (там ~28 °C): норма 18...31 °C,
//                 чтобы перегрев можно было показать теплом ладони.
// Логика тревоги одинаковая, меняются только границы.
// Границы можно поменять и без перепрошивки: командой set_range с дашборда.
#define DEMO_ROOM 1

// NO_GATEWAY = 1 — проверка платы без шлюза: каждое событие печатается один раз,
//                  плата не ждёт подтверждения (ack) и не повторяет записи.
// NO_GATEWAY = 0 — рабочий режим с Python-шлюзом: событие повторяется каждые 5 с, пока нет ack.
#define NO_GATEWAY 0

#if DEMO_ROOM
const float DEFAULT_LO = 18.0;
const float DEFAULT_HI = 31.0;
#else
const float DEFAULT_LO = 2.0;
const float DEFAULT_HI = 8.0;
#endif
const float HYSTERESIS = 0.3;            // в норму возвращаемся на 0,3 °C внутри диапазона
const unsigned long CONFIRM_MS = 60000;  // тревога, только если отклонение держится 60 с
const unsigned long DOOR_LIMIT_MS = 90000;  // дверь открыта дольше 90 с -> тревога
const unsigned long SILENCE_MS = 120000UL;  // звук можно выключить на 2 минуты
const unsigned long SAMPLE_MS = 1000;       // DHT11 читаем раз в 1 с (чаще он не умеет)
const unsigned long TELEMETRY_MS = 2000;    // телеметрия раз в 2 с
const unsigned long RESEND_MS = 5000;       // событие без подтверждения повторяем через 5 с
const float SMOOTH = 0.5;                   // сглаживание температуры (больше = быстрее реагирует)

DHT dht(PIN_DHT, DHT11);


// ---------- Состояние: температура ----------
enum Zone {
  IN_RANGE,
  CHECKING,
  TOO_WARM,
  TOO_COLD
};

float lo = DEFAULT_LO;
float hi = DEFAULT_HI;
float tempC = 0;
float humidity = 0;
bool tempReady = false;
bool sensorFailed = false;
int badReads = 0;

Zone zone = IN_RANGE;
bool warmSide = true;
unsigned long excursionStart = 0;
float peak = 0;
unsigned long outsideMs = 0;
unsigned long lastSample = 0;

// ---------- Состояние: дверь ----------
bool doorOpen = false;
bool doorAlarm = false;
unsigned long doorOpenedAt = 0;
int lastButton = HIGH;
unsigned long buttonChangedAt = 0;
int stableButton = HIGH;

// ---------- Состояние: сигнализация ----------
bool silenced = false;
unsigned long silencedAt = 0;
int lastCauses = 0;
bool buzzing = false;

// ---------- Журнал событий с подтверждением ----------
// Событие хранится, пока шлюз не ответит {"cmd":"ack","boot":..,"aid":..}
struct Record {
  unsigned long aid;
  const char* kind;
  const char* detail;
  float temp;
  long value;        // durationSec или openSec
  float peakTemp;
  unsigned long uptime;
  unsigned long lastSent;
  bool sent;
};

const int QUEUE_SIZE = 6;
Record queue[QUEUE_SIZE];
int queueCount = 0;
unsigned long lostRecords = 0;
unsigned long nextAid = 1;
unsigned long bootTag = 0;

// ---------- Приём команд и таймеры ----------
char line[80];
int lineLen = 0;

unsigned long lastTelemetry = 0;
unsigned long telemetryNo = 0;

// =====================================================================
// Журнал
// =====================================================================

void printRecord(Record& r) {
  Serial.print(F("JOURNAL {\"kind\":\""));
  Serial.print(r.kind);
  Serial.print(F("\""));
  if (r.detail != nullptr) {
    Serial.print(F(",\"detail\":\""));
    Serial.print(r.detail);
    Serial.print(F("\""));
  }
  if (!isnan(r.temp)) {
    Serial.print(F(",\"tempC\":"));
    Serial.print(r.temp, 1);
  }
  if (strcmp(r.kind, "TEMP_OK") == 0) {
    Serial.print(F(",\"durationSec\":"));
    Serial.print(r.value);
    Serial.print(F(",\"peakC\":"));
    Serial.print(r.peakTemp, 1);
  }
  if (strcmp(r.kind, "DOOR_CLOSED") == 0) {
    Serial.print(F(",\"openSec\":"));
    Serial.print(r.value);
  }
  if (strcmp(r.kind, "RANGE_SET") == 0) {
    Serial.print(F(",\"lo\":"));
    Serial.print(lo, 1);
    Serial.print(F(",\"hi\":"));
    Serial.print(hi, 1);
  }
  Serial.print(F(",\"id\":\"fridge01\",\"boot\":"));
  Serial.print(bootTag);
  Serial.print(F(",\"aid\":"));
  Serial.print(r.aid);
  Serial.print(F(",\"uptime\":"));
  Serial.print(r.uptime);
  Serial.println(F("}"));
}

void addRecord(const char* kind, const char* detail, long value, float peakTemp) {
  if (queueCount == QUEUE_SIZE) {
    // очередь полна: убираем самое старое событие
    for (int i = 0; i < QUEUE_SIZE - 1; i++) {
      queue[i] = queue[i + 1];
    }
    queueCount--;
    lostRecords++;
  }
  Record& r = queue[queueCount];
  r.aid = nextAid;
  nextAid++;
  r.kind = kind;
  r.detail = detail;
  if (tempReady && !sensorFailed) {
    r.temp = tempC;
  } else {
    r.temp = NAN;
  }
  r.value = value;
  r.peakTemp = peakTemp;
  r.uptime = millis() / 1000;
  r.sent = false;
  r.lastSent = 0;
  queueCount++;
}

void note(const char* kind, const char* detail) {
  addRecord(kind, detail, 0, 0);
}

void ackRecord(unsigned long aid) {
  for (int i = 0; i < queueCount; i++) {
    if (queue[i].aid == aid) {
      for (int j = i; j < queueCount - 1; j++) {
        queue[j] = queue[j + 1];
      }
      queueCount--;
      return;
    }
  }
}

void sendPending(unsigned long now) {
#if NO_GATEWAY
  // без шлюза: печатаем каждое событие один раз и сразу убираем из очереди
  while (queueCount > 0) {
    printRecord(queue[0]);
    ackRecord(queue[0].aid);
  }
  return;
#endif
  for (int i = 0; i < queueCount; i++) {
    bool due = !queue[i].sent || now - queue[i].lastSent >= RESEND_MS;
    if (due) {
      printRecord(queue[i]);
      queue[i].sent = true;
      queue[i].lastSent = now;
    }
  }
}

// =====================================================================
// Команды от шлюза
// =====================================================================

// Достаёт число после "ключ": из строки, например "lo":2.5
bool findNumber(const char* text, const char* key, float& out) {
  const char* p = strstr(text, key);
  if (p == nullptr) {
    return false;
  }
  p += strlen(key);
  out = atof(p);
  return true;
}

void saveRange() {
  EEPROM.put(0, (int)1238);
  EEPROM.put(2, lo);
  EEPROM.put(6, hi);
}

void loadRange() {
  int mark = 0;
  EEPROM.get(0, mark);
  if (mark != 1238) {
    return;
  }
  float a = 0;
  float b = 0;
  EEPROM.get(2, a);
  EEPROM.get(6, b);
  if (a >= -20 && b <= 40 && b - a >= 1) {
    lo = a;
    hi = b;
  }
}

void handleCommand(const char* text) {
  if (text[0] != '{') {
    note("CMD_ERROR", "not_json");
    return;
  }
  if (strstr(text, "\"ack\"") != nullptr) {
    float boot = 0;
    float aid = 0;
    findNumber(text, "\"boot\":", boot);
    findNumber(text, "\"aid\":", aid);
    if ((unsigned long)boot == bootTag) {
      ackRecord((unsigned long)aid);
    }
    return;
  }
  if (strstr(text, "\"silence\"") != nullptr) {
    if (lastCauses != 0) {
      silenced = true;
      silencedAt = millis();
      note("SILENCED", "dashboard");
    } else {
      note("CMD_ERROR", "no_alarm");
    }
    return;
  }
  if (strstr(text, "\"set_range\"") != nullptr) {
    float newLo = 0;
    float newHi = 0;
    bool ok = findNumber(text, "\"lo\":", newLo) && findNumber(text, "\"hi\":", newHi);
    if (ok && newLo >= -20 && newHi <= 40 && newHi - newLo >= 1) {
      lo = newLo;
      hi = newHi;
      saveRange();
      note("RANGE_SET", nullptr);
    } else {
      note("CMD_ERROR", "bad_range");
    }
    return;
  }
  note("CMD_ERROR", "unknown_cmd");
}

void readCommands() {
  while (Serial.available() > 0) {
    char c = Serial.read();
    if (c == '\r') {
      continue;
    }
    if (c == '\n') {
      line[lineLen] = '\0';
      if (lineLen > 0) {
        handleCommand(line);
      }
      lineLen = 0;
      continue;
    }
    if (lineLen < (int)sizeof(line) - 1) {
      line[lineLen] = c;
      lineLen++;
    }
  }
}

// =====================================================================
// Температура: сглаживание + автомат состояний
// =====================================================================

void updateZone(float t, unsigned long now, unsigned long step) {
  bool tooWarm = t > hi;
  bool tooCold = t < lo;
  bool outside = tooWarm || tooCold;

  if (zone != IN_RANGE) {
    outsideMs += step;
  }

  if (zone == IN_RANGE) {
    if (outside) {
      zone = CHECKING;
      warmSide = tooWarm;
      excursionStart = now;
      peak = t;
    }
    return;
  }

  // запоминаем самую высокую (или самую низкую) температуру отклонения
  if (warmSide && t > peak) {
    peak = t;
  }
  if (!warmSide && t < peak) {
    peak = t;
  }

  if (zone == CHECKING) {
    if (!outside) {
      zone = IN_RANGE;   // короткий скачок, например открыли дверь, — не тревога
    } else if (now - excursionStart >= CONFIRM_MS) {
      if (warmSide) {
        zone = TOO_WARM;
        note("TEMP_HIGH", "above_range_60s");
      } else {
        zone = TOO_COLD;
        note("TEMP_LOW", "below_range_60s");
      }
    }
    return;
  }

  // в тревоге: в норму только с запасом 0,3 °C (гистерезис)
  bool back = false;
  if (zone == TOO_WARM && t <= hi - HYSTERESIS) {
    back = true;
  }
  if (zone == TOO_COLD && t >= lo + HYSTERESIS) {
    back = true;
  }
  if (back) {
    zone = IN_RANGE;
    long duration = (now - excursionStart) / 1000;
    addRecord("TEMP_OK", nullptr, duration, peak);
  }
}

void measure(unsigned long now) {
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (isnan(t)) {
    badReads++;
    if (badReads >= 3 && !sensorFailed) {
      sensorFailed = true;
      note("SENSOR_FAIL", "no_response");
    }
    return;
  }
  badReads = 0;
  if (sensorFailed) {
    sensorFailed = false;
    note("SENSOR_OK", nullptr);
  }
  if (!tempReady) {
    tempC = t;
    tempReady = true;
  } else {
    tempC = tempC + SMOOTH * (t - tempC);
  }
  if (!isnan(h)) {
    humidity = h;
  }
  updateZone(tempC, now, SAMPLE_MS);
}

// =====================================================================
// Дверь: каждое нажатие кнопки = открыть / закрыть
// =====================================================================

void watchDoor(unsigned long now) {
  int raw = digitalRead(PIN_DOOR);
  if (raw != lastButton) {
    lastButton = raw;
    buttonChangedAt = now;
  }
  // антидребезг 80 мс: кнопка должна держать новое положение 80 мс подряд
  if (raw != stableButton && now - buttonChangedAt >= 80) {
    stableButton = raw;
    if (stableButton == LOW) {
      doorOpen = !doorOpen;
      if (doorOpen) {
        doorOpenedAt = now;
        note("DOOR_OPENED", nullptr);
      } else {
        long openSec = (now - doorOpenedAt) / 1000;
        doorAlarm = false;
        addRecord("DOOR_CLOSED", nullptr, openSec, 0);
      }
    }
  }
  if (doorOpen && !doorAlarm && now - doorOpenedAt >= DOOR_LIMIT_MS) {
    doorAlarm = true;
    note("DOOR_LEFT_OPEN", "over_90s");
  }
}

// =====================================================================
// Светодиоды и пищалка
// =====================================================================

void updateAlarm(unsigned long now) {
  int causes = 0;
  if (zone == TOO_WARM || zone == TOO_COLD) {
    causes = causes | 1;
  }
  if (doorAlarm) {
    causes = causes | 2;
  }
  if (sensorFailed) {
    causes = causes | 4;
  }

  // новая причина тревоги снова включает звук
  int newCauses = causes & ~lastCauses;
  if (newCauses != 0 || causes == 0) {
    silenced = false;
  }
  if (silenced && now - silencedAt >= SILENCE_MS) {
    silenced = false;
    note("SILENCE_ENDED", "timeout");
  }
  lastCauses = causes;

  bool alarm = causes != 0;
  if (alarm) {
    digitalWrite(PIN_GREEN, LOW);
  } else {
    digitalWrite(PIN_GREEN, HIGH);
  }

  // температура или датчик — мигает часто, только дверь — медленно
  unsigned long period = 1000;
  if ((causes & 5) != 0) {
    period = 250;
  }
  bool ledOn = alarm && (now % period < period / 2);
  if (ledOn) {
    digitalWrite(PIN_RED, HIGH);
  } else {
    digitalWrite(PIN_RED, LOW);
  }

  // два коротких сигнала каждую секунду
  unsigned long ms = now % 1000;
  bool beepPhase = ms < 120 || (ms >= 240 && ms < 360);
  bool wantSound = alarm && !silenced && beepPhase;
  if (wantSound && !buzzing) {
    tone(PIN_BUZZER, 3000);
  }
  if (!wantSound && buzzing) {
    noTone(PIN_BUZZER);
  }
  buzzing = wantSound;
}

// =====================================================================
// Телеметрия
// =====================================================================

const char* zoneName() {
  if (sensorFailed) {
    return "SENSOR_FAIL";
  }
  if (zone == CHECKING) {
    return "CHECKING";
  }
  if (zone == TOO_WARM) {
    return "TOO_WARM";
  }
  if (zone == TOO_COLD) {
    return "TOO_COLD";
  }
  return "IN_RANGE";
}

void sendTelemetry(unsigned long now) {
  telemetryNo++;
  Serial.print(F("TELEMETRY {\"id\":\"fridge01\",\"n\":"));
  Serial.print(telemetryNo);
  Serial.print(F(",\"tempC\":"));
  if (tempReady && !sensorFailed) {
    Serial.print(tempC, 1);
    Serial.print(F(",\"hum\":"));
    Serial.print((int)humidity);
  } else {
    Serial.print(F("null"));
  }
  Serial.print(F(",\"zone\":\""));
  Serial.print(zoneName());
  Serial.print(F("\",\"door\":\""));
  if (doorOpen) {
    Serial.print(F("open"));
  } else {
    Serial.print(F("closed"));
  }
  Serial.print(F("\",\"doorSec\":"));
  if (doorOpen) {
    Serial.print((now - doorOpenedAt) / 1000);
  } else {
    Serial.print(0);
  }
  Serial.print(F(",\"alarm\":"));
  if (lastCauses != 0) {
    Serial.print(F("true"));
  } else {
    Serial.print(F("false"));
  }
  Serial.print(F(",\"silenced\":"));
  if (silenced) {
    Serial.print(F("true"));
  } else {
    Serial.print(F("false"));
  }
  Serial.print(F(",\"lo\":"));
  Serial.print(lo, 1);
  Serial.print(F(",\"hi\":"));
  Serial.print(hi, 1);
  Serial.print(F(",\"outMin\":"));
  Serial.print(outsideMs / 60000.0, 1);
  Serial.print(F(",\"queue\":"));
  Serial.print(queueCount);
  Serial.print(F(",\"lost\":"));
  Serial.print(lostRecords);
  Serial.print(F(",\"link\":\"usb\",\"uptime\":"));
  Serial.print(now / 1000);
  Serial.println(F("}"));
}

// =====================================================================
// setup / loop
// =====================================================================

// =====================================================================
// Экран LCD
// =====================================================================

void showLcd(unsigned long now) {
  if (now - lastLcdInit >= LCD_REINIT_MS) {
    lastLcdInit = now;
    lcd.begin(16, 2);
  }

  // 1-я строка: температура и состояние
  lcd.setCursor(0, 0);
  if (tempReady && !sensorFailed) {
    lcd.print(tempC, 1);
    lcd.print(F("C "));
  } else {
    lcd.print(F("--.-C "));
  }
  if (sensorFailed) {
    lcd.print(F("SENSOR ERR"));
  } else if (zone == CHECKING) {
    lcd.print(F("CHECKING  "));
  } else if (zone == TOO_WARM) {
    lcd.print(F("TOO WARM  "));
  } else if (zone == TOO_COLD) {
    lcd.print(F("TOO COLD  "));
  } else {
    lcd.print(F("NORMA     "));
  }

  // 2-я строка: дверь или тревога
  lcd.setCursor(0, 1);
  if (doorOpen && doorAlarm) {
    lcd.print(F("DOOR ALARM "));
    lcd.print((now - doorOpenedAt) / 1000);
    lcd.print(F("s     "));
  } else if (doorOpen) {
    lcd.print(F("Door open "));
    lcd.print((now - doorOpenedAt) / 1000);
    lcd.print(F("s      "));
  } else if (lastCauses != 0 && silenced) {
    lcd.print(F("ALARM - muted   "));
  } else if (lastCauses != 0) {
    lcd.print(F("ALARM!          "));
  } else {
    lcd.print(F("Door closed     "));
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_DOOR, INPUT_PULLUP);
  pinMode(PIN_GREEN, OUTPUT);
  pinMode(PIN_RED, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  dht.begin();
  lcd.begin(16, 2);
  lcd.print(F("Cold Chain"));
  lcd.setCursor(0, 1);
  lcd.print(F("Monitor"));
  delay(1000);
  lcd.clear();

  loadRange();
  // номер загрузки: счётчик в EEPROM, у каждого включения платы свой
  // (по нему шлюз отличает новые события от повторов)
  EEPROM.get(16, bootTag);
  if (bootTag == 0xFFFFFFFFUL) {
    bootTag = 0;
  }
  bootTag = bootTag + 1;
  EEPROM.put(16, bootTag);
  note("BOOT", nullptr);
  Serial.println(F("# Cold Chain Monitor (Arduino Uno) ready"));
}

void loop() {
  // сначала команды, потом время: иначе "now" окажется раньше момента команды
  readCommands();
  unsigned long now = millis();

  watchDoor(now);

  if (now - lastSample >= SAMPLE_MS) {
    lastSample = now;
    measure(now);
  }
  updateAlarm(now);
  sendPending(now);

  if (now - lastLcd >= LCD_MS) {
    lastLcd = now;
    showLcd(now);
  }

  if (now - lastTelemetry >= TELEMETRY_MS) {
    lastTelemetry = now;
    sendTelemetry(now);
  }
}
