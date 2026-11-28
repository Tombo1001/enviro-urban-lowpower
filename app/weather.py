"""Local weather for a board, from Open-Meteo, to chart beside its own readings.

A board's location is a UK postcode (looked up on postcodes.io) or a pair of
coordinates. Neither service needs a key. Hourly values are kept on disk per
location, so the history keeps growing after Open-Meteo's 92 day window has
moved on.
"""
import json
import os
import re
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

FORECAST = "https://api.open-meteo.com/v1/forecast"
HISTORY = "https://historical-forecast-api.open-meteo.com/v1/forecast"
POSTCODES = "https://api.postcodes.io/postcodes/"
FIELDS = ("temperature_2m", "relative_humidity_2m", "precipitation", "surface_pressure")
REFRESH_S = 1800      # Open-Meteo updates hourly
RETRY_S = 300         # after a failed fetch
MAX_PAST_DAYS = 92    # the forecast API's limit
TIMEOUT_S = 10
UA = "enviro-urban-lowpower dashboard"

COORDS = re.compile(r"^\s*(-?\d{1,2}(?:\.\d+)?)\s*[, ]\s*(-?\d{1,3}(?:\.\d+)?)\s*$")
POSTCODE = re.compile(r"^[A-Z]{1,2}\d[A-Z\d]?\s*\d[A-Z]{2}$")


def get_json(url):
    req = urllib.request.Request(url, headers={"User-Agent": UA, "Accept": "application/json"})
    with urllib.request.urlopen(req, timeout=TIMEOUT_S) as r:
        return json.load(r)


def resolve(text):
    """A location setting from what was typed. Raises ValueError with a message for the page."""
    text = (text or "").strip()
    m = COORDS.match(text)
    if m:
        lat, lon = float(m.group(1)), float(m.group(2))
        if not (-90 <= lat <= 90 and -180 <= lon <= 180):
            raise ValueError("latitude must be -90 to 90 and longitude -180 to 180")
        return {"query": text, "lat": round(lat, 4), "lon": round(lon, 4), "label": f"{lat:.4f}, {lon:.4f}"}
    pc = re.sub(r"\s+", " ", text.upper())
    if not POSTCODE.match(pc):
        raise ValueError("enter a UK postcode, or coordinates such as 51.50, -0.14")
    try:
        r = get_json(POSTCODES + urllib.parse.quote(pc.replace(" ", "")))["result"]
    except urllib.error.HTTPError as e:
        if e.code == 404:
            raise ValueError(f"postcodes.io doesn't know {pc}") from None
        raise ValueError(f"couldn't look up {pc}: {e}") from None
    except (OSError, ValueError, KeyError, TypeError) as e:
        raise ValueError(f"couldn't look up {pc}: {e}") from None
    place = r.get("admin_ward") or r.get("admin_district") or ""
    return {"query": r["postcode"], "lat": round(r["latitude"], 4), "lon": round(r["longitude"], 4),
            "label": f"{r['postcode']}, {place}".rstrip(", ")}


def check_location(loc):
    return (isinstance(loc, dict) and isinstance(loc.get("lat"), (int, float))
            and isinstance(loc.get("lon"), (int, float)))


class Weather:
    """Hourly weather per location, fetched at most every half hour."""

    def __init__(self, state_dir, fetch=get_json):
        self.dir = os.path.join(state_dir, "weather")
        self.fetch = fetch
        self.lock = threading.Lock()
        self.mem = {}   # key -> {"hours": {ts: [temp, rh, rain, pressure]}, "fetched", "tried", "error", "history_from"}

    def _key(self, loc):
        return f"{loc['lat']:.4f}_{loc['lon']:.4f}"

    def _load(self, key):
        entry = self.mem.get(key)
        if entry is None:
            entry = {"hours": {}, "fetched": 0.0, "tried": 0.0, "error": None, "history_from": None}
            try:
                with open(os.path.join(self.dir, key + ".json"), encoding="utf-8") as f:
                    saved = json.load(f)
                entry["hours"] = {int(k): v for k, v in saved.get("hours", {}).items()}
                entry["fetched"] = saved.get("fetched", 0.0)
                entry["history_from"] = saved.get("history_from")
            except (OSError, ValueError, AttributeError):
                pass
            self.mem[key] = entry
        return entry

    def _save(self, key, entry):
        os.makedirs(self.dir, exist_ok=True)
        tmp = os.path.join(self.dir, key + ".json.tmp")
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump({"hours": entry["hours"], "fetched": entry["fetched"],
                       "history_from": entry["history_from"]}, f)
        os.replace(tmp, os.path.join(self.dir, key + ".json"))

    def _merge(self, entry, data, now):
        h = data["hourly"]
        for i, ts in enumerate(h["time"]):
            if ts > now:
                break  # a forecast, not something that happened
            row = [h[f][i] for f in FIELDS]
            if any(v is not None for v in row):
                entry["hours"][ts] = row

    def _url(self, base, loc, **extra):
        q = {"latitude": loc["lat"], "longitude": loc["lon"], "hourly": ",".join(FIELDS),
             "timeformat": "unixtime", "timezone": "GMT", **extra}
        return base + "?" + urllib.parse.urlencode(q)

    def _refresh(self, entry, loc, since, now):
        past = min(MAX_PAST_DAYS, int((now - since) // 86400) + 2)
        self._merge(entry, self.fetch(self._url(FORECAST, loc, past_days=past, forecast_days=1)), now)
        # Older than the forecast API keeps: ask the archive once for the gap.
        window = now - (MAX_PAST_DAYS - 1) * 86400
        if since < window and (entry["history_from"] is None or since < entry["history_from"] - 86400):
            day = lambda ts: time.strftime("%Y-%m-%d", time.gmtime(ts))  # noqa: E731
            self._merge(entry, self.fetch(self._url(HISTORY, loc, start_date=day(since), end_date=day(window))), now)
            entry["history_from"] = since

    def get(self, loc, since, now=None):
        """Hourly series from `since` to now, as columns. Never raises for a network fault."""
        now = time.time() if now is None else now
        with self.lock:
            key = self._key(loc)
            entry = self._load(key)
            stale = now - entry["fetched"] >= REFRESH_S
            backfill = since < now - (MAX_PAST_DAYS - 1) * 86400 and entry["history_from"] is None
            if (stale or backfill) and now - entry["tried"] >= RETRY_S:
                entry["tried"] = now
                try:
                    self._refresh(entry, loc, since, now)
                    entry["fetched"], entry["error"] = now, None
                    self._save(key, entry)
                except (OSError, ValueError, KeyError, TypeError, IndexError) as e:
                    entry["error"] = str(e) or e.__class__.__name__
            ts = sorted(t for t in entry["hours"] if t >= since - 3600)
            rows = [entry["hours"][t] for t in ts]
            return {
                "source": "Open-Meteo",
                "fetched": entry["fetched"] or None,
                "error": entry["error"],
                "t": ts,
                "temperature": [r[0] for r in rows],
                "humidity": [r[1] for r in rows],
                "precipitation": [r[2] for r in rows],
                "pressure": [r[3] for r in rows],
            }
