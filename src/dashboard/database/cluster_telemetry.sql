-- Upgrade the original embedded database in place, including existing readings.
CREATE TABLE IF NOT EXISTS clusters (
    cluster_id bigint PRIMARY KEY CHECK (cluster_id BETWEEN 0 AND 4294967295),
    name varchar(80) NOT NULL CHECK (length(btrim(name)) > 0)
);

DO $$
BEGIN
    IF EXISTS (
        SELECT 1 FROM information_schema.columns
        WHERE table_schema = 'public' AND table_name = 'nodes' AND column_name = 'cluster_id'
    ) THEN
        RETURN;
    END IF;

    INSERT INTO clusters (cluster_id, name)
    SELECT 1, 'Cluster 1' WHERE EXISTS (SELECT 1 FROM nodes)
    ON CONFLICT DO NOTHING;

    ALTER TABLE nodes ADD COLUMN cluster_id bigint;
    ALTER TABLE nodes ADD COLUMN name varchar(80);
    UPDATE nodes SET cluster_id = 1, name = 'Node ' || node_id;
    ALTER TABLE nodes ALTER COLUMN cluster_id SET NOT NULL;
    ALTER TABLE nodes ALTER COLUMN name SET NOT NULL;
    ALTER TABLE nodes ADD CHECK (length(btrim(name)) > 0);
    ALTER TABLE nodes ADD FOREIGN KEY (cluster_id) REFERENCES clusters (cluster_id);

    ALTER TABLE node_readings ADD COLUMN cluster_id bigint;
    UPDATE node_readings SET cluster_id = 1;
    ALTER TABLE node_readings DROP CONSTRAINT node_readings_node_id_fkey;
    ALTER TABLE node_readings DROP CONSTRAINT node_readings_pkey;
    ALTER TABLE nodes DROP CONSTRAINT nodes_pkey;
    ALTER TABLE nodes ADD PRIMARY KEY (cluster_id, node_id);
    ALTER TABLE node_readings ALTER COLUMN rpm DROP NOT NULL;
    ALTER TABLE node_readings ADD PRIMARY KEY (cluster_id, node_id, sampled_at);
    ALTER TABLE node_readings ADD FOREIGN KEY (cluster_id, node_id)
        REFERENCES nodes (cluster_id, node_id);
END
$$;

ALTER TABLE nodes ADD COLUMN IF NOT EXISTS alive boolean;
ALTER TABLE nodes ADD COLUMN IF NOT EXISTS alive_sampled_at timestamptz;
ALTER TABLE nodes ADD COLUMN IF NOT EXISTS override_duty smallint CHECK (override_duty BETWEEN 0 AND 100);
ALTER TABLE nodes ADD COLUMN IF NOT EXISTS override_until timestamptz;
ALTER TABLE node_readings ALTER COLUMN duty_cycle_percent DROP NOT NULL;

CREATE INDEX IF NOT EXISTS node_readings_cluster_history_idx
    ON node_readings (cluster_id, sampled_at);

CREATE TABLE IF NOT EXISTS cluster_readings (
    cluster_id bigint NOT NULL REFERENCES clusters (cluster_id),
    sampled_at timestamptz NOT NULL,
    received_at timestamptz NOT NULL DEFAULT CURRENT_TIMESTAMP,
    humidity real CHECK (humidity BETWEEN 0 AND 100),
    room_temperature_c real CHECK (abs(room_temperature_c) < 'Infinity'::real),
    voltage real CHECK (voltage >= 0 AND voltage < 'Infinity'::real),
    PRIMARY KEY (cluster_id, sampled_at)
);

INSERT INTO cluster_readings (cluster_id, sampled_at, received_at)
SELECT cluster_id, sampled_at, min(received_at)
FROM node_readings
WHERE NOT EXISTS (SELECT 1 FROM cluster_readings)
GROUP BY cluster_id, sampled_at
ON CONFLICT DO NOTHING;

ALTER TABLE clusters ADD COLUMN IF NOT EXISTS last_received_at timestamptz;

UPDATE clusters c
SET last_received_at = (
    SELECT max(r.received_at) FROM cluster_readings r WHERE r.cluster_id = c.cluster_id
)
WHERE c.last_received_at IS NULL;


ALTER TABLE node_readings ADD COLUMN IF NOT EXISTS cls text
    CHECK (cls IN ('normal', 'imbalance', 'overload', 'fan_stall', 'closed'));
