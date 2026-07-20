from __future__ import annotations

import asyncio
import os
import threading
import time
import uuid
from typing import Dict, List, Literal, Optional
import json

import paho.mqtt.client as mqtt
from fastapi import FastAPI, HTTPException
from pydantic import BaseModel, Field


TaskStatus = Literal["queued", "accepted", "navigating", "arrived", "failed", "canceled"]
TaskMode = Literal["call", "dispatch"]


class TaskPoint(BaseModel):
    id: str
    name: str
    description: str = ""


class PanelRegistration(BaseModel):
    device_id: str = Field(min_length=1)
    station_id: str = Field(min_length=1)
    station_name: str = Field(min_length=1)
    backend_url: str = Field(min_length=1)
    auth_token: str = Field(default="")


class PanelConfig(BaseModel):
    device_id: str
    station_id: str
    station_name: str
    backend_url: str
    auth_token: str = ""
    mqtt_host: str
    mqtt_port: int
    display_name: str
    task_points: List[TaskPoint]


class CreateTaskRequest(BaseModel):
    event_id: str = Field(min_length=1)
    device_id: str = Field(min_length=1)
    station_id: str = Field(min_length=1)
    station_name: str = Field(min_length=1)
    target_point_id: str = Field(min_length=1)
    target_point_name: str = Field(min_length=1)
    mode: TaskMode = "dispatch"
    token: str = ""


class TaskRecord(BaseModel):
    task_id: str
    event_id: str
    device_id: str
    station_id: str
    station_name: str
    target_point_id: str
    target_point_name: str
    mode: TaskMode
    status: TaskStatus
    message: str = ""
    created_at: float
    updated_at: float


def _default_points() -> List[TaskPoint]:
    return [
        TaskPoint(id="charge-dock", name="Charge Dock", description="Return to dock"),
        TaskPoint(id="room-101", name="Room 101", description="Patient room"),
        TaskPoint(id="room-102", name="Room 102", description="Patient room"),
        TaskPoint(id="supply", name="Supply Desk", description="Supplies"),
    ]


def _default_panel_config(device_id: str) -> PanelConfig:
    mqtt_host = os.getenv("ROBOT_PANEL_MQTT_HOST", "127.0.0.1")
    mqtt_port = int(os.getenv("ROBOT_PANEL_MQTT_PORT", "1883"))
    return PanelConfig(
        device_id=device_id,
        station_id="station-a",
        station_name="Front Desk",
        backend_url=os.getenv("ROBOT_PANEL_BACKEND_URL", "http://127.0.0.1:8000"),
        auth_token=os.getenv("ROBOT_PANEL_AUTH_TOKEN", ""),
        mqtt_host=mqtt_host,
        mqtt_port=mqtt_port,
        display_name="Robot Panel",
        task_points=_default_points(),
    )


class BrokerState:
    def __init__(self) -> None:
        self.host = os.getenv("ROBOT_PANEL_MQTT_HOST", "")
        self.port = int(os.getenv("ROBOT_PANEL_MQTT_PORT", "1883"))
        self.client: Optional[mqtt.Client] = None
        self.lock = threading.Lock()
        self.connected = False

    def start(self) -> None:
        if not self.host:
            return

        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        client.on_connect = self._on_connect
        client.on_disconnect = self._on_disconnect
        try:
            client.connect(self.host, self.port, 60)
        except Exception:
            return

        self.client = client
        thread = threading.Thread(target=client.loop_forever, daemon=True)
        thread.start()

    def _on_connect(self, client, userdata, flags, reason_code, properties=None):
        with self.lock:
            self.connected = True

    def _on_disconnect(self, client, userdata, reason_code, properties=None):
        with self.lock:
            self.connected = False

    def publish(self, topic: str, payload: dict) -> None:
        with self.lock:
            client = self.client
            connected = self.connected
        if not client or not connected:
            return
        try:
            client.publish(topic, payload=json.dumps(payload, ensure_ascii=False), qos=1)
        except Exception:
            return


app = FastAPI(title="Robot Panel Backend", version="1.0.0")
broker = BrokerState()
broker.start()

PANEL_CONFIGS: Dict[str, PanelConfig] = {}
TASKS: Dict[str, TaskRecord] = {}
EVENT_INDEX: Dict[str, str] = {}


def _task_topic(device_id: str) -> str:
    return f"robot-panel/{device_id}/commands"


def _event_topic(device_id: str) -> str:
    return f"robot-panel/{device_id}/events"


def _now() -> float:
    return time.time()


def _touch_task(task: TaskRecord, status: TaskStatus, message: str) -> TaskRecord:
    task.status = status
    task.message = message
    task.updated_at = _now()
    TASKS[task.task_id] = task
    return task


def _publish_task_state(task: TaskRecord) -> None:
    payload = {
        "type": "task_status",
        "task_id": task.task_id,
        "event_id": task.event_id,
        "device_id": task.device_id,
        "station_id": task.station_id,
        "target_point_id": task.target_point_id,
        "status": task.status,
        "message": task.message,
        "updated_at": task.updated_at,
    }
    broker.publish(_task_topic(task.device_id), payload)


async def _simulate_task(task_id: str) -> None:
    await asyncio.sleep(1.0)
    task = TASKS.get(task_id)
    if not task or task.status != "queued":
        return
    _touch_task(task, "accepted", "Robot accepted the task")
    _publish_task_state(task)

    await asyncio.sleep(1.5)
    task = TASKS.get(task_id)
    if not task or task.status not in {"accepted", "queued"}:
        return
    _touch_task(task, "navigating", "Robot is en route")
    _publish_task_state(task)

    await asyncio.sleep(2.0)
    task = TASKS.get(task_id)
    if not task or task.status not in {"navigating", "accepted"}:
        return
    if task.target_point_id == "charge-dock":
        _touch_task(task, "arrived", "Robot returned to dock")
    else:
        _touch_task(task, "arrived", "Robot arrived at destination")
    _publish_task_state(task)


@app.get("/health")
def health() -> dict:
    return {"ok": True}


@app.post("/api/panels/register", response_model=PanelConfig)
def register_panel(panel: PanelRegistration) -> PanelConfig:
    current = PANEL_CONFIGS.get(panel.device_id)
    if current is None:
        current = _default_panel_config(panel.device_id)
    current.station_id = panel.station_id
    current.station_name = panel.station_name
    current.backend_url = panel.backend_url
    current.auth_token = panel.auth_token
    PANEL_CONFIGS[panel.device_id] = current
    return current


@app.get("/api/panels/{device_id}/config", response_model=PanelConfig)
def get_panel_config(device_id: str) -> PanelConfig:
    config = PANEL_CONFIGS.get(device_id)
    if config is None:
        config = _default_panel_config(device_id)
        PANEL_CONFIGS[device_id] = config
    return config


@app.post("/api/tasks", response_model=TaskRecord)
async def create_task(request: CreateTaskRequest) -> TaskRecord:
    config = PANEL_CONFIGS.get(request.device_id)
    if config is None:
        config = _default_panel_config(request.device_id)
        PANEL_CONFIGS[request.device_id] = config

    if config.auth_token and request.token != config.auth_token:
        raise HTTPException(status_code=401, detail="invalid token")

    if request.event_id in EVENT_INDEX:
        task_id = EVENT_INDEX[request.event_id]
        return TASKS[task_id]

    task_id = str(uuid.uuid4())
    record = TaskRecord(
        task_id=task_id,
        event_id=request.event_id,
        device_id=request.device_id,
        station_id=request.station_id,
        station_name=request.station_name,
        target_point_id=request.target_point_id,
        target_point_name=request.target_point_name,
        mode=request.mode,
        status="queued",
        message="Task queued",
        created_at=_now(),
        updated_at=_now(),
    )
    TASKS[task_id] = record
    EVENT_INDEX[request.event_id] = task_id

    broker.publish(_event_topic(request.device_id), request.model_dump())
    _publish_task_state(record)
    asyncio.create_task(_simulate_task(task_id))
    return record


@app.get("/api/tasks/{task_id}", response_model=TaskRecord)
def get_task(task_id: str) -> TaskRecord:
    task = TASKS.get(task_id)
    if task is None:
        raise HTTPException(status_code=404, detail="task not found")
    return task


@app.get("/api/tasks", response_model=list[TaskRecord])
def list_tasks(device_id: Optional[str] = None) -> list[TaskRecord]:
    tasks = list(TASKS.values())
    if device_id:
        tasks = [task for task in tasks if task.device_id == device_id]
    tasks.sort(key=lambda task: task.created_at, reverse=True)
    return tasks
