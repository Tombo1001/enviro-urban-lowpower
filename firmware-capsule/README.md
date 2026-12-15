# M5Capsule low-power firmware

The same wake cycle as the Enviro Urban firmware in `../firmware`, for an [M5Capsule](https://docs.m5stack.com/en/core/M5Capsule) with an ENV IV unit (SHT40 and BMP280) on its Grove port.

1. The BM8563 RTC's countdown timer powers the board on.
2. The firmware holds the power latch (GPIO46), reads the battery, and starts WiFi.
3. It reads the ENV IV while WiFi associates.
4. It sends one MQTT message, retained, at QoS 1.
5. It releases the latch and the board loses power.

It publishes to `enviro/<NAME>/state` with the Urban's field names, so the dashboard gives the board its own tab without being told about it. It reads `enviro/<NAME>/set` for a new `INTERVAL_MIN`, the way the Urban does.

This is Arduino C++ built with PlatformIO, not MicroPython. A cold boot on battery pays for every millisecond before the radio starts, and the Arduino core gets there sooner.

## What has been tested

One board, an M5Capsule with an ENV IV unit and a 128 GB exFAT card, on Arduino core 2.0.17.

Seen working:

- Both sensors, the RTC and the IMU answer on I2C, and the diag build's RTC timer test passes.
- On battery the board powers off between readings and the RTC switches it back on. Over the first 14 hours it published 51 wakes at a 15 minute interval, every one with `reset_cause: power_on` and `wake: timer`, awake for 4.2 s on average.
- On USB it deep-sleeps and wakes on the ESP32 timer, reporting `reset_cause: deep_sleep`.
- WiFi joins in 1.2 to 1.9 s from the cached channel, on a weak signal of -74 to -89 dBm.
- The card mounts, takes a CSV line and reports its size. One NTP request sets the clock.
- Home Assistant discovery creates the temperature, humidity, pressure, battery and WiFi signal sensors.

Not tested:

- The off-state current. The dashboard's battery estimate uses M5Stack's quoted figure, not a measurement.
- The offline back-off, and whether a wake that misses WiFi still writes its CSV line. Five publishes went missing in those 14 hours and nobody has read the card to check.
- Changing the interval from the dashboard, maintenance mode, and waking with G0 on USB.
- The battery reading on USB. It read 4.35 to 4.88 V with the charger running, so treat USB readings as rough.

## Install

You need [PlatformIO](https://platformio.org/install/cli).

```bash
cd firmware-capsule
cp include/config.example.h include/config.h    # then edit it
pio run -e diag -t upload       # hardware check, stays awake
pio device monitor              # read its report
pio run -e capsule -t upload    # the real firmware
```

**Download mode.** With USB unplugged, hold the **G0** button on the StampS3, plug USB in, then let go. The board shows up as a serial port (USB ID `303A:1001`). You need this for the first flash, and whenever the board is asleep.

## Buttons

| Do this | What happens |
|---|---|
| Press **WAKE** | The board powers on, sends a reading and Home Assistant discovery, and powers off. |
| Hold **WAKE** for 3 s from off | Maintenance mode. The LED goes white, the board stays awake with the serial port up and prints a hardware report every 10 s. Press WAKE again to leave. It leaves by itself after 10 minutes. |
| Press **G0** while on USB | Wakes the board from its USB sleep, with the 30 second reflash window below. |
| Hold **G0**, plug in USB | Download mode. |

## On USB

USB powers the board directly, so releasing the latch doesn't switch it off. The firmware notices it is still running, deep-sleeps, and uses the ESP32's own timer for the next wake. Those wakes report `usb: 1` and `reset_cause: deep_sleep`, and the dashboard leaves them out of the battery estimate.

After a fresh plug-in or a G0 press, the serial port stays up for 30 seconds with the LED dim blue. `pio run -t upload` works in that window with no buttons.

USB also charges the Capsule's 250 mAh cell.

## Hang protection

| Layer | What it does |
|---|---|
| Timeouts | WiFi gets `WIFI_TIMEOUT_S`, the broker connection 4 s, each MQTT reply 5 s. |
| Task watchdog, 8 s | Resets the chip. A reset floats GPIO46. The RTC flag was cleared early in the wake, so nothing holds the latch and the board powers off. |
| Backstop timer | Releases the latch at `MAX_AWAKE_S` whatever the code is doing. |
| Self-reloading RTC timer | The next wake doesn't depend on this one finishing. |
| Stage marker | The next message carries `last_fault` with the stage the previous wake died in. The BM8563 has no spare RAM, so the marker sits in the minute-alarm register with the alarm switched off. |

## Fast WiFi

The firmware keeps the access point's channel and address in flash and passes both to the radio, which then skips the scan. If that access point doesn't answer within 3.5 s it scans, and remembers the one it finds. Each message carries `wifi_ms` and `wifi_fast` so you can see which happened.

A static address (`WIFI_STATIC_IP` in `config.h`) also skips DHCP.

## SD card log

With a microSD card in the slot, every wake appends one line to `/<NAME>.csv`, whether or not the reading reached the broker:

```
time_utc,wake,battery_v,temperature_c,humidity_pct,pressure_hpa,rssi_dbm,awake_ms,sent
```

- `sent` is 1 when the broker acknowledged the reading. Lines with 0 are the ones the dashboard never saw.
- The card can be FAT32 or exFAT, so a 128 GB card works as it comes.
- Timestamps come from the RTC, which is set over NTP the first time WiFi connects and again on every button or power-on wake. Until then the time column is empty.
- Each message carries `sd` (1 or 0) and `sd_log_kb`. Every eighth wake, and every button or power-on wake, also carries `sd_total_mb` and `sd_used_mb`. Counting free space reads the card's whole allocation map, so it isn't done every wake.
- A board without a card sends `sd: 0` with `sd_error`, and carries on.

**With no network.** After three wakes in a row that can't reach WiFi, only every eighth wake tries again. The others read the sensors, write the line and switch off, without the `WIFI_TIMEOUT_S` wait. A button press always tries. The log is not replayed to MQTT when the network comes back. The card is the record for that period.

## MQTT output

`<topic>/state`, retained:

```json
{"fw":"capsule-lp 0.1","reset_cause":"power_on","wake":"timer","battery_v":4.012,
 "temperature":19.42,"humidity":54.1,"pressure":1003.25,"rssi":-58,"wifi_ms":412,
 "wifi_fast":true,"usb":0,"interval_min":15,"pm_every_n":0,"awake_ms":980}
```

The values above show the shape, not a measurement.

- `pm_every_n` is always 0. The board has no particulate sensor, and the dashboard reads 0 as "PM off".
- `awake_ms` counts from the start of the Arduino core, so it misses the bootloader.
- `time` is the RTC's clock in UTC, once it has been set.
- Optional fields: `clock_error`, `last_fault`, `last_error`, `rtc_power_lost`, `rtc_reconfigured`, `rtc_missing`, `sensor_error`, `config_changed`, `config_error`.

Remote settings on `<topic>/set`: `INTERVAL_MIN`, `TEMP_OFFSET`, `VBAT_CAL`, `LOW_BATTERY_V`, `HA_DISCOVERY`. `PM_EVERY_N` is accepted and ignored, because the dashboard sends it to every board.
