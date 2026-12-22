"""A client for `trebucket serve`'s HTTP API (/api/v1).

Home Assistant signs in with the Home Assistant key (`trebucket serve key
--ha --new`); the serve key works too. Everything runs over plain HTTP: keep
it on the LAN.
"""

from __future__ import annotations

import asyncio
from typing import Any

import aiohttp


class TrebucketError(Exception):
    """The server refused, or could not be reached."""

    def __init__(self, message: str, code: str = "error", status: int = 0) -> None:
        super().__init__(message)
        self.code = code
        self.status = status


class TrebucketAuthError(TrebucketError):
    """The key is wrong."""


class TrebucketConnectionError(TrebucketError):
    """The server cannot be reached."""


class TrebucketClient:
    """One trebucket server."""

    def __init__(self, session: aiohttp.ClientSession, host: str, port: int, key: str) -> None:
        self._session = session
        self._base = f"http://{host}:{port}/api/v1"
        self._key = key

    @property
    def base_url(self) -> str:
        return self._base

    async def _request(
        self,
        method: str,
        path: str,
        *,
        json: dict[str, Any] | None = None,
        params: dict[str, Any] | None = None,
        timeout: float = 20,
        raw: bool = False,
    ) -> Any:
        headers = {"Authorization": f"Bearer {self._key}"}
        try:
            async with self._session.request(
                method,
                self._base + path,
                headers=headers,
                json=json if method == "POST" else None,
                params=params,
                timeout=aiohttp.ClientTimeout(total=timeout),
            ) as resp:
                if raw and resp.status == 200:
                    return await resp.read(), resp.headers.get("Content-Type", "image/png")
                try:
                    body = await resp.json(content_type=None)
                except (aiohttp.ContentTypeError, ValueError):
                    body = None
                if resp.status >= 400:
                    err = body.get("error") if isinstance(body, dict) else None
                    err = err if isinstance(err, dict) else {}
                    code = err.get("code") or "error"
                    message = err.get("message") or f"HTTP {resp.status}"
                    if resp.status == 401:
                        raise TrebucketAuthError(message, code, resp.status)
                    raise TrebucketError(message, code, resp.status)
                # A proxy's page, or nothing: every answer is an object, and
                # callers read it as one.
                if not isinstance(body, dict):
                    raise TrebucketError("the answer is not trebucket's", "bad_answer", resp.status)
                return body
        except (aiohttp.ClientError, asyncio.TimeoutError) as err:
            raise TrebucketConnectionError(f"cannot reach trebucket: {err}", "connection") from err

    async def status(self) -> dict[str, Any]:
        return await self._request("GET", "/status")

    async def me(self) -> dict[str, Any]:
        return await self._request("GET", "/me")

    async def library(self) -> list[dict[str, Any]]:
        body = await self._request("GET", "/library", timeout=60)
        return body.get("games", [])

    async def cover(self, game: str) -> tuple[bytes, str] | None:
        try:
            return await self._request("GET", f"/games/{game}/cover", raw=True)
        except TrebucketError as err:
            if err.status == 404:
                return None
            raise

    async def state(self) -> dict[str, Any]:
        return await self._request("GET", "/control/state")

    async def events(self, after: int | None, wait: int) -> dict[str, Any]:
        params = {"wait": wait}
        if after is not None:
            params["after"] = after
        return await self._request("GET", "/control/events", params=params, timeout=wait + 15)

    async def stats(self, profile: str | None = None) -> dict[str, Any]:
        return await self._request("GET", "/control/stats", params={"profile": profile} if profile else None, timeout=60)

    async def command(self, cmd: str, **body: Any) -> dict[str, Any]:
        """A request to the front end (the kiosk or the window)."""
        return await self._request(
            "POST", f"/control/{cmd}", json={k: v for k, v in body.items() if v is not None}, timeout=30
        )
