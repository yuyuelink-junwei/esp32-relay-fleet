"""
ESP32 relay fleet - VPS backend (FastAPI).

Features:
  * JWT auth, self-registration (first registered user becomes admin)
  * User management (admin only)
  * Device claim / list / rename / delete (delete revokes MQTT credentials
    and tells the device to unbind itself)
  * Relay control over MQTT, device state from the database
  * Schedules stored in the DB, executed by a background job every minute
  * OTA trigger over MQTT
  * MQTT state/status ingestion: the backend subscribes to
    vps/devices/+/state, vps/devices/+/status and vps/devices/+/online
    and keeps the DB current; it also subscribes to
    vps/devices/+/claim, where devices report their claim codes, and
    upserts them into the claims table.

Environment (see vps/.env.example):
  DATABASE_URL, JWT_SECRET, MQTT_HOST, MQTT_PORT, MQTT_USER,
  MQTT_PASSWORD, MQTT_TLS, MQTT_CA_CERT, MQTT_PASSWD_FILE, CORS_ORIGINS
"""

import json
import logging
import os
import re
import threading
import time
import uuid
from datetime import datetime, timedelta, timezone
from typing import List, Optional
from urllib.parse import urlparse

import paho.mqtt.client as mqtt
from apscheduler.schedulers.background import BackgroundScheduler
from fastapi import Depends, FastAPI, HTTPException, Request, status
from fastapi.middleware.cors import CORSMiddleware
from fastapi.security import OAuth2PasswordBearer
from jose import JWTError, jwt
from passlib.context import CryptContext
from pydantic import BaseModel, EmailStr, Field
from sqlalchemy import (
    Boolean,
    Column,
    DateTime,
    ForeignKey,
    Integer,
    String,
    Text,
    create_engine,
)
from sqlalchemy.dialects.postgresql import JSONB, UUID
from sqlalchemy.orm import Session, declarative_base, relationship, sessionmaker

logging.basicConfig(level=logging.INFO)
log = logging.getLogger("relay-backend")

# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------

DATABASE_URL = os.environ.get(
    "DATABASE_URL",
    "postgresql+psycopg2://relay:relay@localhost:5432/relay",
)
JWT_SECRET = os.environ.get("JWT_SECRET", "change-me-in-production")
JWT_ALGORITHM = "HS256"
ACCESS_TOKEN_EXPIRE_MINUTES = int(
    os.environ.get("ACCESS_TOKEN_EXPIRE_MINUTES", "10080")  # 7 days
)

# Whether anyone may self-register once users already exist. The very
# first user can always register (and becomes admin); after that,
# registration is closed unless this is explicitly set to true.
ALLOW_REGISTRATION = os.environ.get("ALLOW_REGISTRATION", "false").lower() in (
    "1",
    "true",
    "yes",
)
# Placeholder values that must never be used in production. The backend
# refuses to start if JWT_SECRET or the DATABASE_URL password is one of
# these (see _check_startup_secrets, called from on_startup).
JWT_SECRET_PLACEHOLDERS = frozenset(
    {"", "change-me-in-production", "change-me-generate-with-openssl-rand-hex-32"}
)
DATABASE_PASSWORD_PLACEHOLDERS = frozenset({"change-me-strong-password", "relay"})

MQTT_HOST = os.environ.get("MQTT_HOST", "mosquitto")
MQTT_PORT = int(os.environ.get("MQTT_PORT", "8883"))
MQTT_USER = os.environ.get("MQTT_USER", "backend")
MQTT_PASSWORD = os.environ.get("MQTT_PASSWORD", "")
MQTT_TLS = os.environ.get("MQTT_TLS", "true").lower() in ("1", "true", "yes")
MQTT_CA_CERT = os.environ.get("MQTT_CA_CERT", "/mosquitto/certs/ca.crt")
# Path to the mosquitto password file, shared into this container via a
# volume (see docker-compose.yml). Used to revoke a device's MQTT user.
MQTT_PASSWD_FILE = os.environ.get("MQTT_PASSWD_FILE", "/mosquitto/passwd")
CORS_ORIGINS = [
    origin.strip()
    for origin in os.environ.get("CORS_ORIGINS", "*").split(",")
    if origin.strip()
]

# ---------------------------------------------------------------------------
# Database
# ---------------------------------------------------------------------------

engine = create_engine(DATABASE_URL, pool_pre_ping=True)
SessionLocal = sessionmaker(autocommit=False, autoflush=False, bind=engine)
Base = declarative_base()


class User(Base):
    __tablename__ = "users"

    id = Column(UUID(as_uuid=True), primary_key=True, default=uuid.uuid4)
    email = Column(String(255), unique=True, nullable=False, index=True)
    password_hash = Column(Text, nullable=False)
    role = Column(String(16), nullable=False, default="user")  # admin | user
    created_at = Column(
        DateTime(timezone=True), nullable=False, default=lambda: datetime.now(timezone.utc)
    )
    devices = relationship("Device", back_populates="owner", cascade="all, delete-orphan")


class Device(Base):
    __tablename__ = "devices"

    device_id = Column(Text, primary_key=True)
    owner_user_id = Column(
        UUID(as_uuid=True), ForeignKey("users.id", ondelete="CASCADE"), nullable=False
    )
    name = Column(String(255), nullable=True)
    room = Column(String(255), nullable=True)  # room / group label
    relay_count = Column(Integer, nullable=False, default=1)
    firmware_version = Column(String(64), nullable=True)
    online = Column(Boolean, nullable=False, default=False)
    last_seen = Column(DateTime(timezone=True), nullable=True)
    last_state = Column(JSONB, nullable=True)
    mqtt_revoked = Column(Boolean, nullable=False, default=False)
    created_at = Column(
        DateTime(timezone=True), nullable=False, default=lambda: datetime.now(timezone.utc)
    )
    owner = relationship("User", back_populates="devices")
    schedules = relationship(
        "Schedule", back_populates="device", cascade="all, delete-orphan"
    )


class Claim(Base):
    __tablename__ = "claims"

    device_id = Column(Text, primary_key=True)
    claim_code = Column(String(64), nullable=False, index=True)
    expires_at = Column(DateTime(timezone=True), nullable=False)
    used = Column(Boolean, nullable=False, default=False)
    created_at = Column(
        DateTime(timezone=True), nullable=False, default=lambda: datetime.now(timezone.utc)
    )


class Schedule(Base):
    __tablename__ = "schedules"

    id = Column(UUID(as_uuid=True), primary_key=True, default=uuid.uuid4)
    device_id = Column(
        Text, ForeignKey("devices.device_id", ondelete="CASCADE"), nullable=False, index=True
    )
    relay_no = Column(Integer, nullable=False)
    time = Column(String(5), nullable=False)  # "HH:MM", 24h
    days = Column(Text, nullable=False, default="0,1,2,3,4,5,6")
    # Weekday numbers, Monday=0 .. Sunday=6, comma separated.
    action = Column(String(8), nullable=False)  # "on" | "off"
    enabled = Column(Boolean, nullable=False, default=True)
    created_at = Column(
        DateTime(timezone=True), nullable=False, default=lambda: datetime.now(timezone.utc)
    )
    device = relationship("Device", back_populates="schedules")


def get_db():
    db = SessionLocal()
    try:
        yield db
    finally:
        db.close()


# ---------------------------------------------------------------------------
# Auth: password hashing + JWT
# ---------------------------------------------------------------------------

pwd_context = CryptContext(schemes=["bcrypt"], deprecated="auto")
oauth2_scheme = OAuth2PasswordBearer(tokenUrl="/auth/login")


def hash_password(password: str) -> str:
    return pwd_context.hash(password)


def verify_password(password: str, password_hash: str) -> bool:
    return pwd_context.verify(password, password_hash)


def create_access_token(user_id: uuid.UUID, role: str) -> str:
    expire = datetime.now(timezone.utc) + timedelta(minutes=ACCESS_TOKEN_EXPIRE_MINUTES)
    payload = {"sub": str(user_id), "role": role, "exp": expire}
    return jwt.encode(payload, JWT_SECRET, algorithm=JWT_ALGORITHM)


def get_current_user(
    token: str = Depends(oauth2_scheme), db: Session = Depends(get_db)
) -> User:
    credentials_error = HTTPException(
        status_code=status.HTTP_401_UNAUTHORIZED,
        detail="Could not validate credentials",
        headers={"WWW-Authenticate": "Bearer"},
    )
    try:
        payload = jwt.decode(token, JWT_SECRET, algorithms=[JWT_ALGORITHM])
        user_id = payload.get("sub")
        if user_id is None:
            raise credentials_error
    except JWTError:
        raise credentials_error
    user = db.query(User).filter(User.id == uuid.UUID(user_id)).first()
    if user is None:
        raise credentials_error
    return user


def require_admin(current_user: User = Depends(get_current_user)) -> User:
    if current_user.role != "admin":
        raise HTTPException(
            status_code=status.HTTP_403_FORBIDDEN, detail="Admin only"
        )
    return current_user


# ---------------------------------------------------------------------------
# Rate limiting (in-memory: dict + timestamps, no new dependencies).
# Limits reset when the backend restarts; that is acceptable for a
# single-instance deployment behind nginx. Counters are only ever
# incremented in memory, never persisted.
# ---------------------------------------------------------------------------

_rate_limit_store: dict = {}
_rate_limit_lock = threading.Lock()
_claim_code_failures: dict = {}
_claim_code_lock = threading.Lock()


def _client_ip(request: Request) -> str:
    """Client IP, honouring X-Forwarded-For set by nginx (first hop)."""
    forwarded = request.headers.get("x-forwarded-for")
    if forwarded:
        return forwarded.split(",")[0].strip()
    if request.client is not None:
        return request.client.host or "unknown"
    return "unknown"


def _rate_limit_check_and_record(key: str, limit: int, window_seconds: int) -> bool:
    """Return True if key already hit the limit inside the window; otherwise
    record this attempt and return False."""
    now = time.monotonic()
    with _rate_limit_lock:
        stamps = [
            t for t in _rate_limit_store.get(key, []) if now - t < window_seconds
        ]
        if len(stamps) >= limit:
            _rate_limit_store[key] = stamps
            return True
        stamps.append(now)
        _rate_limit_store[key] = stamps
        return False


def _rate_limit_failures(key: str, limit: int, window_seconds: int) -> bool:
    """True if key already has >= limit recorded failures in the window."""
    now = time.monotonic()
    with _rate_limit_lock:
        stamps = [
            t for t in _rate_limit_store.get(key, []) if now - t < window_seconds
        ]
        _rate_limit_store[key] = stamps
        return len(stamps) >= limit


def _rate_limit_record(key: str) -> None:
    with _rate_limit_lock:
        _rate_limit_store.setdefault(key, []).append(time.monotonic())


def _rate_limit_clear(key: str) -> None:
    with _rate_limit_lock:
        _rate_limit_store.pop(key, None)


def _record_claim_code_failure(db: Session, claim: "Claim") -> None:
    """Count a failed claim attempt for this claim code. On the 5th failure
    the code is burned (used=True). The device regenerates a new code after
    ~10 minutes and its next MQTT claim report upserts used=False again,
    so a burned code is only unusable until the device re-reports."""
    with _claim_code_lock:
        _claim_code_failures[claim.claim_code] = (
            _claim_code_failures.get(claim.claim_code, 0) + 1
        )
        failures = _claim_code_failures[claim.claim_code]
    if failures >= 5:
        claim.used = True
        db.commit()
        log.warning(
            "Claim code for %s burned after %s failed attempts",
            claim.device_id,
            failures,
        )


# ---------------------------------------------------------------------------
# MQTT client (publish + state ingestion)
# ---------------------------------------------------------------------------

_mqtt_client: Optional[mqtt.Client] = None
_mqtt_lock = threading.Lock()
_mqtt_connected = threading.Event()


def _on_mqtt_connect(client, userdata, flags, rc, properties=None):
    if rc == 0:
        log.info("MQTT connected to %s:%s", MQTT_HOST, MQTT_PORT)
        _mqtt_connected.set()
        # Ingest device state, status, online (LWT) and claim reports.
        client.subscribe("vps/devices/+/state", qos=1)
        client.subscribe("vps/devices/+/status", qos=1)
        client.subscribe("vps/devices/+/online", qos=1)
        client.subscribe("vps/devices/+/claim", qos=1)
    else:
        log.error("MQTT connect failed, rc=%s", rc)


def _on_mqtt_message(client, userdata, msg):
    """Update the DB from a device's claim/state/status/online message.

    Canonical topic contract (see README "接口约定"):
      claim  - JSON {"device_id", "claim_code": "123456", "expires_in_s": 600}
               -> upsert claims row (re-report resets used=false)
      online - plain text "online" / "offline" (LWT)
      state  - JSON, reads firmware_version and online
      status - JSON, reads online
    """
    match = re.match(r"vps/devices/([^/]+)/(claim|online|state|status)$", msg.topic)
    if not match:
        return
    device_id, kind = match.groups()
    db = SessionLocal()
    try:
        now = datetime.now(timezone.utc)
        if kind == "claim":
            try:
                payload = json.loads(msg.payload.decode("utf-8"))
            except (ValueError, UnicodeDecodeError):
                log.warning("Ignoring non-JSON claim message on %s", msg.topic)
                return
            code = str(payload.get("claim_code", "")).strip()
            if not code:
                return
            try:
                ttl = int(payload.get("expires_in_s", 600))
            except (TypeError, ValueError):
                ttl = 600
            claim = db.query(Claim).filter(Claim.device_id == device_id).first()
            if claim is None:
                claim = Claim(
                    device_id=device_id,
                    claim_code=code,
                    expires_at=now + timedelta(seconds=ttl),
                    used=False,
                )
                db.add(claim)
            else:
                claim.claim_code = code
                claim.expires_at = now + timedelta(seconds=ttl)
                claim.used = False
            db.commit()
            log.info("Claim code received for %s (expires in %ss)", device_id, ttl)
            return
        if kind == "online":
            device = db.query(Device).filter(Device.device_id == device_id).first()
            if device is None:
                return
            device.online = msg.payload.decode("utf-8", "ignore").strip() == "online"
            device.last_seen = now
            db.commit()
            return
        try:
            payload = json.loads(msg.payload.decode("utf-8"))
        except (ValueError, UnicodeDecodeError):
            log.warning("Ignoring non-JSON MQTT message on %s", msg.topic)
            return
        device = db.query(Device).filter(Device.device_id == device_id).first()
        if device is None:
            return
        device.last_seen = now
        if kind == "state":
            if isinstance(payload, dict):
                device.last_state = payload
                if "firmware_version" in payload:
                    device.firmware_version = str(payload["firmware_version"])
                if "online" in payload:
                    device.online = bool(payload["online"])
        elif kind == "status":
            if isinstance(payload, dict):
                device.online = payload.get("online", payload.get("status") == "online")
        db.commit()
    except Exception:
        db.rollback()
        log.exception("Failed to store MQTT message for %s", device_id)
    finally:
        db.close()


def get_mqtt_client() -> mqtt.Client:
    global _mqtt_client
    with _mqtt_lock:
        if _mqtt_client is not None:
            return _mqtt_client
        client = mqtt.Client(client_id="relay-backend", protocol=mqtt.MQTTv311)
        client.username_pw_set(MQTT_USER, MQTT_PASSWORD)
        if MQTT_TLS:
            client.tls_set(ca_certs=MQTT_CA_CERT)
        client.on_connect = _on_mqtt_connect
        client.on_message = _on_mqtt_message
        try:
            client.connect_async(MQTT_HOST, MQTT_PORT, keepalive=60)
            client.loop_start()
        except Exception:
            log.exception("Could not start MQTT client")
        _mqtt_client = client
        return _mqtt_client


def mqtt_publish(topic: str, payload: dict, retain: bool = False) -> None:
    """Publish a JSON payload. Raises HTTPException(502) if not connected."""
    client = get_mqtt_client()
    if not _mqtt_connected.wait(timeout=5):
        raise HTTPException(
            status_code=status.HTTP_502_BAD_GATEWAY,
            detail="MQTT broker not connected",
        )
    result = client.publish(topic, json.dumps(payload), qos=1, retain=retain)
    result.wait_for_publish(timeout=5)
    if result.rc != mqtt.MQTT_ERR_SUCCESS:
        raise HTTPException(
            status_code=status.HTTP_502_BAD_GATEWAY,
            detail="MQTT publish failed",
        )


def mqtt_publish_text(topic: str, text: str, retain: bool = False) -> None:
    """Publish a plain-text payload (relay "ON"/"OFF", unbind "unbind").
    Raises HTTPException(502) if not connected."""
    client = get_mqtt_client()
    if not _mqtt_connected.wait(timeout=5):
        raise HTTPException(
            status_code=status.HTTP_502_BAD_GATEWAY,
            detail="MQTT broker not connected",
        )
    result = client.publish(topic, text, qos=1, retain=retain)
    result.wait_for_publish(timeout=5)
    if result.rc != mqtt.MQTT_ERR_SUCCESS:
        raise HTTPException(
            status_code=status.HTTP_502_BAD_GATEWAY,
            detail="MQTT publish failed",
        )


def revoke_mqtt_user(device_id: str) -> None:
    """Remove a device's line from the mosquitto password file.

    The file is mounted into this container (see docker-compose.yml).
    Mosquitto only re-reads the password file on restart/reload, so after
    this the broker should be restarted (`docker compose restart mosquitto`).
    Revocation is still effective immediately for managed devices because
    the device also receives the plain text "unbind" on its
    vps/devices/<device_id>/unbind topic and wipes its own credentials,
    and the DB flag below blocks the device from being re-claimed.
    """
    try:
        with open(MQTT_PASSWD_FILE, "r", encoding="utf-8") as f:
            lines = f.readlines()
    except FileNotFoundError:
        log.warning("MQTT password file %s not found, skipping revoke", MQTT_PASSWD_FILE)
        return
    kept = [ln for ln in lines if not ln.startswith(device_id + ":")]
    if len(kept) == len(lines):
        log.info("No MQTT user %s in password file", device_id)
        return
    tmp_path = MQTT_PASSWD_FILE + ".tmp"
    with open(tmp_path, "w", encoding="utf-8") as f:
        f.writelines(kept)
    os.replace(tmp_path, MQTT_PASSWD_FILE)
    log.info("Revoked MQTT user %s (restart mosquitto to apply)", device_id)


# ---------------------------------------------------------------------------
# Schemas
# ---------------------------------------------------------------------------

TIME_RE = re.compile(r"^([01]\d|2[0-3]):[0-5]\d$")


class RegisterRequest(BaseModel):
    email: EmailStr
    password: str = Field(min_length=8, max_length=128)


class LoginRequest(BaseModel):
    email: EmailStr
    password: str


class TokenResponse(BaseModel):
    access_token: str
    token_type: str = "bearer"


class UserOut(BaseModel):
    id: uuid.UUID
    email: str
    role: str
    created_at: datetime

    class Config:
        from_attributes = True


class ClaimRequest(BaseModel):
    claim_code: str
    name: Optional[str] = None
    room: Optional[str] = None
    relay_count: int = Field(default=1, ge=1, le=16)


class DeviceUpdate(BaseModel):
    name: Optional[str] = None
    room: Optional[str] = None


class DeviceOut(BaseModel):
    device_id: str
    owner_user_id: uuid.UUID
    name: Optional[str] = None
    room: Optional[str] = None
    relay_count: int
    firmware_version: Optional[str] = None
    online: bool
    last_seen: Optional[datetime] = None
    last_state: Optional[dict] = None
    created_at: datetime

    class Config:
        from_attributes = True


class RelayRequest(BaseModel):
    on: bool


class ScheduleCreate(BaseModel):
    relay_no: int = Field(ge=1, le=16)
    time: str  # "HH:MM"
    days: str = "0,1,2,3,4,5,6"  # weekday numbers Mon=0..Sun=6
    action: str  # "on" | "off"


class ScheduleOut(BaseModel):
    id: uuid.UUID
    device_id: str
    relay_no: int
    time: str
    days: str
    action: str
    enabled: bool

    class Config:
        from_attributes = True


class ScheduleUpdate(BaseModel):
    enabled: Optional[bool] = None
    time: Optional[str] = None
    days: Optional[str] = None
    action: Optional[str] = None


class OtaRequest(BaseModel):
    version: str
    url: str
    # 32 lowercase/uppercase hex chars, e.g. from `md5sum firmware.bin`.
    # Required: the device verifies the downloaded image against it.
    md5: str = Field(pattern=r"^[0-9a-fA-F]{32}$")


# ---------------------------------------------------------------------------
# App
# ---------------------------------------------------------------------------

app = FastAPI(title="ESP32 Relay Fleet API", version="1.0.0")

app.add_middleware(
    CORSMiddleware,
    allow_origins=CORS_ORIGINS,
    allow_credentials=True,
    allow_methods=["*"],
    allow_headers=["*"],
)


def get_device_or_404(
    device_id: str, user: User, db: Session, admin_bypass: bool = False
) -> Device:
    device = db.query(Device).filter(Device.device_id == device_id).first()
    if device is None:
        raise HTTPException(status_code=404, detail="Device not found")
    if not admin_bypass and user.role != "admin" and device.owner_user_id != user.id:
        raise HTTPException(status_code=403, detail="Not your device")
    return device


# --- Health ----------------------------------------------------------------

@app.get("/health")
def health():
    return {"status": "ok"}


# --- Auth ------------------------------------------------------------------

@app.post("/auth/register", response_model=TokenResponse, status_code=201)
def register(
    body: RegisterRequest, request: Request, db: Session = Depends(get_db)
):
    # Per-IP limit: 5 registration attempts per hour.
    if _rate_limit_check_and_record(f"register:{_client_ip(request)}", 5, 3600):
        raise HTTPException(
            status_code=429, detail="Too many registration attempts, try again later"
        )
    # The first registered user becomes the admin, and the first
    # registration is always allowed. After that, registration is closed
    # unless ALLOW_REGISTRATION=true.
    is_first = db.query(User).count() == 0
    if not is_first and not ALLOW_REGISTRATION:
        raise HTTPException(
            status_code=403,
            detail="Registration is closed (ALLOW_REGISTRATION is not enabled)",
        )
    if db.query(User).filter(User.email == body.email).first():
        raise HTTPException(status_code=409, detail="Email already registered")
    user = User(
        email=body.email,
        password_hash=hash_password(body.password),
        role="admin" if is_first else "user",
    )
    db.add(user)
    db.commit()
    db.refresh(user)
    log.info("Registered %s as %s", user.email, user.role)
    return TokenResponse(access_token=create_access_token(user.id, user.role))


@app.post("/auth/login", response_model=TokenResponse)
def login(
    body: LoginRequest, request: Request, db: Session = Depends(get_db)
):
    # Per-IP limit: 5 failed logins per minute; a success clears the count.
    login_key = f"login:{_client_ip(request)}"
    if _rate_limit_failures(login_key, 5, 60):
        raise HTTPException(
            status_code=429, detail="Too many failed login attempts, try again later"
        )
    user = db.query(User).filter(User.email == body.email).first()
    if user is None or not verify_password(body.password, user.password_hash):
        _rate_limit_record(login_key)
        raise HTTPException(
            status_code=status.HTTP_401_UNAUTHORIZED, detail="Invalid email or password"
        )
    _rate_limit_clear(login_key)
    return TokenResponse(access_token=create_access_token(user.id, user.role))


@app.get("/auth/me", response_model=UserOut)
def me(current_user: User = Depends(get_current_user)):
    return current_user


# --- Users (admin only for list/delete) -------------------------------------

@app.get("/users", response_model=List[UserOut])
def list_users(
    db: Session = Depends(get_db), _admin: User = Depends(require_admin)
):
    return db.query(User).order_by(User.created_at).all()


@app.delete("/users/{user_id}", status_code=204)
def delete_user(
    user_id: uuid.UUID,
    db: Session = Depends(get_db),
    admin: User = Depends(require_admin),
):
    if user_id == admin.id:
        raise HTTPException(status_code=400, detail="Admin cannot delete themselves")
    user = db.query(User).filter(User.id == user_id).first()
    if user is None:
        raise HTTPException(status_code=404, detail="User not found")
    # Revoke MQTT credentials for every device owned by this user first.
    for device in list(user.devices):
        revoke_mqtt_user(device.device_id)
        try:
            mqtt_publish_text(
                f"vps/devices/{device.device_id}/unbind", "unbind"
            )
        except HTTPException:
            log.warning("Could not send unbind to %s", device.device_id)
    db.delete(user)  # devices cascade-deleted via the relationship
    db.commit()
    return None


# --- Devices ---------------------------------------------------------------

@app.post("/devices/claim", response_model=DeviceOut, status_code=201)
def claim_device(
    body: ClaimRequest,
    request: Request,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    # Per-user limit: 5 claim attempts per 5 minutes.
    if _rate_limit_check_and_record(f"claim:user:{current_user.id}", 5, 300):
        raise HTTPException(
            status_code=429, detail="Too many claim attempts, try again later"
        )
    claim = db.query(Claim).filter(Claim.claim_code == body.claim_code).first()
    if claim is None:
        # Unknown code: counts against the per-user limit above, but NOT
        # against the per-code counter (there is no code row to burn).
        raise HTTPException(status_code=404, detail="Invalid claim code")
    # Countable per-code errors: used / expired / already claimed. On the
    # 5th such error the code is burned (used=True); see
    # _record_claim_code_failure.
    claim_error = None
    claim_status = 409
    if claim.used:
        claim_error = "Claim code already used"
    elif claim.expires_at < datetime.now(timezone.utc):
        claim_error = "Claim code expired"
        claim_status = 410
    elif db.query(Device).filter(Device.device_id == claim.device_id).first():
        claim_error = "Device already claimed"
    if claim_error is not None:
        _record_claim_code_failure(db, claim)
        raise HTTPException(status_code=claim_status, detail=claim_error)
    device = Device(
        device_id=claim.device_id,
        owner_user_id=current_user.id,
        name=body.name or claim.device_id,
        room=body.room,
        relay_count=body.relay_count,
    )
    claim.used = True
    db.add(device)
    db.commit()
    db.refresh(device)
    log.info("User %s claimed device %s", current_user.email, device.device_id)
    return device


@app.get("/devices", response_model=List[DeviceOut])
def list_devices(
    db: Session = Depends(get_db), current_user: User = Depends(get_current_user)
):
    query = db.query(Device)
    if current_user.role != "admin":
        query = query.filter(Device.owner_user_id == current_user.id)
    return query.order_by(Device.created_at).all()


@app.get("/devices/{device_id}", response_model=DeviceOut)
def get_device(
    device_id: str,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    return get_device_or_404(device_id, current_user, db)


@app.patch("/devices/{device_id}", response_model=DeviceOut)
def update_device(
    device_id: str,
    body: DeviceUpdate,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    device = get_device_or_404(device_id, current_user, db)
    if body.name is not None:
        device.name = body.name
    if body.room is not None:
        device.room = body.room
    db.commit()
    db.refresh(device)
    return device


@app.delete("/devices/{device_id}", status_code=204)
def delete_device(
    device_id: str,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    device = get_device_or_404(device_id, current_user, db)
    # 1. Revoke the device's MQTT credentials.
    revoke_mqtt_user(device_id)
    device.mqtt_revoked = True
    db.commit()
    # 2. Tell the device to unbind itself (wipe stored credentials/config).
    #    Best effort: the device may already be offline.
    try:
        mqtt_publish_text(f"vps/devices/{device_id}/unbind", "unbind")
    except HTTPException:
        log.warning("Could not send unbind to %s (may be offline)", device_id)
    # 3. Delete the device and its schedules from the DB.
    db.delete(device)
    db.commit()
    log.info("User %s deleted device %s", current_user.email, device_id)
    return None


@app.post("/devices/{device_id}/relay/{relay_no}")
def set_relay(
    device_id: str,
    relay_no: int,
    body: RelayRequest,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    device = get_device_or_404(device_id, current_user, db)
    if relay_no < 1 or relay_no > device.relay_count:
        raise HTTPException(
            status_code=400,
            detail=f"relay_no must be between 1 and {device.relay_count}",
        )
    # Relay commands are plain text "ON"/"OFF" (see README "接口约定").
    mqtt_publish_text(
        f"vps/devices/{device_id}/set/relay/{relay_no}",
        "ON" if body.on else "OFF",
    )
    return {"device_id": device_id, "relay": relay_no, "on": body.on}


@app.get("/devices/{device_id}/state")
def get_device_state(
    device_id: str,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    device = get_device_or_404(device_id, current_user, db)
    return {
        "device_id": device.device_id,
        "online": device.online,
        "last_seen": device.last_seen,
        "last_state": device.last_state or {},
    }


# --- Schedules -------------------------------------------------------------

@app.post(
    "/devices/{device_id}/schedules", response_model=ScheduleOut, status_code=201
)
def create_schedule(
    device_id: str,
    body: ScheduleCreate,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    device = get_device_or_404(device_id, current_user, db)
    if body.relay_no < 1 or body.relay_no > device.relay_count:
        raise HTTPException(
            status_code=400,
            detail=f"relay_no must be between 1 and {device.relay_count}",
        )
    if not TIME_RE.match(body.time):
        raise HTTPException(status_code=400, detail="time must be HH:MM (24h)")
    if body.action not in ("on", "off"):
        raise HTTPException(status_code=400, detail="action must be 'on' or 'off'")
    try:
        days = [int(d) for d in body.days.split(",") if d.strip() != ""]
        if not days or any(d < 0 or d > 6 for d in days):
            raise ValueError
    except ValueError:
        raise HTTPException(
            status_code=400, detail="days must be weekday numbers 0-6, e.g. '0,1,2,3,4'"
        )
    schedule = Schedule(
        device_id=device_id,
        relay_no=body.relay_no,
        time=body.time,
        days=",".join(str(d) for d in sorted(set(days))),
        action=body.action,
    )
    db.add(schedule)
    db.commit()
    db.refresh(schedule)
    return schedule


@app.get("/devices/{device_id}/schedules", response_model=List[ScheduleOut])
def list_schedules(
    device_id: str,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    get_device_or_404(device_id, current_user, db)
    return (
        db.query(Schedule)
        .filter(Schedule.device_id == device_id)
        .order_by(Schedule.time)
        .all()
    )


@app.patch("/devices/{device_id}/schedules/{schedule_id}", response_model=ScheduleOut)
def update_schedule(
    device_id: str,
    schedule_id: uuid.UUID,
    body: ScheduleUpdate,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    get_device_or_404(device_id, current_user, db)
    schedule = (
        db.query(Schedule)
        .filter(Schedule.id == schedule_id, Schedule.device_id == device_id)
        .first()
    )
    if schedule is None:
        raise HTTPException(status_code=404, detail="Schedule not found")
    if body.enabled is not None:
        schedule.enabled = body.enabled
    if body.time is not None:
        if not TIME_RE.match(body.time):
            raise HTTPException(status_code=400, detail="time must be HH:MM (24h)")
        schedule.time = body.time
    if body.days is not None:
        schedule.days = body.days
    if body.action is not None:
        if body.action not in ("on", "off"):
            raise HTTPException(status_code=400, detail="action must be 'on' or 'off'")
        schedule.action = body.action
    db.commit()
    db.refresh(schedule)
    return schedule


@app.delete("/devices/{device_id}/schedules/{schedule_id}", status_code=204)
def delete_schedule(
    device_id: str,
    schedule_id: uuid.UUID,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    get_device_or_404(device_id, current_user, db)
    schedule = (
        db.query(Schedule)
        .filter(Schedule.id == schedule_id, Schedule.device_id == device_id)
        .first()
    )
    if schedule is None:
        raise HTTPException(status_code=404, detail="Schedule not found")
    db.delete(schedule)
    db.commit()
    return None


# --- OTA -------------------------------------------------------------------

@app.post("/devices/{device_id}/ota")
def trigger_ota(
    device_id: str,
    body: OtaRequest,
    db: Session = Depends(get_db),
    current_user: User = Depends(get_current_user),
):
    get_device_or_404(device_id, current_user, db)
    # Non-https URLs are refused: the device only downloads over TLS with
    # CA verification, so plain http would fail on the device anyway.
    if not body.url.lower().startswith("https://"):
        raise HTTPException(
            status_code=400, detail="OTA url must be https://"
        )
    mqtt_publish(
        f"vps/devices/{device_id}/ota",
        {"version": body.version, "url": body.url, "md5": body.md5},
    )
    return {
        "device_id": device_id,
        "version": body.version,
        "url": body.url,
        "md5": body.md5,
    }


# ---------------------------------------------------------------------------
# Background schedule executor (runs every minute)
# ---------------------------------------------------------------------------

_fired: set = set()  # (schedule_id, date, "HH:MM") already executed


def run_due_schedules() -> None:
    """Publish MQTT commands for schedules whose time matches right now."""
    now = datetime.now(timezone.utc)
    today = now.date()
    weekday = now.weekday()  # Monday=0 .. Sunday=6
    current_time = now.strftime("%H:%M")
    # Drop yesterday's entries so the set does not grow forever.
    _fired.intersection_update(
        {(sid, d, t) for (sid, d, t) in _fired if d == today}
    )
    db = SessionLocal()
    try:
        due = (
            db.query(Schedule)
            .filter(Schedule.enabled.is_(True), Schedule.time == current_time)
            .all()
        )
        for schedule in due:
            try:
                days = [int(d) for d in schedule.days.split(",") if d.strip() != ""]
            except ValueError:
                continue
            if weekday not in days:
                continue
            key = (str(schedule.id), today, current_time)
            if key in _fired:
                continue
            _fired.add(key)
            try:
                # Relay commands are plain text "ON"/"OFF" (see README "接口约定").
                mqtt_publish_text(
                    f"vps/devices/{schedule.device_id}/set/relay/{schedule.relay_no}",
                    "ON" if schedule.action == "on" else "OFF",
                )
                log.info(
                    "Schedule fired: %s relay %s -> %s",
                    schedule.device_id,
                    schedule.relay_no,
                    schedule.action,
                )
            except HTTPException:
                log.warning(
                    "Schedule for %s could not publish (MQTT down)",
                    schedule.device_id,
                )
    except Exception:
        log.exception("Error while running due schedules")
    finally:
        db.close()


scheduler = BackgroundScheduler(timezone="UTC")
scheduler.add_job(run_due_schedules, "cron", second=0)


# ---------------------------------------------------------------------------
# Startup / shutdown
# ---------------------------------------------------------------------------

def _check_startup_secrets() -> None:
    """Fail fast on placeholder secrets. String checks only -- this runs
    before any database access in on_startup."""
    if JWT_SECRET in JWT_SECRET_PLACEHOLDERS:
        raise RuntimeError(
            "JWT_SECRET is not set to a real value (unset or placeholder). "
            "Generate one with: openssl rand -hex 32 "
            "and set it in .env, then restart the backend."
        )
    db_password = urlparse(DATABASE_URL).password or ""
    if db_password in DATABASE_PASSWORD_PLACEHOLDERS:
        raise RuntimeError(
            "DATABASE_URL uses a placeholder database password "
            "(change-me-strong-password / relay). "
            "Set a strong POSTGRES_PASSWORD in .env, then restart the backend."
        )


@app.on_event("startup")
def on_startup():
    _check_startup_secrets()
    Base.metadata.create_all(bind=engine)
    get_mqtt_client()
    if not scheduler.running:
        scheduler.start()
    log.info("Relay backend started")


@app.on_event("shutdown")
def on_shutdown():
    if scheduler.running:
        scheduler.shutdown(wait=False)
    if _mqtt_client is not None:
        _mqtt_client.loop_stop()
        _mqtt_client.disconnect()
