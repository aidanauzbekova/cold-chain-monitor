# Cold Chain Monitor

Мониторинг холодильника с лекарствами на Arduino UNO.
Курс «Интернет вещей» (CSS-4009), Narxoz University. Узбекова Айдана, группа 6.

Лекарства и вакцины нужно хранить при **+2…+8 °C**. Устройство круглосуточно следит за температурой
(DHT11) и дверью (кнопка), само включает тревогу и записывает все события.

Тревога включается, если:
- температура держится вне нормы дольше **60 секунд** (короткий скачок при открытой двери — не тревога);
- дверь открыта дольше **90 секунд**;
- датчик не отвечает 3 раза подряд.

Решение о тревоге принимает сама плата: красный светодиод, пищалка и надпись на LCD работают даже без ноутбука и интернета.

![Архитектура](diagrams/plain_architecture.png)

## Цепочка IoT

```
DHT11 + кнопка-дверь -> Arduino UNO (тревога: светодиоды, пищалка, LCD 1602)
  -> USB (Serial 115200, строки TELEMETRY / JOURNAL)
  -> ноутбук: gateway.py -> MQTT по TLS (broker.hivemq.com:8883)
  -> monitor.py (SQLite, подтверждение событий, отчёт за сутки, MKT)
  -> веб-дашборд (Flask) + Telegram-бот
  <- команды обратно: дашборд/бот -> MQTT .../control -> шлюз -> USB -> плата
```

## Что в репозитории

| Папка / файл | Что внутри |
|---|---|
| `firmware/coldchain_uno_lcd/` | прошивка Arduino UNO: DHT11, LCD 1602, светодиоды, пищалка, кнопка |
| `firmware/coldchain_tinkercad_en/` | версия для симулятора Tinkercad (TMP36 вместо DHT11, сообщения на английском) |
| `main.py` | запускает всю Python-часть одной командой |
| `gateway.py`, `mqtt_util.py` | шлюз USB ↔ MQTT, TLS-подключение |
| `monitor.py` | подтверждения (ack), хранение в SQLite, отчёт за сутки, MKT, контроль связи |
| `telegram_bot.py` | оповещения и кнопки 📊 Статус, 📋 Отчёт, 🔕 Выключить звук |
| `web.py`, `templates/`, `static/` | веб-дашборд с графиком (Chart.js) |
| `config.example.json`, `requirements.txt` | пример настроек и зависимости Python |
| `diagrams/` | схемы проекта (PNG): архитектура, принципиальная схема, блок-схема, поток данных, состояния; схема Tinkercad |
| `images/` | фото макета и скриншоты дашборда, бота, терминала |

`config.json` (с токеном бота) и `coldchain.db` в репозиторий не загружаются — они в `.gitignore`.

## Сборка

| Вывод Arduino | Подключение |
|---|---|
| D2 | кнопка → GND (`INPUT_PULLUP`, нажата = LOW) |
| D4 | DHT11, вывод S |
| D5 / D6 | зелёный / красный светодиод → 220 Ом → GND |
| D8 | пищалка → GND |
| D12, D11 | LCD RS, E |
| D10, D9, D7, D3 | LCD DB4, DB5, DB6, DB7 (4-битный режим) |
| 5V, GND | DHT11 +/−, LCD VDD/VSS, подсветка A (через 220 Ом) / K |

LCD: RW → GND, V0 → GND. Пины D0 и D1 свободны — они заняты USB.

![Принципиальная схема](diagrams/schematic.png)

## Прошивка

1. Arduino IDE → Library Manager → установить **DHT sensor library** (Adafruit).
2. Открыть `firmware/coldchain_uno_lcd/coldchain_uno_lcd.ino`, выбрать плату Arduino UNO и порт, загрузить.
3. `#define DEMO_ROOM 1` — режим показа в комнате (норма 18…31 °C). Для настоящего холодильника поставить `0` (норма 2…8 °C).

## Tinkercad

В Tinkercad нет DHT11, поэтому температуру меряет TMP36 (A0), остальное подключение то же. Код: `firmware/coldchain_tinkercad_en/`. В Serial Monitor команда `s` выключает звук на 2 минуты.

| Схема | Перегрев |
|---|---|
| ![](images/tinkercad_circuit.png) | ![](images/tinkercad_alarm.png) |

## Запуск Python-части (macOS)

```bash
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
cp config.example.json config.json      # вписать токен бота и свой username
python main.py
```

Дашборд: http://localhost:8080 · Остановить: Ctrl + C.
Перед запуском закрой Arduino IDE: порт может держать только одна программа.

## MQTT

Топики `aidana/coldchain/fridge01/...`:

| Топик | Кто публикует | QoS | Что внутри |
|---|---|---|---|
| `telemetry` | шлюз | 0 | состояние раз в 2 с |
| `journal` | шлюз | 1 | события (дверь, тревога, датчик…) |
| `control` | монитор, дашборд, бот | 1 | `ack`, `silence`, `set_range` |
| `availability` | шлюз (+ Last Will) | 1, retained | `online` / `offline` |

## Безопасность

- Канал ноутбук → брокер зашифрован TLS (порт 8883), сертификат брокера проверяется.
- Токен бота хранится только в `config.json`; бот отвечает только пользователям из `telegram_users`.
- Плата сама проверяет команду `set_range` (−20…40 °C, ширина ≥ 1 °C), иначе отвечает `CMD_ERROR`.
- Ограничение: публичный брокер без логина. Для реального использования нужен свой брокер с авторизацией и ACL.

## Фото

| Норма | Дверь открыта слишком долго | Перегрев |
|---|---|---|
| ![](images/photo%20norma.jpg) | ![](images/photo%20door%20alarm.jpg) | ![](images/photo%20too%20warm.jpg) |

Дашборд:

![Дашборд](images/dashboard.png)
