# веб дашборд на flask (localhost:8080)
# показывает состояние, график, журнал и отчет, можно выключить звук и поменять диапазон

import logging

from flask import Flask, Response, jsonify, render_template, request

from monitor import ZONE_RU


def create_app(monitor):
    app = Flask(__name__)
    logging.getLogger("werkzeug").setLevel(logging.WARNING)  # чтобы запросы не засоряли терминал

    @app.route("/")
    def index():
        return render_template("index.html")

    @app.route("/api/state")
    def state():
        s = monitor.snapshot()
        s["zoneRu"] = ZONE_RU.get(s["zone"], s["zone"] or "—")
        date, rows = monitor.report_rows()
        return jsonify({
            "state": s,
            "history": monitor.history(),
            "journal": monitor.journal(),
            "reportDate": date,
            "report": rows,
        })

    @app.route("/api/silence", methods=["POST"])
    def silence():
        monitor.send_command({"cmd": "silence"})
        return jsonify({"ok": True})

    @app.route("/api/range", methods=["POST"])
    def set_range():
        body = request.get_json(silent=True) or {}
        try:
            lo = float(body.get("lo"))
            hi = float(body.get("hi"))
        except (TypeError, ValueError):
            return jsonify({"ok": False, "error": "нужны числа"}), 400
        # плата тоже проверяет диапазон и если что ответит CMD_ERROR
        monitor.send_command({"cmd": "set_range", "lo": lo, "hi": hi})
        return jsonify({"ok": True})

    @app.route("/export.csv")
    def export_csv():
        return Response(monitor.csv_today(), mimetype="text/csv",
                        headers={"Content-Disposition": "attachment; filename=coldchain_today.csv"})

    return app
