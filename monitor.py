# monitor.py - основная обработка на ноутбуке
# слушает MQTT, сохраняет все в SQLite, отвечает плате ack на события,
# считает отчет за день и решает что отправить в телеграм

import json
import logging
import math
import sqlite3
import threading
import time
from datetime import datetime

from mqtt_util import make_client, start

log = logging.getLogger("monitor")

# текст событий для журнала и бота
TEXT = {
    "TEMP_HIGH": "Перегрев: выше диапазона больше минуты",
    "TEMP_LOW": "Переохлаждение: ниже диапазона больше минуты",
    "TEMP_OK": "Температура в норме",
    "DOOR_OPENED": "Дверь открыта",
    "DOOR_CLOSED": "Дверь закрыта",
    "DOOR_LEFT_OPEN": "Дверь открыта больше 90 с",
    "SENSOR_FAIL": "Неисправен датчик температуры",
    "SENSOR_OK": "Датчик снова работает",
    "SILENCED": "Звук выключен на 2 минуты",
    "SILENCE_ENDED": "Звук снова включён",
    "RANGE_SET": "Изменён диапазон",
    "CMD_ERROR": "Команда отклонена",
    "BOOT": "Плата запущена",
}

ICON = {
    "TEMP_HIGH": "🔴", "TEMP_LOW": "🔵", "TEMP_OK": "🟢",
    "DOOR_OPENED": "🚪", "DOOR_CLOSED": "🚪", "DOOR_LEFT_OPEN": "🚨",
    "SENSOR_FAIL": "⚠️", "SENSOR_OK": "✅", "SILENCED": "🔕",
    "CMD_ERROR": "❗", "LINK": "📡", "LINK_OK": "📶",
}

# про эти события бот пишет в телеграм
TG_KINDS = ["TEMP_HIGH", "TEMP_LOW", "TEMP_OK", "DOOR_OPENED", "DOOR_CLOSED", "DOOR_LEFT_OPEN",
            "SENSOR_FAIL", "SENSOR_OK", "SILENCED", "CMD_ERROR"]

ALARM_KINDS = ["TEMP_HIGH", "TEMP_LOW", "DOOR_LEFT_OPEN", "SENSOR_FAIL"]

ZONE_RU = {
    "IN_RANGE": "в норме",
    "CHECKING": "проверка (вне диапазона)",
    "TOO_WARM": "ПЕРЕГРЕВ",
    "TOO_COLD": "ПЕРЕОХЛАЖДЕНИЕ",
    "SENSOR_FAIL": "датчик не отвечает",
}


def event_text(r):
    text = TEXT.get(r.get("kind"), r.get("kind", "?"))
    if r.get("kind") == "TEMP_OK" and "durationSec" in r:
        text += " (отклонение %d мин, пик %s °C)" % (round(r["durationSec"] / 60), r.get("peakC"))
    if r.get("kind") == "DOOR_CLOSED" and "openSec" in r:
        text += " через %s с" % r["openSec"]
    if r.get("kind") == "RANGE_SET":
        text += ": %s…%s °C" % (r.get("lo"), r.get("hi"))
    if r.get("kind") == "CMD_ERROR":
        text += " (%s)" % r.get("detail", "")
    return text


class Monitor:
    def __init__(self, cfg, db_path="coldchain.db"):
        self.cfg = cfg
        self.base = cfg["topic_prefix"] + "/" + cfg["device_id"] + "/"
        self.lock = threading.Lock()
        self.notify = None  # бот потом сюда передаст свою функцию

        self.state = {
            "tempC": None, "hum": None, "zone": None, "door": None, "doorSec": 0,
            "alarm": False, "silenced": False, "lo": None, "hi": None,
            "online": False, "updated": None,
        }
        self.last_telemetry = 0.0
        self.last_status_log = 0.0
        self.link_down_since = None
        self.link_alert_sent = False

        self.db = sqlite3.connect(db_path, check_same_thread=False)
        self.db.execute("""CREATE TABLE IF NOT EXISTS telemetry (
            ts REAL, temp REAL, hum REAL, zone TEXT, door TEXT, alarm INTEGER, lo REAL, hi REAL)""")
        self.db.execute("""CREATE TABLE IF NOT EXISTS journal (
            ts REAL, device TEXT, boot INTEGER, aid INTEGER, kind TEXT, text TEXT, temp REAL,
            raw TEXT, UNIQUE(device, boot, aid))""")
        self.db.commit()

        self.mqtt = make_client(cfg, "mon")
        self.mqtt.on_connect = self.on_connect
        self.mqtt.on_message = self.on_message

    # MQTT
    def start(self):
        start(self.mqtt, self.cfg, "monitor")
        threading.Thread(target=self.watch_link, daemon=True).start()

    def on_connect(self, client, userdata, flags, reason_code, properties):
        client.subscribe(self.base + "telemetry", qos=0)
        client.subscribe(self.base + "journal", qos=1)
        client.subscribe(self.base + "availability", qos=1)

    def on_message(self, client, userdata, msg):
        topic = msg.topic[len(self.base):]
        text = msg.payload.decode("utf-8", errors="replace")
        if topic == "availability":
            with self.lock:
                self.state["online"] = (text == "online")
            return
        try:
            data = json.loads(text)
        except json.JSONDecodeError:
            return
        if topic == "telemetry":
            self.on_telemetry(data)
        elif topic == "journal":
            self.on_journal(data)

    def send_command(self, cmd):
        # команда на плату (идет через MQTT и шлюз)
        self.mqtt.publish(self.base + "control", json.dumps(cmd), qos=1)

    # данные с платы
    def on_telemetry(self, d):
        now = time.time()
        with self.lock:
            self.last_telemetry = now
            self.state.update({
                "tempC": d.get("tempC"), "hum": d.get("hum"), "zone": d.get("zone"),
                "door": d.get("door"), "doorSec": d.get("doorSec", 0),
                "alarm": bool(d.get("alarm")), "silenced": bool(d.get("silenced")),
                "lo": d.get("lo"), "hi": d.get("hi"), "online": True,
                "updated": datetime.now().strftime("%H:%M:%S"),
            })
            self.db.execute("INSERT INTO telemetry VALUES (?,?,?,?,?,?,?,?)",
                            (now, d.get("tempC"), d.get("hum"), d.get("zone"), d.get("door"),
                             1 if d.get("alarm") else 0, d.get("lo"), d.get("hi")))
            self.db.commit()
        # раз в 10 сек печатаю состояние в терминал
        if now - self.last_status_log > 10:
            self.last_status_log = now
            door = "открыта %s с" % d.get("doorSec", 0) if d.get("door") == "open" else "закрыта"
            line = "холодильник: %s °C, %s, дверь %s" % (d.get("tempC"), ZONE_RU.get(d.get("zone"), d.get("zone")), door)
            if d.get("alarm"):
                line += ", ТРЕВОГА" + (" (звук выключен)" if d.get("silenced") else "")
            log.info(line)

    def on_journal(self, r):
        if "aid" not in r:
            return
        device = r.get("id", self.cfg["device_id"])
        # ack шлю всегда, даже если событие уже есть - вдруг прошлый ack не дошел
        self.send_command({"cmd": "ack", "boot": r.get("boot"), "aid": r.get("aid")})

        text = event_text(r)
        with self.lock:
            try:
                self.db.execute("INSERT INTO journal VALUES (?,?,?,?,?,?,?,?)",
                                (time.time(), device, r.get("boot"), r.get("aid"), r.get("kind"),
                                 text, r.get("tempC"), json.dumps(r)))
                self.db.commit()
            except sqlite3.IntegrityError:
                return  # такое событие уже сохранено, просто подтвердили
        log.info("событие: %s", text)

        if r.get("kind") in TG_KINDS and self.notify is not None:
            self.notify(self.alert_text(r.get("kind"), text, r.get("tempC")))

    def alert_text(self, kind, text, temp=None):
        msg = "Холодильник %s\n%s %s" % (self.cfg["device_id"], ICON.get(kind, "ℹ️"), text)
        if temp is not None:
            msg += "\nТемпература: %s °C" % temp
        return msg

    # проверка связи
    def watch_link(self):
        # если данных нет дольше offline_after_sec, считаю что плата offline
        while True:
            time.sleep(5)
            with self.lock:
                silent = time.time() - self.last_telemetry
                if self.last_telemetry > 0 and silent > self.cfg["offline_after_sec"]:
                    self.state["online"] = False
                online = self.state["online"]
            if not online and self.last_telemetry > 0:
                if self.link_down_since is None:
                    self.link_down_since = time.time()
                # если связь пропала ненадолго, не пишу, жду минуту
                if not self.link_alert_sent and time.time() - self.link_down_since > 60:
                    self.link_alert_sent = True
                    if self.notify is not None:
                        self.notify(self.alert_text("LINK", "Нет связи с холодильником больше минуты"))
            if online:
                if self.link_alert_sent and self.notify is not None:
                    self.notify(self.alert_text("LINK_OK", "Связь с холодильником восстановлена"))
                self.link_down_since = None
                self.link_alert_sent = False

    # для дашборда и бота
    def snapshot(self):
        with self.lock:
            return dict(self.state)

    def history(self, hours=6, points=300):
        since = time.time() - hours * 3600
        with self.lock:
            rows = self.db.execute(
                "SELECT ts, temp, lo, hi FROM telemetry WHERE ts > ? ORDER BY ts", (since,)).fetchall()
        step = max(1, len(rows) // points)
        out = []
        for i in range(0, len(rows), step):
            ts, temp, lo, hi = rows[i]
            out.append({"t": datetime.fromtimestamp(ts).strftime("%H:%M"), "temp": temp, "lo": lo, "hi": hi})
        return out

    def journal(self, limit=30):
        with self.lock:
            rows = self.db.execute(
                "SELECT ts, kind, text, temp FROM journal ORDER BY ts DESC LIMIT ?", (limit,)).fetchall()
        out = []
        for ts, kind, text, temp in rows:
            out.append({"time": datetime.fromtimestamp(ts).strftime("%H:%M:%S"), "kind": kind,
                        "text": text, "temp": temp})
        return out

    def report(self):
        # отчет за сегодня с 00:00
        start = datetime.now().replace(hour=0, minute=0, second=0, microsecond=0).timestamp()
        with self.lock:
            rows = self.db.execute(
                "SELECT ts, temp, lo, hi FROM telemetry WHERE ts >= ? AND temp IS NOT NULL ORDER BY ts",
                (start,)).fetchall()
            events = self.db.execute(
                "SELECT kind, raw FROM journal WHERE ts >= ?", (start,)).fetchall()

        temps = [r[1] for r in rows]
        rep = {"date": datetime.now().strftime("%d.%m.%Y"), "n": len(temps)}
        if temps:
            rep["min"] = min(temps)
            rep["max"] = max(temps)
            rep["mean"] = sum(temps) / len(temps)
            # MKT по формуле из USP <1150>, dH/R = 10000 K
            s = sum(math.exp(-10000.0 / (t + 273.15)) for t in temps)
            rep["mkt"] = 10000.0 / -math.log(s / len(temps)) - 273.15
            out_sec = 0.0
            for i in range(1, len(rows)):
                ts, temp, lo, hi = rows[i]
                if lo is not None and hi is not None and (temp < lo or temp > hi):
                    out_sec += min(rows[i][0] - rows[i - 1][0], 10)
            rep["out_min"] = out_sec / 60.0

        rep["openings"] = 0
        rep["longest_open"] = 0
        rep["alarms"] = 0
        rep["excursions"] = 0
        for kind, raw in events:
            if kind == "DOOR_OPENED":
                rep["openings"] += 1
            if kind == "DOOR_CLOSED":
                rep["longest_open"] = max(rep["longest_open"], json.loads(raw).get("openSec", 0))
            if kind in ALARM_KINDS:
                rep["alarms"] += 1
            if kind == "TEMP_OK":
                rep["excursions"] += 1
        return rep

    def report_rows(self):
        rep = self.report()

        def f(key):
            if key not in rep:
                return "—"
            return "%.1f" % rep[key]

        return rep["date"], [
            ["Минимум / максимум", f("min") + " / " + f("max") + " °C"],
            ["Средняя", f("mean") + " °C"],
            ["MKT (средняя кинетическая)", f("mkt") + " °C"],
            ["Время вне диапазона", f("out_min") + " мин"],
            ["Подтверждённых отклонений", str(rep["excursions"])],
            ["Открытий двери", str(rep["openings"])],
            ["Самое долгое открытие", str(rep["longest_open"]) + " с"],
            ["Тревог", str(rep["alarms"])],
        ]

    def csv_today(self):
        start = datetime.now().replace(hour=0, minute=0, second=0, microsecond=0).timestamp()
        with self.lock:
            rows = self.db.execute(
                "SELECT ts, temp, hum, zone, door, alarm FROM telemetry WHERE ts >= ? ORDER BY ts",
                (start,)).fetchall()
        lines = ["time,tempC,hum,zone,door,alarm"]
        for ts, temp, hum, zone, door, alarm in rows:
            t = datetime.fromtimestamp(ts).strftime("%Y-%m-%d %H:%M:%S")
            lines.append("%s,%s,%s,%s,%s,%s" % (t, temp, "" if hum is None else hum, zone, door, alarm))
        return "\n".join(lines) + "\n"
