# Cooling alerts bot

The bot polls the cooling dashboard's `/api/clusters` endpoint over HTTPS
every five seconds. It reports gateway and node outages and recoveries.
When a gateway is offline, it waits for fresh telemetry before judging its
nodes. It also reports abnormal classifications with suggested checks,
then posts a recovery when the node returns to `normal`. The gateway must
include `cls` in node telemetry for classification alerts. The bot tracks
previous states in memory, so a restart can repeat an active alert.

## Configure and run

From this directory, copy `.env.example` to `.env` and fill in the settings.

| Setting | Value |
|---|---|
| `DISCORD_TOKEN` | Discord bot token |
| `DISCORD_CHANNEL_ID` | Numeric ID of the alert channel |
| `DISCORD_EMBEDDED_ROLE_ID` | Numeric ID of the role to ping |
| `DASHBOARD_URL` | HTTPS base URL of your dashboard |
| `DASHBOARD_USERNAME` | Dashboard Basic Auth username |
| `DASHBOARD_PASSWORD` | Dashboard Basic Auth password |

Give the bot permission to send messages in that channel and mention the
configured role. Keep the filled-in `.env` private.

```sh
docker compose up -d --build --wait
docker compose logs --tail=50 bot
```

The container health check verifies that the bot is connected to Discord
and has polled the dashboard recently. Run only one instance per
configuration to avoid duplicate alerts.
