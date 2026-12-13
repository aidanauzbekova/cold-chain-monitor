// Cold Chain Monitor — холодильник с лекарствами (версия для Tinkercad, с экраном LCD)
// Узбекова Айдана, группа 6, CSS-4009
//
// В Tinkercad нет DHT11, поэтому температуру меряет TMP36 (A0).
// Интернета тут нет: всё видно на экране, светодиодах, пищалке и в Serial Monitor.
//
// Подключение:
//   LCD 16x2: RS -> D12, E -> D11, D4 -> D10, D5 -> D9, D6 -> D7, D7 -> D3,
//             RW -> GND, VSS -> GND, VDD -> 5V, V0 -> GND, A (LED+) -> 5V через 220 Ом, K (LED-) -> GND
//   TMP36: левая ножка -> 5V, средняя -> A0, правая -> GND
//   кнопка (дверь): D2 и GND
//   зелёный светодиод: D5 -> 220 Ом -> GND
//   красный светодиод: D6 -> 220 Ом -> GND
//   пищалка: D8 и GND

#include <LiquidCrystal.h>

const int PIN_DOOR = 2;
const int PIN_TMP = A0;
const int PIN_GREEN = 5;
const int PIN_RED = 6;
const int PIN_BUZZER = 8;

LiquidCrystal lcd(12, 11, 10, 9, 7, 3);

// 1 = демо в комнате (18...31 °C), 0 = настоящий холодильник (2...8 °C)
#define DEMO_ROOM 1
#if DEMO_ROOM
const float LO = 18.0;
const float HI = 31.0;
#else
const float LO = 2.0;
const float HI = 8.0;
#endif

const float HYST = 0.3;
const unsigned long CONFIRM_MS = 60000;
const unsigned long DOOR_LIMIT_MS = 90000;
const unsigned long SILENCE_MS = 120000;
const unsigned long SAMPLE_MS = 1000;
const unsigned long PRINT_MS = 2000;
const unsigned long LCD_MS = 500;
const float SMOOTH = 0.5;

float tempC = 0;
bool tempReady = false;
bool sensorFailed = false;

int zone = 0;
unsigned long outSince = 0;

bool doorOpen = false;
unsigned long doorOpenedAt = 0;
bool doorAlarm = false;
int lastButton = HIGH;
unsigned long lastButtonChange = 0;

bool silenced = false;
unsigned long silencedAt = 0;
int lastCauses = 0;

unsigned long lastSample = 0;
unsigned long lastPrint = 0;
unsigned long lastLcd = 0;

const char* zoneName() {
  if (sensorFailed) {
    return "SENSOR_FAIL";
  }
  if (zone == 1) {
    return "CHECKING";
  }
  if (zone == 2) {
    return "TOO_WARM";
  }
  if (zone == 3) {
    return "TOO_COLD";
  }
  return "IN_RANGE";
}

void event(const char* text) {
  Serial.print(F(">>> "));
  Serial.println(text);
}

void measure(unsigned long now) {
  int raw = analogRead(PIN_TMP);
  float volts = raw * 5.0 / 1023.0;
  float t = (volts - 0.5) * 100.0;

  if (t < -40.0 || t > 125.0) {
    if (!sensorFailed) {
      sensorFailed = true;
      event("SENSOR_FAIL: sensor not responding");
    }
    return;
  }
  if (sensorFailed) {
    sensorFailed = false;
    event("SENSOR_OK: sensor works again");
  }

  if (!tempReady) {
    tempC = t;
    tempReady = true;
  } else {
    tempC = tempC + SMOOTH * (t - tempC);
  }

  bool tooWarm = tempC > HI;
  bool tooCold = tempC < LO;
  bool backInside = tempC <= HI - HYST && tempC >= LO + HYST;

  if (zone == 0) {
    if (tooWarm || tooCold) {
      zone = 1;
      outSince = now;
      event("CHECKING: out of range, waiting 60 s");
    }
  } else if (zone == 1) {
    if (backInside) {
      zone = 0;
      event("IN_RANGE: short spike, no alarm");
    } else if (now - outSince >= CONFIRM_MS) {
      if (tooWarm) {
        zone = 2;
        event("TOO_WARM: too warm for over 1 min!");
      } else {
        zone = 3;
        event("TOO_COLD: too cold for over 1 min!");
      }
    }
  } else {
    if (backInside) {
      zone = 0;
      event("TEMP_OK: temperature back to normal");
    }
  }
}

void watchDoor(unsigned long now) {
  int b = digitalRead(PIN_DOOR);
  if (b != lastButton && now - lastButtonChange > 80) {
    lastButtonChange = now;
    lastButton = b;
    if (b == LOW) {
      doorOpen = !doorOpen;
      if (doorOpen) {
        doorOpenedAt = now;
        event("DOOR_OPENED: door opened");
      } else {
        doorAlarm = false;
        Serial.print(F(">>> DOOR_CLOSED: door closed after "));
        Serial.print((now - doorOpenedAt) / 1000);
        Serial.println(F(" s"));
      }
    }
  }
  if (doorOpen && !doorAlarm && now - doorOpenedAt >= DOOR_LIMIT_MS) {
    doorAlarm = true;
    event("DOOR_LEFT_OPEN: door open over 90 s!");
  }
}

void readCommand() {
  while (Serial.available() > 0) {
    char c = Serial.read();
    if (c == 's' || c == 'S') {
      if (lastCauses != 0) {
        silenced = true;
        silencedAt = millis();
        event("SILENCED: sound off for 2 minutes");
      } else {
        event("no alarm, nothing to silence");
      }
    }
  }
}

void updateAlarm(unsigned long now) {
  int causes = 0;
  if (zone == 2 || zone == 3) {
    causes = causes | 1;
  }
  if (doorAlarm) {
    causes = causes | 2;
  }
  if (sensorFailed) {
    causes = causes | 4;
  }

  int newCauses = causes & ~lastCauses;
  if (newCauses != 0 || causes == 0) {
    silenced = false;
  }
  if (silenced && now - silencedAt >= SILENCE_MS) {
    silenced = false;
    event("SILENCE_ENDED: sound back on");
  }
  lastCauses = causes;

  if (causes == 0) {
    digitalWrite(PIN_GREEN, HIGH);
    digitalWrite(PIN_RED, LOW);
    noTone(PIN_BUZZER);
    return;
  }

  digitalWrite(PIN_GREEN, LOW);

  unsigned long period = 1000;
  if ((causes & 1) || (causes & 4)) {
    period = 250;
  }
  bool on = (now / period) % 2 == 0;
  if (on) {
    digitalWrite(PIN_RED, HIGH);
  } else {
    digitalWrite(PIN_RED, LOW);
  }

  unsigned long phase = now % 1000;
  bool beep = phase < 100 || (phase > 200 && phase < 300);
  if (beep && !silenced) {
    tone(PIN_BUZZER, 3000);
  } else {
    noTone(PIN_BUZZER);
  }
}

void printStatus(unsigned long now) {
  Serial.print(F("Temp: "));
  if (tempReady && !sensorFailed) {
    Serial.print(tempC, 1);
    Serial.print(F(" C"));
  } else {
    Serial.print(F("no data"));
  }
  Serial.print(F(" | "));
  Serial.print(zoneName());
  Serial.print(F(" | door: "));
  if (doorOpen) {
    Serial.print(F("open "));
    Serial.print((now - doorOpenedAt) / 1000);
    Serial.print(F(" s"));
  } else {
    Serial.print(F("closed"));
  }
  if (lastCauses != 0) {
    Serial.print(F(" | ALARM"));
    if (silenced) {
      Serial.print(F(" (muted)"));
    }
  }
  Serial.println();
}

void showLcd(unsigned long now) {
  lcd.setCursor(0, 0);
  if (tempReady && !sensorFailed) {
    lcd.print(tempC, 1);
    lcd.print(F("C "));
  } else {
    lcd.print(F("--.-C "));
  }
  if (sensorFailed) {
    lcd.print(F("SENSOR ERR"));
  } else if (zone == 0) {
    lcd.print(F("NORMA     "));
  } else if (zone == 1) {
    lcd.print(F("CHECKING  "));
  } else if (zone == 2) {
    lcd.print(F("TOO WARM  "));
  } else {
    lcd.print(F("TOO COLD  "));
  }

  lcd.setCursor(0, 1);
  if (doorOpen) {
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
  Serial.begin(9600);
  lcd.begin(16, 2);
  lcd.print(F("Cold Chain"));
  lcd.setCursor(0, 1);
  lcd.print(F("Monitor"));
  delay(1000);
  lcd.clear();
  pinMode(PIN_DOOR, INPUT_PULLUP);
  pinMode(PIN_GREEN, OUTPUT);
  pinMode(PIN_RED, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_GREEN, HIGH);
  Serial.println(F("Cold Chain Monitor (Tinkercad) started"));
  Serial.print(F("Range: "));
  Serial.print(LO, 1);
  Serial.print(F(" ... "));
  Serial.print(HI, 1);
  Serial.println(F(" C"));
  Serial.println(F("Command: s = silence buzzer for 2 minutes"));
}

void loop() {
  readCommand();
  unsigned long now = millis();

  if (now - lastSample >= SAMPLE_MS) {
    lastSample = now;
    measure(now);
  }
  watchDoor(now);
  updateAlarm(now);

  if (now - lastLcd >= LCD_MS) {
    lastLcd = now;
    showLcd(now);
  }

  if (now - lastPrint >= PRINT_MS) {
    lastPrint = now;
    printStatus(now);
  }
}
