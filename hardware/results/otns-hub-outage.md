# Reconnecting after the hub's Thread router was down (OTNS)

`tools/otns/hub_outage.py`, 5 runs per outage, 4 sleepy sensors per run. SIMULATED: see the
script for its limits. Worst time from when the router's radio came back on, including the
router's restart.

| Outage | Router back as leader | Sensors, firmware settings | Sensors, OpenThread defaults |
|---|---|---|---|
| 5 min | 16 s | 48 s | 250 s |
| 30 min | 16 s | 78 s | 299 s |
| 70 min | 16 s | 66 s | 309 s |

Firmware settings: `firmware/esp_idf/openthread/talos_openthread_config.h` (60 s limit, 5 s jitter).
Limit: 90 s after the router is back as leader. **PASS**
