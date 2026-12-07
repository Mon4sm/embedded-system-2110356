BEGIN;

CREATE TABLE users (
    uid integer GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    username varchar(50) UNIQUE NOT NULL CHECK (length(username) > 0),
    password varchar(64) NOT NULL CHECK (password ~ '^[0-9a-f]{64}$'),
    salt varchar(16) NOT NULL CHECK (salt ~ '^[0-9A-Za-z]{16}$')
);

CREATE TABLE clusters (
    cluster_id bigint PRIMARY KEY CHECK (cluster_id BETWEEN 0 AND 4294967295),
    name varchar(80) NOT NULL CHECK (length(btrim(name)) > 0),
    last_received_at timestamptz
);

CREATE TABLE nodes (
    cluster_id bigint NOT NULL REFERENCES clusters (cluster_id),
    node_id bigint NOT NULL CHECK (node_id BETWEEN 0 AND 4294967295),
    name varchar(80) NOT NULL CHECK (length(btrim(name)) > 0),
    alive boolean,
    alive_sampled_at timestamptz,
    override_duty smallint CHECK (override_duty BETWEEN 0 AND 100),
    override_until timestamptz,
    PRIMARY KEY (cluster_id, node_id)
);

CREATE TABLE cluster_readings (
    cluster_id bigint NOT NULL REFERENCES clusters (cluster_id),
    sampled_at timestamptz NOT NULL,
    received_at timestamptz NOT NULL DEFAULT CURRENT_TIMESTAMP,
    humidity real CHECK (humidity BETWEEN 0 AND 100),
    room_temperature_c real CHECK (abs(room_temperature_c) < 'Infinity'::real),
    voltage real CHECK (voltage >= 0 AND voltage < 'Infinity'::real),
    PRIMARY KEY (cluster_id, sampled_at)
);

CREATE TABLE node_readings (
    cluster_id bigint NOT NULL,
    node_id bigint NOT NULL,
    sampled_at timestamptz NOT NULL,
    received_at timestamptz NOT NULL DEFAULT CURRENT_TIMESTAMP,
    temperature_c real CHECK (abs(temperature_c) < 'Infinity'::real),
    vibration real CHECK (vibration >= 0 AND vibration < 'Infinity'::real),
    rpm real CHECK (rpm >= 0 AND rpm < 'Infinity'::real),
    duty_cycle_percent smallint CHECK (duty_cycle_percent BETWEEN 0 AND 100),
    cls text CHECK (cls IN ('normal', 'imbalance', 'overload', 'fan_stall', 'closed')),
    PRIMARY KEY (cluster_id, node_id, sampled_at),
    FOREIGN KEY (cluster_id, node_id) REFERENCES nodes (cluster_id, node_id)
);

CREATE INDEX node_readings_latest_idx ON node_readings (sampled_at DESC, node_id);
CREATE INDEX node_readings_cluster_history_idx ON node_readings (cluster_id, sampled_at);

COMMIT;
