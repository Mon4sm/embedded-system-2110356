import argparse
import asyncio
import base64
import json
import logging
import os
import sys
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import HTTPRedirectHandler, Request, build_opener

import discord
from discord.ext import tasks
from dotenv import load_dotenv

FAULT_MESSAGES = {
    "imbalance": "**Imbalance detected.** Check for debris, loose fan mounts, or damaged blades.",
    "overload": "**Overload detected.** Check whether the device is overheating and whether airflow is blocked.",
    "fan_stall": "**Fan stall detected.** Check that the fan has power and can spin freely, then inspect the tachometer connection.",
    "closed": "**Closed state detected.** Check the intake and exhaust for obstructions.",
}
POLL_STATUS = Path("/tmp/monasm-embedded-discord.poll")
log = logging.getLogger(__name__)


class NoRedirects(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def fetch_clusters(url: str, authorization: str) -> list[dict]:
    request = Request(url, headers={"Authorization": authorization, "Accept": "application/json"})
    with build_opener(NoRedirects()).open(request, timeout=8) as response:
        return json.load(response)["clusters"]


class CoolingBot(discord.Client):
    def __init__(self, channel_id: int, role_id: int, dashboard_url: str, authorization: str):
        mentions = discord.AllowedMentions(
            everyone=False, users=False, roles=[discord.Object(id=role_id)], replied_user=False,
        )
        super().__init__(intents=discord.Intents.none(), allowed_mentions=mentions)
        self.channel_id = channel_id
        self.role_id = role_id
        self.url = f"{dashboard_url.rstrip('/')}/api/clusters"
        self.authorization = authorization
        self.last_state: dict[tuple[int, int], str] = {}
        self.last_availability: dict[tuple[int, int], bool] = {}
        self.last_gateway_availability: dict[int, bool] = {}

    async def setup_hook(self):
        self.poll.start()

    async def close(self):
        self.poll.cancel()
        await super().close()

    async def notify(self, channel, message: str) -> bool:
        try:
            await channel.send(f"<@&{self.role_id}> {message}")
        except discord.HTTPException as error:
            log.warning("Discord notification failed: HTTP %s", error.status)
            return False
        return True

    @tasks.loop(seconds=5)
    async def poll(self):
        if not self.is_ready():
            return
        try:
            clusters = await asyncio.to_thread(fetch_clusters, self.url, self.authorization)
        except HTTPError as error:
            log.warning("Dashboard poll failed: HTTP %s", error.code)
            return
        except (OSError, ValueError, KeyError) as error:
            log.warning("Dashboard poll failed: %s", type(error).__name__)
            return

        POLL_STATUS.touch()
        channel = self.get_partial_messageable(self.channel_id)
        present = set()
        present_clusters = set()
        for cluster in clusters:
            cluster_id = cluster["cluster_id"]
            present_clusters.add(cluster_id)
            gateway_alive = cluster.get("alive")
            cluster_name = discord.utils.escape_markdown(cluster["name"])
            previous_gateway = self.last_gateway_availability.get(cluster_id)
            if gateway_alive is not None and gateway_alive != previous_gateway:
                gateway_message = None
                if gateway_alive is False:
                    gateway_message = (
                        f"**Gateway offline:** {cluster_name}. The dashboard stopped receiving telemetry. "
                        "Check the gateway’s power and Wi-Fi connection."
                    )
                elif previous_gateway is False:
                    gateway_message = f"**Gateway back online:** {cluster_name}. The dashboard is receiving telemetry again."
                if gateway_message is None or await self.notify(channel, gateway_message):
                    self.last_gateway_availability[cluster_id] = gateway_alive
            for node in cluster["nodes"]:
                key = (cluster_id, node["node_id"])
                present.add(key)
                if gateway_alive is not True:
                    continue
                target = f"{cluster_name} / {discord.utils.escape_markdown(node['name'])}"
                alive = node.get("alive")
                previous_availability = self.last_availability.get(key)
                if alive is not None and alive != previous_availability:
                    availability_message = None
                    if alive is False:
                        availability_message = f"**Sensor node offline:** {target}. Check its power and connection to the gateway."
                    elif previous_availability is False:
                        availability_message = f"**Sensor node back online:** {target}. Telemetry has resumed."
                    if availability_message is None or await self.notify(channel, availability_message):
                        self.last_availability[key] = alive
                cls = node.get("cls")
                if alive is False or not cls:
                    continue
                previous = self.last_state.get(key)
                if cls == previous:
                    continue
                message = None
                if cls in FAULT_MESSAGES:
                    message = f"{target} · {FAULT_MESSAGES[cls]}"
                elif cls == "normal" and previous in FAULT_MESSAGES:
                    message = f"**Cooling recovered:** {target} returned to normal."
                if message is None or await self.notify(channel, message):
                    self.last_state[key] = cls
        self.last_state = {key: state for key, state in self.last_state.items() if key in present}
        self.last_availability = {key: alive for key, alive in self.last_availability.items() if key in present}
        self.last_gateway_availability = {
            key: alive for key, alive in self.last_gateway_availability.items() if key in present_clusters
        }

    @poll.before_loop
    async def wait_for_connection(self):
        await self.wait_until_ready()


async def send_message(token: str, channel_id: int, message: str):
    async with discord.Client(
        intents=discord.Intents.none(), allowed_mentions=discord.AllowedMentions.none()
    ) as client:
        await client.login(token)
        await client.get_partial_messageable(channel_id).send(message)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--send", action="store_true", help="Send a message read from stdin and exit.")
    args = parser.parse_args()
    load_dotenv(Path(__file__).with_name(".env"))
    names = ("DISCORD_TOKEN", "DISCORD_CHANNEL_ID")
    if not args.send:
        POLL_STATUS.unlink(missing_ok=True)
        names += ("DISCORD_EMBEDDED_ROLE_ID", "DASHBOARD_URL", "DASHBOARD_USERNAME", "DASHBOARD_PASSWORD")
    missing = [name for name in names if not os.environ.get(name)]
    if missing:
        raise SystemExit(f"Set these values in the bot .env file: {', '.join(missing)}")
    channel = os.environ["DISCORD_CHANNEL_ID"]
    if not channel.isdecimal() or int(channel) <= 0:
        raise SystemExit("DISCORD_CHANNEL_ID must be a Discord channel ID.")
    token = os.environ["DISCORD_TOKEN"]
    if args.send:
        message = sys.stdin.read(2001).strip()
        if not 1 <= len(message) <= 2000:
            raise SystemExit("Enter a message of 1–2000 characters.")
        try:
            asyncio.run(send_message(token, int(channel), message))
        except discord.LoginFailure:
            raise SystemExit("Discord rejected the bot token.") from None
        except discord.HTTPException as error:
            raise SystemExit(f"Discord did not accept the message (HTTP {error.status}).") from None
        return
    role = os.environ["DISCORD_EMBEDDED_ROLE_ID"]
    if not role.isdecimal() or int(role) <= 0:
        raise SystemExit("DISCORD_EMBEDDED_ROLE_ID must be a Discord role ID.")
    url = os.environ["DASHBOARD_URL"]
    if not url.startswith("https://"):
        raise SystemExit("DASHBOARD_URL must use HTTPS.")
    credentials = f"{os.environ['DASHBOARD_USERNAME']}:{os.environ['DASHBOARD_PASSWORD']}"
    authorization = "Basic " + base64.b64encode(credentials.encode()).decode("ascii")
    CoolingBot(int(channel), int(role), url, authorization).run(token)


if __name__ == "__main__":
    main()
