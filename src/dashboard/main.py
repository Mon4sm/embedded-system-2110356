import os
import re
from contextlib import asynccontextmanager
from datetime import UTC, datetime, timedelta
from pathlib import Path
from secrets import compare_digest
from typing import Annotated, Literal

import psycopg
from fastapi import Depends, FastAPI, HTTPException, Query, Request, Response
from fastapi.responses import FileResponse, JSONResponse
from fastapi.security import HTTPAuthorizationCredentials, HTTPBasic, HTTPBasicCredentials, HTTPBearer
from fastapi.staticfiles import StaticFiles
from psycopg.rows import dict_row
from pydantic import AwareDatetime, BaseModel, ConfigDict, Field, field_validator, model_validator

from .passwords import password_hash

BASE = Path(__file__).parent
GATEWAY_UPLOAD_INTERVAL_MS = 5000
GATEWAY_OFFLINE_AFTER = timedelta(milliseconds=5 * GATEWAY_UPLOAD_INTERVAL_MS)
OVERRIDE_DURATION = timedelta(minutes=5)
DASHBOARD_HEADERS = {
    "Cache-Control": "no-store",
    "Content-Security-Policy": "default-src 'none'; style-src 'self'; font-src 'self'; "
    "script-src 'self'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'",
    "X-Content-Type-Options": "nosniff",
}


@asynccontextmanager
async def lifespan(app: FastAPI):
    with psycopg.connect(options="-c statement_timeout=120000") as db:
        db.execute("SELECT pg_advisory_xact_lock(761604021)")
        db.execute((BASE / "cluster_telemetry.sql").read_text())
    yield


app = FastAPI(title="Monasm Embedded", docs_url=None, redoc_url=None, openapi_url=None,
              lifespan=lifespan)
app.mount("/static", StaticFiles(directory=BASE / "static"), name="static")
basic_auth = HTTPBasic(realm="Monasm Embedded")
gateway_auth = HTTPBearer(auto_error=False)


DeviceId = Annotated[int, Field(strict=True, ge=0, le=4294967295)]


class NodeReading(BaseModel):
    id: DeviceId
    cls: Literal["normal", "imbalance", "overload", "fan_stall", "closed"] | None = None
    alive: bool | None = Field(default=None, strict=True)
    temperature: float | None = Field(default=None, ge=-1e30, le=1e30)
    vibration: float | None = Field(default=None, ge=0, le=1e30)
    rpm: float | None = Field(default=None, ge=0, le=1e30)
    duty_cycle: int | None = Field(strict=True, ge=0, le=100)

    @model_validator(mode="after")
    def validate_duty_cycle(self):
        if self.duty_cycle is None and self.alive is not False:
            raise ValueError("duty_cycle is required unless the node is offline")
        return self


class Timestamped(BaseModel):
    timestamp: AwareDatetime

    @field_validator("timestamp", mode="before")
    @classmethod
    def require_timestamp_offset(cls, value):
        if not isinstance(value, str) or not re.fullmatch(
            r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}"
            r"(?:\.[0-9]{1,6})?(?:Z|[+-][0-9]{2}:[0-9]{2})",
            value,
        ):
            raise ValueError("use an RFC 3339 timestamp with a timezone")
        return value


class LegacyReading(NodeReading, Timestamped):
    model_config = ConfigDict(extra="forbid")


class Telemetry(Timestamped):
    cluster_id: DeviceId
    node_count: int = Field(strict=True, ge=0, le=128)
    humidity: float | None = Field(default=None, ge=0, le=100)
    room_temperature: float | None = Field(default=None, ge=-1e30, le=1e30)
    voltage: float | None = Field(default=None, ge=0, le=1e30)
    readings: list[NodeReading] = Field(max_length=128)

    @model_validator(mode="after")
    def validate_nodes(self):
        if self.node_count != len(self.readings):
            raise ValueError("node_count must match readings")
        if len({reading.id for reading in self.readings}) != self.node_count:
            raise ValueError("node IDs must be unique within a snapshot")
        return self


class DeviceName(BaseModel):
    name: str = Field(min_length=1, max_length=80)

    @field_validator("name", mode="before")
    @classmethod
    def trim_name(cls, value):
        if isinstance(value, str):
            value = value.strip()
            if any(ord(char) < 32 for char in value):
                raise ValueError("use a name without control characters")
        return value


class FanOverride(BaseModel):
    duty_cycle: int | None = Field(strict=True, ge=0, le=100)


@app.exception_handler(psycopg.OperationalError)
def database_unavailable(request: Request, error: psycopg.OperationalError):
    return JSONResponse({"detail": "Database unavailable"}, status_code=503)


def require_user(credentials: Annotated[HTTPBasicCredentials, Depends(basic_auth)]):
    if 0 < len(credentials.username) <= 50 and 0 < len(credentials.password) <= 256:
        with psycopg.connect() as db:
            user = db.execute(
                "SELECT password, salt FROM users WHERE username = %s",
                (credentials.username,),
            ).fetchone()
        expected, salt = user or ("0" * 64, "0" * 16)
        actual = password_hash(credentials.password, salt)
        if compare_digest(actual, expected) and user is not None:
            return
    raise HTTPException(401, "Invalid dashboard credentials", {
        "WWW-Authenticate": 'Basic realm="Monasm Embedded"',
    })


def require_gateway(credentials: Annotated[HTTPAuthorizationCredentials | None, Depends(gateway_auth)]):
    expected = os.environ.get("EMBEDDED_GATEWAY_TOKEN", "")
    if len(expected) < 32:
        raise HTTPException(503, "Gateway authentication is not configured")
    if credentials is None or not compare_digest(credentials.credentials.encode(), expected.encode()):
        raise HTTPException(403, "Invalid gateway token")


@app.get("/", dependencies=[Depends(require_user)])
def dashboard():
    return FileResponse(BASE / "index.html", media_type="text/html", headers=DASHBOARD_HEADERS)


@app.get("/data", dependencies=[Depends(require_user)])
def read_data(response: Response):
    with psycopg.connect(row_factory=dict_row) as db:
        readings = db.execute(
            """
            SELECT cluster_id, node_id AS id, sampled_at AT TIME ZONE 'UTC' AS timestamp,
                   temperature_c AS temperature, vibration, rpm, duty_cycle_percent AS duty_cycle, cls
            FROM node_readings
            ORDER BY sampled_at DESC, node_id
            LIMIT 20
            """
        ).fetchall()
    for reading in readings:
        reading["timestamp"] = reading["timestamp"].replace(tzinfo=UTC)
    response.headers["Cache-Control"] = "no-store"
    return readings


@app.post("/data", dependencies=[Depends(require_gateway)])
def write_data(reading: Telemetry | LegacyReading, response: Response):
    legacy = isinstance(reading, LegacyReading)
    cluster_id = 1 if legacy else reading.cluster_id
    nodes = [reading] if legacy else reading.readings
    metrics = (None, None, None) if legacy else (
        reading.humidity, reading.room_temperature, reading.voltage
    )
    with psycopg.connect() as db:
        db.execute(
            """
            INSERT INTO clusters (cluster_id, name, last_received_at)
            VALUES (%s, %s, statement_timestamp())
            ON CONFLICT (cluster_id) DO UPDATE
            SET last_received_at = greatest(clusters.last_received_at, EXCLUDED.last_received_at)
            """,
            (cluster_id, f"Cluster {cluster_id}"),
        )
        snapshot = db.execute(
            """
            INSERT INTO cluster_readings
                (cluster_id, sampled_at, humidity, room_temperature_c, voltage)
            VALUES (%s, %s, %s, %s, %s)
            ON CONFLICT DO NOTHING
            """,
            (cluster_id, reading.timestamp, *metrics),
        )
        inserted = snapshot.rowcount == 1
        # Older firmware sends one node per request, even at an identical time.
        if inserted or legacy:
            for node in sorted(nodes, key=lambda node: node.id):
                db.execute(
                    """
                    INSERT INTO nodes (cluster_id, node_id, name, alive, alive_sampled_at)
                    VALUES (%s, %s, %s, %s, %s)
                    ON CONFLICT (cluster_id, node_id) DO UPDATE
                    SET alive = EXCLUDED.alive, alive_sampled_at = EXCLUDED.alive_sampled_at
                    WHERE EXCLUDED.alive IS NOT NULL
                      AND (nodes.alive_sampled_at IS NULL
                           OR EXCLUDED.alive_sampled_at > nodes.alive_sampled_at)
                    """,
                    (cluster_id, node.id, f"Node {node.id}", node.alive,
                     reading.timestamp if node.alive is not None else None),
                )
                result = db.execute(
                    """
                    INSERT INTO node_readings
                        (cluster_id, node_id, sampled_at, temperature_c, vibration, rpm, duty_cycle_percent, cls)
                    VALUES (%s, %s, %s, %s, %s, %s, %s, %s)
                    ON CONFLICT DO NOTHING
                    """,
                    (cluster_id, node.id, reading.timestamp, node.temperature,
                     node.vibration, node.rpm, node.duty_cycle, node.cls),
                )
                inserted = inserted or result.rowcount == 1
        overrides = None if legacy else active_overrides(db, cluster_id)
    response.status_code = 201 if inserted else 200
    result = {"status": "saved" if inserted else "already_saved"}
    if overrides is not None:
        result["overrides"] = overrides
    return result


@app.get("/api/clusters", dependencies=[Depends(require_user)])
def clusters(response: Response):
    with psycopg.connect(row_factory=dict_row) as db:
        clusters = db.execute(
            """
            SELECT c.cluster_id, c.name, r.sampled_at, c.last_received_at AS received_at,
                   r.room_temperature_c, r.humidity, r.voltage
            FROM clusters c
            LEFT JOIN LATERAL (
                SELECT sampled_at, room_temperature_c, humidity, voltage
                FROM cluster_readings WHERE cluster_id = c.cluster_id
                ORDER BY sampled_at DESC LIMIT 1
            ) r ON true
            ORDER BY c.cluster_id
            """
        ).fetchall()
        nodes = db.execute(
            """
            SELECT n.cluster_id, n.node_id, n.name, n.alive, n.alive_sampled_at, r.sampled_at,
                   CASE WHEN n.override_until > statement_timestamp() THEN n.override_duty END AS override_duty,
                   CASE WHEN n.override_until > statement_timestamp() THEN n.override_until END AS override_until,
                   r.temperature_c, r.vibration, r.rpm, r.duty_cycle_percent, r.cls
            FROM nodes n
            LEFT JOIN LATERAL (
                SELECT sampled_at, temperature_c, vibration, rpm, duty_cycle_percent, cls
                FROM node_readings WHERE cluster_id = n.cluster_id AND node_id = n.node_id
                ORDER BY sampled_at DESC LIMIT 1
            ) r ON true
            ORDER BY n.cluster_id, n.node_id
            """
        ).fetchall()
    now = datetime.now(UTC)
    by_cluster = {cluster["cluster_id"]: cluster for cluster in clusters}
    for cluster in clusters:
        received_at = cluster["received_at"]
        cluster["alive"] = received_at is not None and now - received_at <= GATEWAY_OFFLINE_AFTER
        cluster["nodes"] = []
    for node in nodes:
        if node["cluster_id"] in by_cluster:
            by_cluster[node["cluster_id"]]["nodes"].append(node)
    response.headers["Cache-Control"] = "no-store"
    return {"clusters": clusters, "now": now}


@app.get("/api/clusters/{cluster_id}/history", dependencies=[Depends(require_user)])
def temperature_history(cluster_id: int, response: Response,
                        minutes: Annotated[int, Query(ge=5, le=1440)] = 60):
    now = datetime.now(UTC)
    start = now - timedelta(minutes=minutes)
    bucket = timedelta(seconds=max(5, minutes * 60 // 120))
    with psycopg.connect(row_factory=dict_row) as db:
        rows = db.execute(
            """
            SELECT NULL::bigint AS node_id, greatest(%(start)s, date_bin(%(bucket)s, sampled_at, 'epoch'::timestamptz)) AS time,
                   avg(room_temperature_c) AS temperature
            FROM cluster_readings
            WHERE cluster_id = %(id)s AND sampled_at BETWEEN %(start)s AND %(now)s
                  AND room_temperature_c IS NOT NULL
            GROUP BY time
            UNION ALL
            SELECT node_id, greatest(%(start)s, date_bin(%(bucket)s, sampled_at, 'epoch'::timestamptz)) AS time,
                   avg(temperature_c) AS temperature
            FROM node_readings
            WHERE cluster_id = %(id)s AND sampled_at BETWEEN %(start)s AND %(now)s
                  AND temperature_c IS NOT NULL
            GROUP BY node_id, time
            ORDER BY time
            """,
            {"id": cluster_id, "bucket": bucket, "start": start, "now": now},
        ).fetchall()
    response.headers["Cache-Control"] = "no-store"
    return {"start": start, "end": now, "bucket_seconds": bucket.total_seconds(), "points": rows}


@app.patch("/api/clusters/{cluster_id}", dependencies=[Depends(require_user)])
def rename_cluster(cluster_id: int, payload: DeviceName):
    with psycopg.connect() as db:
        if not db.execute(
            "UPDATE clusters SET name = %s WHERE cluster_id = %s",
            (payload.name, cluster_id),
        ).rowcount:
            raise HTTPException(404, "Cluster not found")
    return {"name": payload.name}


@app.patch("/api/clusters/{cluster_id}/nodes/{node_id}", dependencies=[Depends(require_user)])
def rename_node(cluster_id: int, node_id: int, payload: DeviceName):
    with psycopg.connect() as db:
        if not db.execute(
            "UPDATE nodes SET name = %s WHERE cluster_id = %s AND node_id = %s",
            (payload.name, cluster_id, node_id),
        ).rowcount:
            raise HTTPException(404, "Node not found")
    return {"name": payload.name}


@app.put("/api/clusters/{cluster_id}/nodes/{node_id}/override", dependencies=[Depends(require_user)])
def set_fan_override(cluster_id: int, node_id: int, payload: FanOverride):
    with psycopg.connect(row_factory=dict_row) as db:
        node = db.execute(
            """
            SELECT n.alive, c.last_received_at
            FROM clusters c JOIN nodes n USING (cluster_id)
            WHERE c.cluster_id = %s AND n.node_id = %s
            FOR UPDATE OF c, n
            """,
            (cluster_id, node_id),
        ).fetchone()
        if node is None:
            raise HTTPException(404, "Node not found")
        until = None
        if payload.duty_cycle is not None:
            now = datetime.now(UTC)
            received = node["last_received_at"]
            if node["alive"] is not True or received is None or now - received > GATEWAY_OFFLINE_AFTER:
                raise HTTPException(409, "The gateway and node must both be alive")
            until = now + OVERRIDE_DURATION
        db.execute(
            "UPDATE nodes SET override_duty = %s, override_until = %s WHERE cluster_id = %s AND node_id = %s",
            (payload.duty_cycle, until, cluster_id, node_id),
        )
    return {"override_duty": payload.duty_cycle, "override_until": until}


def active_overrides(db, cluster_id: int):
    with db.cursor(row_factory=dict_row) as cursor:
        return cursor.execute(
            """
            SELECT node_id, override_duty AS duty_cycle, override_until AS expires_at,
                   floor(extract(epoch FROM override_until - statement_timestamp()) * 1000)::integer AS remaining_ms
            FROM nodes
            WHERE cluster_id = %s AND alive IS TRUE AND override_duty IS NOT NULL
                  AND override_until > statement_timestamp()
            ORDER BY node_id
            """,
            (cluster_id,),
        ).fetchall()


@app.get("/api/gateways/{cluster_id}/overrides", dependencies=[Depends(require_gateway)])
def gateway_overrides(cluster_id: int, response: Response):
    with psycopg.connect() as db:
        overrides = active_overrides(db, cluster_id)
    response.headers["Cache-Control"] = "no-store"
    return {"overrides": overrides}


@app.get("/health")
def health():
    with psycopg.connect() as db:
        db.execute("SELECT 1 FROM users LIMIT 0")
        db.execute("SELECT 1 FROM cluster_readings LIMIT 0")
        db.execute("SELECT alive FROM nodes LIMIT 0")
        db.execute("SELECT cls FROM node_readings LIMIT 0")
    return {"message": "ok"}
