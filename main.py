# Cold Chain Monitor
# Узбекова Айдана, группа 6, CSS-4009
#
# запуск: python main.py
# запускает сразу все части:
#   шлюз (USB <-> MQTT), монитор (база, ack, отчет),
#   телеграм бот и дашборд на localhost:8080

import json
import logging
import os
import sys
import threading

from gateway import SerialGateway
from monitor import Monitor
from telegram_bot import TelegramBot
from web import create_app

HERE = os.path.dirname(os.path.abspath(__file__))


def load_config():
    path = os.path.join(HERE, "config.json")
    if not os.path.exists(path):
        print("Нет файла config.json. Скопируй config.example.json в config.json и заполни его.")
        sys.exit(1)
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def main():
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(name)-9s %(message)s",
                        datefmt="%H:%M:%S")
    os.chdir(HERE)  # чтобы база и chats.json создавались в папке проекта
    cfg = load_config()

    monitor = Monitor(cfg)
    monitor.start()

    bot = TelegramBot(cfg, monitor)
    monitor.notify = bot.notify_all
    threading.Thread(target=bot.run, daemon=True).start()

    gateway = SerialGateway(cfg)
    threading.Thread(target=gateway.run, daemon=True).start()

    port = cfg.get("web_port", 8080)
    print("Дашборд: http://localhost:%d   (остановить: Ctrl + C)" % port)
    app = create_app(monitor)
    app.run(host="127.0.0.1", port=port, threaded=True, use_reloader=False)


if __name__ == "__main__":
    main()
