"""Config flow: discover the InSight bridge over mDNS, or enter its address."""

from __future__ import annotations

from typing import Any

import voluptuous as vol
from homeassistant.config_entries import ConfigFlow, ConfigFlowResult
from homeassistant.const import CONF_HOST, CONF_PORT
from homeassistant.helpers.aiohttp_client import async_get_clientsession

try:  # Home Assistant 2025.1+
    from homeassistant.helpers.service_info.zeroconf import ZeroconfServiceInfo
except ImportError:  # older releases
    from homeassistant.components.zeroconf import ZeroconfServiceInfo

from .api import BridgeError, fetch_insight
from .const import DEFAULT_PORT, DOMAIN


class InSightBridgeConfigFlow(ConfigFlow, domain=DOMAIN):
    VERSION = 1

    def __init__(self) -> None:
        self._host: str | None = None
        self._port: int = DEFAULT_PORT
        self._info: dict[str, Any] = {}

    async def _probe(self, host: str, port: int) -> dict[str, Any]:
        return await fetch_insight(async_get_clientsession(self.hass), host, port)

    async def async_step_zeroconf(
        self, discovery_info: ZeroconfServiceInfo
    ) -> ConfigFlowResult:
        """The bridge advertises _tt-insight._tcp once it's on Wi-Fi."""
        host = discovery_info.host
        port = discovery_info.port or DEFAULT_PORT
        try:
            info = await self._probe(host, port)
        except BridgeError:
            return self.async_abort(reason="cannot_connect")

        await self.async_set_unique_id(
            info.get("hostname") or discovery_info.hostname.split(".")[0]
        )
        # Already added: keep its address current if the router assigned a new one.
        self._abort_if_unique_id_configured(updates={CONF_HOST: host, CONF_PORT: port})

        self._host, self._port, self._info = host, port, info
        self.context["title_placeholders"] = {
            "name": info.get("bridge") or "InSight Bridge"
        }
        return await self.async_step_zeroconf_confirm()

    async def async_step_zeroconf_confirm(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        if user_input is not None:
            return self._create_entry()
        self._set_confirm_only()
        return self.async_show_form(
            step_id="zeroconf_confirm",
            description_placeholders={
                "name": self._info.get("bridge") or "InSight Bridge",
                "host": self._host or "",
            },
        )

    async def async_step_user(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """Manual fallback: IP address or hostname.local."""
        errors: dict[str, str] = {}
        if user_input is not None:
            host = user_input[CONF_HOST].strip().removeprefix("http://").rstrip("/")
            try:
                info = await self._probe(host, DEFAULT_PORT)
            except BridgeError:
                errors["base"] = "cannot_connect"
            else:
                await self.async_set_unique_id(info.get("hostname") or host)
                self._abort_if_unique_id_configured(updates={CONF_HOST: host})
                self._host, self._port, self._info = host, DEFAULT_PORT, info
                return self._create_entry()

        return self.async_show_form(
            step_id="user",
            data_schema=vol.Schema({vol.Required(CONF_HOST): str}),
            errors=errors,
        )

    def _create_entry(self) -> ConfigFlowResult:
        return self.async_create_entry(
            title=self._info.get("bridge") or "InSight Bridge",
            data={CONF_HOST: self._host, CONF_PORT: self._port},
        )
