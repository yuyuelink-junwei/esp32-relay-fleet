-- ESP32 relay fleet - PostgreSQL schema
-- Applied automatically on first start via docker-compose
-- (mounted to /docker-entrypoint-initdb.d/01-schema.sql).
-- The backend also creates these tables via SQLAlchemy create_all(),
-- so this file is the authoritative reference / manual-setup copy.

CREATE EXTENSION IF NOT EXISTS "pgcrypto";

-- ---------------------------------------------------------------------------
-- Users: self-registered. The first registered user is the admin.
-- role is 'admin' or 'user'. Admins can list/delete users and devices.
-- ---------------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS users (
    id               UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    email            TEXT NOT NULL UNIQUE,
    password_hash    TEXT NOT NULL,
    role             TEXT NOT NULL DEFAULT 'user' CHECK (role IN ('admin', 'user')),
    created_at       TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE INDEX IF NOT EXISTS idx_users_email ON users (email);

-- ---------------------------------------------------------------------------
-- Devices: one row per claimed ESP32 relay board.
-- device_id is the MQTT username and the topic prefix vps/devices/<device_id>/.
-- last_state stores the latest reported relay state JSON (from MQTT).
-- mqtt_revoked is set when the device is deleted / its MQTT user revoked.
-- ---------------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS devices (
    device_id        TEXT PRIMARY KEY,
    owner_user_id    UUID NOT NULL REFERENCES users (id) ON DELETE CASCADE,
    name             TEXT,
    room             TEXT,
    relay_count      INTEGER NOT NULL DEFAULT 1 CHECK (relay_count BETWEEN 1 AND 16),
    firmware_version TEXT,
    online           BOOLEAN NOT NULL DEFAULT FALSE,
    last_seen        TIMESTAMPTZ,
    last_state       JSONB,
    mqtt_revoked     BOOLEAN NOT NULL DEFAULT FALSE,
    created_at       TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE INDEX IF NOT EXISTS idx_devices_owner ON devices (owner_user_id);
CREATE INDEX IF NOT EXISTS idx_devices_online ON devices (online);

-- ---------------------------------------------------------------------------
-- Claims: one-time claim codes that bind a physical device to a user.
-- The firmware (or installer) provisions a row out of band; the user claims
-- the device with POST /devices/claim {claim_code}. Codes expire and can
-- only be used once.
-- ---------------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS claims (
    device_id   TEXT PRIMARY KEY,
    claim_code  TEXT NOT NULL,
    expires_at  TIMESTAMPTZ NOT NULL,
    used        BOOLEAN NOT NULL DEFAULT FALSE,
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE INDEX IF NOT EXISTS idx_claims_code ON claims (claim_code);
CREATE INDEX IF NOT EXISTS idx_claims_expires ON claims (expires_at);

-- ---------------------------------------------------------------------------
-- Schedules: timed relay actions, e.g. turn relay 1 on at 07:30 on weekdays.
-- time is "HH:MM" (24h, UTC - the scheduler runs on UTC; see backend).
-- days is comma-separated weekday numbers, Monday=0 .. Sunday=6.
-- action is 'on' or 'off'.
-- ---------------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS schedules (
    id         UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    device_id  TEXT NOT NULL REFERENCES devices (device_id) ON DELETE CASCADE,
    relay_no   INTEGER NOT NULL CHECK (relay_no BETWEEN 1 AND 16),
    time       TEXT NOT NULL CHECK (time ~ '^([01][0-9]|2[0-3]):[0-5][0-9]$'),
    days       TEXT NOT NULL DEFAULT '0,1,2,3,4,5,6',
    action     TEXT NOT NULL CHECK (action IN ('on', 'off')),
    enabled    BOOLEAN NOT NULL DEFAULT TRUE,
    created_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE INDEX IF NOT EXISTS idx_schedules_device ON schedules (device_id);
CREATE INDEX IF NOT EXISTS idx_schedules_time ON schedules (time) WHERE enabled;
