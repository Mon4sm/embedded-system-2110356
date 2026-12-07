# Fan cooling dashboard

FastAPI dashboard for the ESP32 cooling system. It stores cluster and node
telemetry in PostgreSQL and lets dashboard users request temporary manual
fan overrides. The dashboard refreshes its charts and device status
automatically.

## Run locally

From `src/dashboard`, copy `.env.example` to `.env` and fill in two different secrets. Generate
each with `openssl rand -hex 32`.

```sh
docker compose up -d --build --wait
docker compose exec embedded-app python -m dashboard.passwords YOUR_USERNAME
```

Open `http://127.0.0.1:2168/` and sign in. PostgreSQL runs in Docker and its
port stays internal to the Compose network. For a network deployment, put
the application behind HTTPS before sharing dashboard or gateway credentials.

## Gateway connection

Point the gateway at the dashboard deployment's HTTPS `POST /data` endpoint.
Use the configured gateway token as `Authorization: Bearer <token>` and
configure the gateway to trust that deployment's certificate chain. Each
upload contains a cluster ID, timestamp, and node readings. A successful
upload also returns active manual overrides for that cluster. Requests
expire after five minutes and the gateway drops them if it loses contact
with the dashboard. Compare requested and reported duty in the node table.

The browser uses a separate dashboard account. `GET /health` checks database
connectivity, and `GET /api/clusters` returns the dashboard's live data.
The other routes and request models are defined in `main.py`.

Cozette is distributed under its upstream MIT license. See
`static/Cozette-LICENSE.txt`.
