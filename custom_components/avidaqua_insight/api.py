"""HTTP client for the InSight bridge's /insight endpoint."""

from __future__ import annotations

import asyncio
from typing import Any

import aiohttp

from .const import API_PATH, API_VERSION, DEFAULT_PORT


class BridgeError(Exception):
    """The bridge could not be reached or didn't look like an InSight bridge."""


def bridge_url(host: str, port: int = DEFAULT_PORT, path: str = API_PATH) -> str:
    if ":" in host and not host.startswith("["):
        host = f"[{host}]"  # IPv6 literal
    return (
        f"http://{host}{path}"
        if port == DEFAULT_PORT
        else f"http://{host}:{port}{path}"
    )


async def fetch_insight(
    session: aiohttp.ClientSession, host: str, port: int = DEFAULT_PORT
) -> dict[str, Any]:
    """Read /insight and check it comes from an InSight bridge (apiVersion 1)."""
    try:
        async with asyncio.timeout(8):
            async with session.get(bridge_url(host, port)) as resp:
                resp.raise_for_status()
                data = await resp.json(content_type=None)
    except (aiohttp.ClientError, TimeoutError, ValueError) as err:
        raise BridgeError(f"Can't read {bridge_url(host, port)}: {err}") from err

    if not isinstance(data, dict) or data.get("apiVersion") != API_VERSION:
        raise BridgeError(f"{bridge_url(host, port)} is not an InSight bridge")
    return data
