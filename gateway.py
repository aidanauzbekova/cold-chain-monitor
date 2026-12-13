# gateway.py - шлюз между ардуино и MQTT
# у UNO нет вайфая, поэтому данные в интернет отправляет ноутбук.
# с платы по USB приходят строки TELEMETRY {...} и JOURNAL {...}, я их кидаю в MQTT,
# а команды из топика control отправляю обратно на плату.
# строки с # в начале это просто лог платы, их только печатаю

import json
import logging
import threading
import time

import serial
import serial.tools.list_ports

from mqtt_util import describe, make_client, start

log = logging.getLogger("gateway")


def find_arduino_port():
    # ищу порт ардуино (на маке /dev/cu.usbmodem..., на винде COM)
    for port in serial.tools.list_ports.comports():
        text = (port.device + " " + (port.description or "")).lower()
        if "usbmodem" in text or "usbserial" in text or "arduino" in text or "ch340" in text:
            return port.device
    return None


class SerialGateway:
    def __init__(self, cfg):
        self.cfg = cfg
        self.base = cfg["topic_prefix"] + "/" + cfg["device_id"] + "/"
        self.port = None
        self.lock = threading.Lock()
        self.last_online_sent = 0.0
        self.last_problem = None  # чтобы одна и та же ошибка не спамила каждые 2 сек

        # свой клиент для шлюза, через last will брокер сам поставит offline если шлюз отвалится
        self.mqtt = make_client(cfg, "gw")
        self.mqtt.will_set(self.base + "availability", "offline", qos=1, retain=True)
        self.mqtt.on_connect = self.on_connect
        self.mqtt.on_message = self.on_command
        self.mqtt.on_connect_fail = self.on_connect_fail

    # MQTT
    def on_connect(self, client, userdata, flags, reason_code, properties):
        log.info("MQTT: подключён к %s", describe(self.cfg))
        client.subscribe(self.base + "control", qos=1)

    def on_connect_fail(self, client, userdata):
        log.warning("MQTT: нет подключения к брокеру %s — проверь интернет%s", describe(self.cfg),
                    " и сертификат TLS" if self.cfg.get("mqtt_tls") else "")

    def on_command(self, client, userdata, msg):
        # пришла команда из MQTT - отправляю ее на плату одной строкой
        text = msg.payload.decode("utf-8", errors="replace").strip()
        if not text.startswith("{"):
            return
        with self.lock:
            if self.port is None:
                log.warning("Arduino не подключена — команда не отправлена: %s", text)
                return
            try:
                self.port.write((text + "\n").encode("utf-8"))
            except serial.SerialException as e:
                log.warning("USB: ошибка записи: %s", e)
                return
        if '"ack"' not in text:
            log.info("-> плата: %s", text)

    # USB
    def open_port(self):
        name = self.cfg["serial_port"]
        if name == "auto":
            name = find_arduino_port()
        if name is None:
            self.problem("USB: Arduino не найдена — подключи кабель")
            return False
        try:
            port = serial.serial_for_url(name, self.cfg["baud"], timeout=1)
        except serial.SerialException:
            self.problem("USB: порт %s занят или недоступен (закрой Arduino IDE / Serial Monitor)" % name)
            return False
        self.last_problem = None
        with self.lock:
            self.port = port
        log.info("USB: Arduino подключена (%s)", name)
        return True

    def problem(self, text):
        if text != self.last_problem:
            self.last_problem = text
            log.warning(text)

    def close_port(self):
        with self.lock:
            if self.port is not None:
                try:
                    self.port.close()
                except serial.SerialException:
                    pass
            self.port = None
        self.mqtt.publish(self.base + "availability", "offline", qos=1, retain=True)

    def handle_line(self, line):
        # обработка одной строки с платы
        line = line.strip()
        if not line:
            return
        if line.startswith("#"):
            log.info("плата: %s", line[1:].strip())
            return
        space = line.find(" ")
        if space < 0:
            return
        kind = line[:space]
        try:
            data = json.loads(line[space + 1:])
        except json.JSONDecodeError:
            log.warning("плохая строка с USB: %s", line)
            return

        if kind == "TELEMETRY":
            self.mqtt.publish(self.base + "telemetry", json.dumps(data), qos=0)
        elif kind == "JOURNAL":
            self.mqtt.publish(self.base + "journal", json.dumps(data), qos=1)
        else:
            return

        # плата отвечает, значит online (шлю не чаще раза в 30 сек)
        now = time.time()
        if now - self.last_online_sent > 30:
            self.last_online_sent = now
            self.mqtt.publish(self.base + "availability", "online", qos=1, retain=True)

    def run(self):
        start(self.mqtt, self.cfg, "gateway")

        while True:
            if self.port is None:
                if not self.open_port():
                    time.sleep(2)
                    continue
            try:
                raw = self.port.readline()
            except (serial.SerialException, OSError) as e:
                log.warning("USB: связь с платой потеряна (%s)", e)
                self.close_port()
                time.sleep(2)
                continue
            if raw:
                self.handle_line(raw.decode("utf-8", errors="replace"))
