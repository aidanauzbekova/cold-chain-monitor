# настройка MQTT клиента, общая для шлюза и монитора
# если в config.json mqtt_tls = true, подключаюсь по TLS на порт 8883 с проверкой сертификата

import logging
import threading
import time

import certifi
import paho.mqtt.client as mqtt


def make_client(cfg, name):
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2,
                         client_id="coldchain-" + name + "-" + str(int(time.time())))
    if cfg.get("mqtt_tls"):
        # сертификат брокера проверяется через certifi
        # если брокер свой, можно указать свой CA в mqtt_ca_file
        ca_file = cfg.get("mqtt_ca_file") or certifi.where()
        client.tls_set(ca_certs=ca_file)
    return client


def describe(cfg):
    text = "%s:%s" % (cfg["mqtt_host"], cfg["mqtt_port"])
    if cfg.get("mqtt_tls"):
        text += " (TLS, канал зашифрован)"
    else:
        text += " (без шифрования)"
    return text


def start(client, cfg, name):
    # подключение в фоне, если не вышло пробую снова через 5 сек
    # потом paho сам переподключается
    log = logging.getLogger(name)

    def run():
        while True:
            try:
                client.connect(cfg["mqtt_host"], cfg["mqtt_port"], keepalive=30)
                break
            except Exception as e:  # нет интернета, ошибка сертификата и тд
                log.warning("MQTT: нет подключения к брокеру %s (%s), повтор через 5 с",
                            describe(cfg), type(e).__name__)
                time.sleep(5)
        client.loop_start()

    threading.Thread(target=run, daemon=True).start()
