# телеграм бот: кнопки Статус, Отчет, Выключить звук + уведомления о тревогах
# работает через Bot API (long polling), отвечает только юзерам из telegram_users

import json
import logging
import os
import threading
import time

import requests

from monitor import ZONE_RU

log = logging.getLogger("telegram")

BTN_STATUS = "📊 Статус"
BTN_REPORT = "📋 Отчёт"
BTN_SILENCE = "🔕 Выключить звук"

KEYBOARD = {
    "keyboard": [[BTN_STATUS, BTN_REPORT], [BTN_SILENCE]],
    "resize_keyboard": True,
}


class TelegramBot:
    def __init__(self, cfg, monitor, chats_file="chats.json"):
        self.token = cfg.get("telegram_token", "").strip()
        self.users = [u.lower().lstrip("@") for u in cfg.get("telegram_users", [])]
        self.monitor = monitor
        self.chats_file = chats_file
        self.chats = self.load_chats()
        self.lock = threading.Lock()
        self.api = "https://api.telegram.org/bot" + self.token + "/"

    def enabled(self):
        return len(self.token) > 0

    # чаты для уведомлений
    def load_chats(self):
        if not os.path.exists(self.chats_file):
            return []
        with open(self.chats_file) as f:
            return json.load(f)

    def remember_chat(self, chat_id):
        with self.lock:
            if chat_id in self.chats:
                return
            self.chats.append(chat_id)
            with open(self.chats_file, "w") as f:
                json.dump(self.chats, f)

    # отправка
    def send(self, chat_id, text):
        try:
            requests.post(self.api + "sendMessage",
                          json={"chat_id": chat_id, "text": text, "reply_markup": KEYBOARD},
                          timeout=10)
        except requests.RequestException as e:
            # не печатаю текст ошибки, там ссылка с токеном
            log.warning("Telegram: не отправлено (%s)", type(e).__name__)

    def notify_all(self, text):
        # отправка во все чаты, которые писали боту
        with self.lock:
            chats = list(self.chats)
        for chat_id in chats:
            self.send(chat_id, text)

    # кнопки
    def status_text(self):
        s = self.monitor.snapshot()
        if s["tempC"] is None:
            return "Данных от холодильника пока нет. Проверь, что Arduino подключена."
        lines = [
            "🌡 %s °C — %s" % (s["tempC"], ZONE_RU.get(s["zone"], s["zone"])),
            "Диапазон: %s…%s °C" % (s["lo"], s["hi"]),
        ]
        if s["door"] == "open":
            lines.append("Дверь: открыта %s с" % s["doorSec"])
        else:
            lines.append("Дверь: закрыта")
        if s["hum"] is not None:
            lines.append("Влажность: %s %%" % s["hum"])
        if s["alarm"]:
            lines.append("⚠️ ТРЕВОГА" + (" (звук выключен)" if s["silenced"] else ""))
        lines.append("Связь: " + ("online" if s["online"] else "НЕТ СВЯЗИ"))
        lines.append("Обновлено: %s" % s["updated"])
        return "\n".join(lines)

    def report_text(self):
        date, rows = self.monitor.report_rows()
        lines = ["📋 Отчёт за " + date]
        for name, value in rows:
            lines.append(name + ": " + value)
        return "\n".join(lines)

    def handle(self, message):
        chat_id = message["chat"]["id"]
        user = (message.get("from", {}).get("username") or "").lower()
        text = message.get("text", "")

        if user not in self.users:
            self.send(chat_id, "Нет доступа. Этот бот только для персонала.")
            log.info("Telegram: чужой пользователь @%s", user)
            return
        self.remember_chat(chat_id)

        if text.startswith("/start"):
            self.send(chat_id, "Привет! Я слежу за холодильником с лекарствами. Выбери кнопку 👇")
        elif text == BTN_STATUS:
            self.send(chat_id, self.status_text())
        elif text == BTN_REPORT:
            self.send(chat_id, self.report_text())
        elif text == BTN_SILENCE:
            self.monitor.send_command({"cmd": "silence"})
            self.send(chat_id, "🔕 Команда отправлена. Ответ холодильника придёт отдельным сообщением.")
        else:
            self.send(chat_id, "Не понял 🙂 Нажми кнопку внизу.")

    # главный цикл
    def run(self):
        if not self.enabled():
            log.warning("Telegram: токен не задан в config.json — бот выключен")
            return
        log.info("Telegram: бот запущен")
        offset = 0
        while True:
            try:
                r = requests.get(self.api + "getUpdates",
                                 params={"timeout": 25, "offset": offset}, timeout=35)
                data = r.json()
            except (requests.RequestException, ValueError) as e:
                log.warning("Telegram: нет связи (%s)", type(e).__name__)
                time.sleep(5)
                continue
            if not data.get("ok"):
                log.warning("Telegram: ошибка API: %s", data.get("description"))
                time.sleep(5)
                continue
            for upd in data.get("result", []):
                offset = upd["update_id"] + 1
                if "message" in upd:
                    self.handle(upd["message"])
