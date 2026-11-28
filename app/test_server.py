"""Checks for server.py with MQTT publishing and the web stubbed out: settings,
the on-charge cadence automation, local weather and the firmware hand-out.

Run: python3 app/test_server.py
"""
import json
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
tmp = tempfile.mkdtemp()
os.environ.update(DATA_DIR=tmp, STATE_DIR=tmp, PHOTOS="off", MQTT_SUBSCRIBE="0",
                  FIRMWARE_DIR=os.path.join(HERE, "..", "firmware"))
sys.path.insert(0, HERE)

import provision  # noqa: E402
import server  # noqa: E402
import test_estimate as T  # noqa: E402
import weather  # noqa: E402

sent = []
server.mqtt.publish_retained = lambda topic, payload: sent.append((topic, json.loads(payload)))
fetched = []


def fake_web(url):
    """postcodes.io and Open-Meteo, answering from the URL alone."""
    fetched.append(url)
    if url.startswith(weather.POSTCODES):
        if url.endswith("ZZ11ZZ"):
            raise weather.urllib.error.HTTPError(url, 404, "Not Found", {}, None)
        return {"result": {"postcode": "SW1A 1AA", "latitude": 51.50101, "longitude": -0.141563,
                           "admin_district": "Westminster"}}
    q = dict(weather.urllib.parse.parse_qsl(url.split("?", 1)[1]))
    end = int(server.time.time()) // 3600 * 3600 + 86400
    days = int(q.get("past_days", 3))
    hours = list(range(end - (days + 1) * 86400, end, 3600))
    return {"hourly": {"time": hours, "temperature_2m": [5.0] * len(hours), "relative_humidity_2m": [80] * len(hours),
                       "precipitation": [0.2] * len(hours), "surface_pressure": [1012.0] * len(hours)}}


weather.get_json = fake_web
server.local_weather.fetch = fake_web
BOARD = "enviro-001"


def use(hours, charge=None):
    T.synth(server.DATA_FILE, hours, 15, 4, 0.65, start_soc=60, charge=charge)
    server.store._reset()
    server.cache.clear()


def auto():
    return server.get_summary(BOARD)["settings"]["auto"]


def raises(fn, *args):
    try:
        fn(*args)
    except ValueError:
        return True
    return False


def main():
    # An old flat settings file moves to the one board it was written for.
    with open(server.SETTINGS_FILE, "w") as f:
        json.dump({"charge_ma": 500, "capacity_mah": 1200}, f)
    server.load_settings()
    use(16, charge=(13, 99, 100))
    s = server.get_summary(BOARD)["settings"]
    assert (s["charge_ma"], s["capacity_mah"]) == (500, 1200), s
    assert "legacy" not in server.settings and BOARD in server.settings["devices"]

    # Bad values are refused.
    assert raises(server.save_device_settings, BOARD, {"capacity_mah": 5})
    assert raises(server.save_device_settings, BOARD, {"charge_ma": 250})
    assert raises(server.save_device_settings, BOARD, {"charge_interval_min": 2})
    assert raises(server.send_cadence, BOARD, {"interval_min": 7, "pm_every_n": 4})
    assert raises(server.send_cadence, BOARD, {"interval_min": 15, "pm_every_n": 0})
    server.save_device_settings(BOARD, {"name": "  Garden  "})
    assert server.get_summary(BOARD)["settings"]["name"] == "Garden"

    # A location is looked up once, on save, and a bad one is refused.
    assert server.device_weather(BOARD) == {"location": None}
    assert raises(server.save_device_settings, BOARD, {"location": "not a postcode"})
    assert raises(server.save_device_settings, BOARD, {"location": "ZZ1 1ZZ"})
    assert raises(server.save_device_settings, BOARD, {"location": "95, 10"})
    server.save_device_settings(BOARD, {"location": "sw1a1aa"})
    loc = server.get_summary(BOARD)["settings"]["location"]
    assert loc["label"] == "SW1A 1AA, Westminster" and loc["lat"] == 51.501, loc
    server.save_device_settings(BOARD, {"location": " 51.5, -0.12 "})
    assert server.get_summary(BOARD)["settings"]["location"]["lat"] == 51.5

    # Weather covers the logged span, stops at the present and is cached.
    fetched.clear()
    w = server.device_weather(BOARD)
    first = server.store.devices[BOARD].wakes[0]["t"]
    assert w["location"]["lat"] == 51.5 and w["error"] is None, w
    assert w["t"] and w["t"][0] >= first - 3600 and w["t"][-1] <= server.time.time(), (w["t"][0], first)
    assert set(w["temperature"]) == {5.0} and len(fetched) == 1
    server.device_weather(BOARD)
    assert len(fetched) == 1, "a second request inside half an hour fetches again"
    assert os.listdir(os.path.join(tmp, "weather"))

    # A failed fetch keeps what was cached and says why.
    server.local_weather.mem.clear()   # as after a restart: read back from disk
    assert server.device_weather(BOARD)["t"] == w["t"] and len(fetched) == 1
    for entry in server.local_weather.mem.values():
        entry["fetched"] = 0.0
    server.local_weather.fetch = lambda url: (_ for _ in ()).throw(OSError("offline"))
    w2 = server.device_weather(BOARD)
    assert w2["t"] == w["t"] and w2["error"] == "offline", w2
    server.local_weather.fetch = fake_web

    # A board logged for longer than the forecast API keeps asks the archive once.
    old = weather.Weather(tmp, fetch=fake_web)
    fetched.clear()
    now = server.time.time()
    old.get({"lat": 1.0, "lon": 2.0}, now - 200 * 86400, now)
    old.get({"lat": 1.0, "lon": 2.0}, now - 200 * 86400, now + 3600)
    assert sum(u.startswith(weather.HISTORY) for u in fetched) == 1, fetched

    # Clearing it switches the weather off.
    server.save_device_settings(BOARD, {"location": ""})
    assert server.get_summary(BOARD)["settings"]["location"] is None
    server.save_device_settings(BOARD, {"location": "51.5, -0.12"})

    # Off by default: a charge sends nothing.
    server.auto_step(BOARD)
    assert not sent, sent

    # Switched on: one faster-cadence message, and the old cadence is remembered.
    server.save_device_settings(BOARD, {"charge_interval_min": 5})
    server.auto_step(BOARD)
    server.auto_step(BOARD)
    assert sent == [("enviro/enviro-001/set", {"INTERVAL_MIN": 5, "PM_EVERY_N": 4})], sent
    assert auto()["active"] and auto()["restore"] == {"interval_min": 15, "pm_every_n": 4}

    # A battery cadence saved during the charge is kept for afterwards, not sent.
    payload, deferred = server.send_cadence(BOARD, {"interval_min": 30, "pm_every_n": 4})
    assert deferred and len(sent) == 1 and auto()["restore"]["interval_min"] == 30

    # The charge ends: the remembered cadence goes back, once.
    use(12)
    server.auto_step(BOARD)
    server.auto_step(BOARD)
    assert len(sent) == 2 and sent[-1][1] == {"INTERVAL_MIN": 30, "PM_EVERY_N": 4}, sent
    assert not auto()["active"] and auto()["why"] == "charge ended"

    # Off charge, a cadence change is sent straight away.
    payload, deferred = server.send_cadence(BOARD, {"interval_min": 60, "pm_every_n": 8})
    assert not deferred and sent[-1][1] == {"INTERVAL_MIN": 60, "PM_EVERY_N": 8}

    # Settings survive a restart.
    server.settings.update(defaults={}, devices={})
    server.load_settings()
    assert server.settings["devices"][BOARD]["name"] == "Garden"

    # The overview lists the board and the firmware.
    o = server.overview()
    assert [d["id"] for d in o["devices"]] == [BOARD] and o["devices"][0]["name"] == "Garden"
    json.dumps(o, allow_nan=False)
    fw = o["firmware"]
    assert fw["available"] and fw["version"], fw

    # Only the known firmware files are handed out.
    root = os.environ["FIRMWARE_DIR"]
    assert provision.resolve(root, "main.py") and provision.resolve(root, "lib/umqtt/simple.py")
    for bad in ("../app/server.py", "/etc/passwd", "README.md", "config.py"):
        assert provision.resolve(root, bad) is None, bad
    assert provision.bundle(root)[:2] == b"PK"
    print("ok")


if __name__ == "__main__":
    main()
