from __future__ import annotations

import asyncio
import copy
import json
import logging
from dataclasses import dataclass
from typing import Any, Awaitable, Callable

logger = logging.getLogger("mcp_bridge")

_ALLOWED_SCHEMA_KEYS = {
    "type",
    "description",
    "enum",
    "items",
    "properties",
    "required",
}


def sanitize_gemini_schema(schema: dict[str, Any] | None) -> dict[str, Any]:
    if not isinstance(schema, dict):
        return {"type": "OBJECT", "properties": {}}

    out: dict[str, Any] = {}
    raw_type = schema.get("type")
    if isinstance(raw_type, str) and raw_type.strip():
        out["type"] = raw_type.strip().upper()
    elif "properties" in schema:
        out["type"] = "OBJECT"

    if isinstance(schema.get("description"), str) and schema["description"].strip():
        out["description"] = schema["description"].strip()

    if isinstance(schema.get("enum"), list) and schema["enum"]:
        out["enum"] = [str(x) for x in schema["enum"]]

    if out.get("type") == "OBJECT" or isinstance(schema.get("properties"), dict):
        out["type"] = "OBJECT"
        raw_props = schema.get("properties")
        props: dict[str, Any] = {}
        if isinstance(raw_props, dict):
            for prop_name, prop_schema in raw_props.items():
                props[prop_name] = sanitize_gemini_schema(prop_schema)
        out["properties"] = props

        raw_req = schema.get("required")
        if isinstance(raw_req, list) and props:
            req = [r for r in raw_req if isinstance(r, str) and r in props]
            if req:
                out["required"] = req
    elif out.get("type") == "ARRAY" and isinstance(schema.get("items"), dict):
        out["items"] = sanitize_gemini_schema(schema["items"])

    return out


def to_gemini_tool_name(mcp_name: str) -> str:
    # Gemini function declaration names allow [a-zA-Z_][a-zA-Z0-9_.-]* in some versions,
    # replacing '.' with '__' avoids any naming compatibility issue across Live models.
    return mcp_name.replace(".", "__")


@dataclass
class McpToolSpec:
    mcp_name: str
    gemini_name: str
    description: str
    parameters: dict[str, Any]


class McpBridge:
    def __init__(self, send_mcp_payload: Callable[[dict[str, Any]], Awaitable[None]]) -> None:
        self._send_mcp_payload = send_mcp_payload
        self._next_id = 1
        self._pending: dict[int, asyncio.Future[dict[str, Any]]] = {}
        self.tools: list[McpToolSpec] = []
        self._gemini_to_mcp: dict[str, str] = {}

    def handle_incoming_payload(self, payload: dict[str, Any]) -> None:
        req_id = payload.get("id")
        if req_id is None:
            return
        try:
            key = int(req_id)
        except (TypeError, ValueError):
            return
        fut = self._pending.pop(key, None)
        if fut is not None and not fut.done():
            fut.set_result(payload)

    def cancel_all(self, reason: str = "Session closed") -> None:
        for fut in list(self._pending.values()):
            if not fut.done():
                fut.set_exception(RuntimeError(reason))
        self._pending.clear()

    async def request(
        self,
        method: str,
        params: dict[str, Any] | None = None,
        timeout: float = 15.0,
    ) -> dict[str, Any]:
        req_id = self._next_id
        self._next_id += 1
        msg: dict[str, Any] = {
            "jsonrpc": "2.0",
            "id": req_id,
            "method": method,
        }
        if params is not None:
            msg["params"] = params

        loop = asyncio.get_running_loop()
        fut: asyncio.Future[dict[str, Any]] = loop.create_future()
        self._pending[req_id] = fut
        try:
            await self._send_mcp_payload(msg)
            resp = await asyncio.wait_for(fut, timeout=timeout)
        finally:
            self._pending.pop(req_id, None)

        if "error" in resp and resp["error"] is not None:
            err = resp["error"]
            raise RuntimeError(f"MCP error {err.get('code')}: {err.get('message')}")
        return resp.get("result") or {}

    async def initialize_and_discover(
        self,
        vision_url: str,
        vision_token: str,
    ) -> list[McpToolSpec]:
        init_params = {
            "protocolVersion": "2024-11-05",
            "capabilities": {
                "vision": {
                    "url": vision_url,
                    "token": vision_token,
                }
            },
            "clientInfo": {
                "name": "marcus-gemini-live-server",
                "version": "1.0.0",
            },
        }
        await self.request("initialize", init_params, timeout=8.0)

        discovered: list[McpToolSpec] = []
        mapping: dict[str, str] = {}
        cursor = ""
        for _ in range(10):
            params = {"cursor": cursor} if cursor else None
            result = await self.request("tools/list", params, timeout=8.0)
            raw_tools = result.get("tools") or []
            for t in raw_tools:
                name = str(t.get("name") or "").strip()
                if not name:
                    continue
                gname = to_gemini_tool_name(name)
                desc = str(t.get("description") or "").strip()
                schema = sanitize_gemini_schema(copy.deepcopy(t.get("inputSchema")))
                discovered.append(
                    McpToolSpec(
                        mcp_name=name,
                        gemini_name=gname,
                        description=desc,
                        parameters=schema,
                    )
                )
                mapping[gname] = name
                mapping[name] = name
            cursor = str(result.get("nextCursor") or "")
            if not cursor:
                break

        self.tools = discovered
        self._gemini_to_mcp = mapping
        logger.info("Discovered %d MCP tools from ESP32", len(discovered))
        return discovered

    def gemini_function_declarations(self) -> list[dict[str, Any]]:
        decls: list[dict[str, Any]] = []
        for t in self.tools:
            decl: dict[str, Any] = {
                "name": t.gemini_name,
                "description": t.description or f"Execute device tool {t.mcp_name}",
                "parameters": t.parameters,
            }
            decls.append(decl)
        return decls

    async def call_tool(
        self,
        name_from_gemini: str,
        args: dict[str, Any] | None = None,
        timeout: float = 25.0,
    ) -> Any:
        mcp_name = self._gemini_to_mcp.get(name_from_gemini, name_from_gemini.replace("__", "."))
        clean_args = args if isinstance(args, dict) else {}
        result = await self.request(
            "tools/call",
            {"name": mcp_name, "arguments": clean_args},
            timeout=timeout,
        )
        # Extract text parts if present so Gemini receives concise structured output
        content = result.get("content")
        if isinstance(content, list):
            texts = [
                str(item.get("text"))
                for item in content
                if isinstance(item, dict) and item.get("type") == "text" and item.get("text") is not None
            ]
            if texts:
                joined = "\n".join(texts)
                try:
                    return json.loads(joined)
                except Exception:
                    return {"text": joined, "isError": bool(result.get("isError", False))}
        return result
