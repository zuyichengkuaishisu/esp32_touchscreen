# ESP32 Robot Panel

This repo now includes a working starting point for a touchscreen robot call panel.

## Backend

```bash
cd backend
python -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
uvicorn app:app --host 0.0.0.0 --port 8000
```

Environment variables:

- `ROBOT_PANEL_MQTT_HOST`
- `ROBOT_PANEL_MQTT_PORT`
- `ROBOT_PANEL_BACKEND_URL`
- `ROBOT_PANEL_AUTH_TOKEN`

## Firmware

The ESP32 sketch is in `firmware/robot_panel/robot_panel.ino`.

It expects:

- Arduino ESP32 core
- LovyanGFX
- LVGL
- ArduinoJson
- PubSubClient

