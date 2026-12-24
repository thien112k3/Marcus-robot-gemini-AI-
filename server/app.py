from __future__ import annotations

import asyncio
from array import array
import contextlib
import ctypes
import json
import logging
import os
import re
import time
import uuid
from pathlib import Path
from typing import Any

from fastapi import FastAPI, File, Form, Request, UploadFile, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, JSONResponse, Response
from fastapi.staticfiles import StaticFiles

from config_store import ConfigStore
from emotion_engine import (
    SET_ROBOT_EMOTION_TOOL_DECL,
    VALID_EMOTIONS,
    classify_emotion,
    dedupe_repeated_reply,
    dedupe_transcript_append,
    is_greeting_request,
    is_hold_emotion_request,
    is_release_emotion_request,
)
from gemini_live import GeminiLiveSession, analyze_image_rest, list_gemini_models
from mcp_bridge import McpBridge
from music_player import (
    AUDIO_EXTS,
    MUSIC_DIR,
    PLAY_MUSIC_TOOL_DECL,
    STOP_MUSIC_TOOL_DECL,
    MusicStreamController,
    list_local_tracks,
    resolve_track,
)
from pc_monitor import pc_monitor

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
)
logging.getLogger("httpx").setLevel(logging.WARNING)
logger = logging.getLogger("marcus_server")

BASE_DIR = Path(__file__).resolve().parent
STATIC_DIR = BASE_DIR / "static"

config_store = ConfigStore()
app = FastAPI(title="Marcus-Robot Gemini Live Server", version="1.0.0")
app.mount("/static", StaticFiles(directory=str(STATIC_DIR)), name="static")

PCM_FRAME_DURATION_MS = 25
PCM_FRAME_DURATION_SEC = 0.025
PCM_FRAME_BYTES_24K = 1200  # 24000 Hz * 2 bytes * 0.025 s (1204B WS frame < 1440 TCP MSS)
_CTRL_TOKEN_RE = re.compile(r"<ctrl\d+>")

if os.name == "nt":
    with contextlib.suppress(Exception):
        ctypes.windll.winmm.timeBeginPeriod(1)
_THINKING_MCP_TOOLS: frozenset[str] = frozenset(
    {
        "self__camera__take_photo",
        "self.camera.take_photo",
        "self__camera__read_and_translate",
        "self.camera.read_and_translate",
    }
)
_BOARD_MCP_TOOLS: frozenset[str] = frozenset(
    {
        "self__screen__set_clock_mode",
        "self.screen.set_clock_mode",
        "self__screen__set_pc_monitor",
        "self.screen.set_pc_monitor",
        "self__screen__set_note",
        "self.screen.set_note",
        "self__screen__clear_note",
        "self.screen.clear_note",
        "self__focus__start",
        "self.focus.start",
        "self__focus__stop",
        "self.focus.stop",
    }
)


def _resolve_host_with_port(headers: Any, scope: dict[str, Any] | None = None) -> str:
    raw_host = str(headers.get("host") or "").strip()
    server_info = (scope or {}).get("server")
    server_port = (
        int(server_info[1])
        if isinstance(server_info, (tuple, list)) and len(server_info) >= 2 and server_info[1]
        else int(config_store.get()["port"])
    )
    if not raw_host:
        return f"127.0.0.1:{server_port}"
    has_port = (":" in raw_host and not raw_host.startswith("[")) or ("]:" in raw_host)
    if not has_port and server_port not in (80, 443):
        return f"{raw_host}:{server_port}"
    return raw_host


def _apply_pcm16_gain(pcm: bytes, gain: float) -> bytes:
    if not pcm or abs(gain - 1.0) < 0.01:
        return pcm
    even_len = len(pcm) - (len(pcm) % 2)
    if even_len <= 0:
        return pcm
    samples = array("h")
    samples.frombytes(pcm[:even_len])
    scaled = array("h", (max(-32768, min(32767, int(s * gain))) for s in samples))
    return scaled.tobytes()


class UIHub:
    def __init__(self) -> None:
        self._clients: set[WebSocket] = set()
        self._history: list[dict[str, Any]] = []

    async def register(self, ws: WebSocket) -> None:
        await ws.accept()
        self._clients.add(ws)
        await ws.send_text(json.dumps({"type": "history", "items": self._history[-50:]}, ensure_ascii=False))

    def unregister(self, ws: WebSocket) -> None:
        self._clients.discard(ws)

    async def broadcast(self, event: dict[str, Any]) -> None:
        event_with_ts = {"ts": int(time.time() * 1000), **event}
        if event.get("type") in {"transcript", "status", "vision", "tool", "error"}:
            self._history.append(event_with_ts)
            if len(self._history) > 120:
                self._history = self._history[-100:]
        payload = json.dumps(event_with_ts, ensure_ascii=False)
        dead: list[WebSocket] = []
        for ws in list(self._clients):
            try:
                await ws.send_text(payload)
            except Exception:
                dead.append(ws)
        for ws in dead:
            self._clients.discard(ws)


ui_hub = UIHub()


class LatestImageStore:
    def __init__(self) -> None:
        self.jpeg_bytes: bytes = b""
        self.question: str = ""
        self.timestamp_ms: int = 0
        self.analysis: str = ""

    def save(self, jpeg_bytes: bytes, question: str, analysis: str = "") -> None:
        self.jpeg_bytes = jpeg_bytes
        self.question = question
        self.analysis = analysis
        self.timestamp_ms = int(time.time() * 1000)


latest_image = LatestImageStore()


class DeviceSession:
    def __init__(
        self,
        session_id: str,
        device_id: str,
        client_id: str,
        ws: WebSocket,
        host: str,
    ) -> None:
        self.session_id = session_id
        self.device_id = device_id
        self.client_id = client_id
        self.ws = ws
        self.host = host
        self.created_at = time.time()
        self.last_activity = time.monotonic()

        self._ws_send_lock = asyncio.Lock()
        self._board_mcp_lock = asyncio.Lock()
        self._closed = False
        self._cleaned_up = False
        self.speaking = False
        self.turn_generation = 0
        self.active_tool_calls = 0
        self.direct_photo_in_flight = False

        self.pcm_queue: asyncio.Queue[tuple[int, str, bytes]] = asyncio.Queue(maxsize=8000)
        self._pcm_remainder = bytearray()
        self._mic_in_queue: asyncio.Queue[bytes] = asyncio.Queue(maxsize=40)
        self._output_subtitle_buf = ""
        self._input_subtitle_buf = ""
        self._last_user_text = ""
        self._last_sent_emotion = "neutral"
        self._last_sent_hold = False
        self._pinned_emotion: str | None = None
        self._turn_emotion_locked = False
        self._last_emotion_check_len = 0
        self._text_send_until = 0.0
        self._reconnecting_gemini = False
        self._gemini_idle_closed = False
        self._pending_detect_texts: list[str] = []
        self._fast_emotion_reset = False
        self.clock_mode = False
        self.pc_monitor_mode = False
        self.note_text = ""
        self.note_remind_at = ""
        self.focus_active = False
        self.music_player = MusicStreamController()
        self.music_playing = False
        self.music_title = ""
        self.music_source = ""

        self.mcp = McpBridge(self._send_mcp_payload)
        self.gemini: GeminiLiveSession | None = None
        self._pacer_task: asyncio.Task[None] | None = None
        self._mic_task: asyncio.Task[None] | None = None
        self._watchdog_task: asyncio.Task[None] | None = None
        self._reconnect_task: asyncio.Task[None] | None = None
        self._emotion_reset_task: asyncio.Task[None] | None = None

    def touch(self) -> None:
        self.last_activity = time.monotonic()

    async def broadcast_board_state(self) -> None:
        await ui_hub.broadcast(
            {
                "type": "board",
                "clock_mode": self.clock_mode,
                "pc_monitor_mode": self.pc_monitor_mode,
                "note_text": self.note_text,
                "note_remind_at": self.note_remind_at,
                "focus_active": self.focus_active,
                "session_id": self.session_id,
            }
        )

    async def sync_board_from_output(self, output: Any) -> None:
        if not isinstance(output, dict):
            return
        if "clock_mode" in output:
            self.clock_mode = bool(output["clock_mode"])
        if "pc_monitor_mode" in output:
            self.pc_monitor_mode = bool(output["pc_monitor_mode"])
        if "note_active" in output:
            if output["note_active"]:
                self.note_text = str(output.get("note_text") or "")
                self.note_remind_at = str(output.get("note_remind_at") or "")
            else:
                self.note_text = ""
                self.note_remind_at = ""
        if "active" in output:
            self.focus_active = bool(output["active"])
        await self.broadcast_board_state()

    def _cancel_emotion_reset(self) -> None:
        if self._emotion_reset_task is not None:
            self._emotion_reset_task.cancel()
            self._emotion_reset_task = None

    def _schedule_emotion_reset(self, delay_sec: float = 3.0) -> None:
        self._cancel_emotion_reset()
        self._emotion_reset_task = asyncio.create_task(self._delayed_emotion_reset(delay_sec))

    async def _delayed_emotion_reset(self, delay_sec: float) -> None:
        try:
            await asyncio.sleep(delay_sec)
            if (
                not self._closed
                and not self.speaking
                and self._pinned_emotion is None
                and self._last_sent_emotion != "neutral"
            ):
                await self._send_emotion("neutral", hold=False)
        except asyncio.CancelledError:
            raise
        except Exception:
            pass

    async def _on_transport_disconnect(self, where: str) -> None:
        if not self._closed:
            self._closed = True
        active_sessions.pop(self.session_id, None)
        logger.info("[%s] ESP32 WebSocket disconnected during %s", self.session_id, where)
        if not self._cleaned_up:
            asyncio.create_task(self.close())
        with contextlib.suppress(Exception):
            await self.ws.close()

    async def send_json(self, data: dict[str, Any]) -> None:
        if self._closed:
            return
        raw = json.dumps(data, ensure_ascii=False)
        disconnected = False
        async with self._ws_send_lock:
            if not self._closed:
                try:
                    await self.ws.send_text(raw)
                except (WebSocketDisconnect, RuntimeError, OSError):
                    self._closed = True
                    disconnected = True
        if disconnected:
            await self._on_transport_disconnect("send_json")

    async def send_binary(self, data: bytes) -> None:
        if self._closed:
            return
        disconnected = False
        async with self._ws_send_lock:
            if not self._closed:
                try:
                    await self.ws.send_bytes(data)
                except (WebSocketDisconnect, RuntimeError, OSError):
                    self._closed = True
                    disconnected = True
        if disconnected:
            await self._on_transport_disconnect("send_binary")

    async def _send_mcp_payload(self, payload: dict[str, Any]) -> None:
        await self.send_json(
            {
                "session_id": self.session_id,
                "type": "mcp",
                "payload": payload,
            }
        )

    async def _send_emotion(self, emotion: str, force: bool = False, hold: bool | None = None) -> None:
        emo = (emotion or "").strip().lower()
        if emo not in VALID_EMOTIONS:
            return
        if emo == "greeting":
            # One-shot greeting wave: always send without hold, and track neutral afterwards
            self._last_sent_emotion = "neutral"
            self._last_sent_hold = False
            await self.send_json(
                {
                    "session_id": self.session_id,
                    "type": "llm",
                    "emotion": "greeting",
                    "hold": False,
                }
            )
            return
        effective_hold = (self._pinned_emotion is not None) if hold is None else bool(hold)
        if emo != "neutral":
            self._cancel_emotion_reset()
        if emo == "neutral" and not effective_hold:
            self._pinned_emotion = None
        if force or emo != self._last_sent_emotion or effective_hold != self._last_sent_hold:
            self._last_sent_emotion = emo
            self._last_sent_hold = effective_hold
            await self.send_json(
                {
                    "session_id": self.session_id,
                    "type": "llm",
                    "emotion": emo,
                    "hold": effective_hold,
                }
            )

    async def broadcast_music_state(self) -> None:
        await ui_hub.broadcast(
            {
                "type": "music",
                "playing": self.music_playing,
                "title": self.music_title,
                "source": self.music_source,
                "session_id": self.session_id,
            }
        )

    async def start_music(self, query: str, source: str = "auto") -> dict[str, Any]:
        track = await resolve_track(query, source=source)
        if not track.get("ok"):
            return track
        if self._closed:
            return {"ok": False, "error": "ESP32 đã ngắt kết nối."}

        was_speaking = self.speaking
        await self.music_player.stop()
        self.music_playing = False
        await self.handle_abort()
        if was_speaking:
            await asyncio.sleep(0.15)
        if self._closed:
            return {"ok": False, "error": "ESP32 đã ngắt kết nối."}

        self.music_playing = True
        self.music_title = str(track.get("title") or query)
        self.music_source = str(track.get("source") or source)
        self._turn_emotion_locked = True
        self._fast_emotion_reset = True
        self.touch()
        if self._pinned_emotion is None:
            await self._send_emotion("happy", force=True, hold=False)
        await self.broadcast_music_state()
        await ui_hub.broadcast(
            {
                "type": "tool",
                "name": "play_music",
                "args": {"title": self.music_title, "source": self.music_source},
                "session_id": self.session_id,
            }
        )

        gen = self.turn_generation

        async def _on_music_frame(frame: bytes) -> bool:
            while self.pcm_queue.qsize() > 120:
                if gen != self.turn_generation or not self.music_playing or self._closed:
                    return False
                await asyncio.sleep(0.03)
            if gen != self.turn_generation or not self.music_playing or self._closed:
                return False
            self.touch()
            await self._enqueue_pacer((gen, "frame", frame))
            return True

        async def _on_music_finish(ended_normally: bool) -> None:
            if self.music_playing and gen == self.turn_generation:
                failed_empty = (not ended_normally) and (not self.speaking)
                self.music_playing = False
                self.music_title = ""
                self.music_source = ""
                await self._enqueue_pacer((gen, "end", b""))
                await self.broadcast_music_state()
                if failed_empty:
                    if self._pinned_emotion is None:
                        await self._send_emotion("neutral", force=True, hold=False)
                    await ui_hub.broadcast(
                        {
                            "type": "error",
                            "message": "Không mở được luồng nhạc YouTube, thử lại hoặc chọn bài khác.",
                            "session_id": self.session_id,
                        }
                    )
                if self._gemini_idle_closed and not self._closed and not self._reconnecting_gemini:
                    self._reconnecting_gemini = True
                    self._reconnect_task = asyncio.create_task(
                        self._reconnect_gemini_session("idle_during_music")
                    )

        await self.music_player.start(
            track,
            frame_bytes=PCM_FRAME_BYTES_24K,
            on_frame=_on_music_frame,
            on_finish=_on_music_finish,
            gain_provider=_apply_pcm16_gain,
            get_gain=lambda: float(config_store.get().get("audio_gain", 0.75)),
        )
        return {
            "ok": True,
            "playing": True,
            "title": self.music_title,
            "source": self.music_source,
            "duration": int(track.get("duration") or 0),
        }

    async def stop_music(self, send_stop: bool = True) -> dict[str, Any]:
        was_playing = self.music_playing
        await self.music_player.stop()
        self.music_playing = False
        self.music_title = ""
        self.music_source = ""
        if send_stop:
            await self.handle_abort()
        if was_playing:
            await self.broadcast_music_state()
        if self._gemini_idle_closed and not self._closed and not self._reconnecting_gemini:
            self._reconnecting_gemini = True
            self._reconnect_task = asyncio.create_task(
                self._reconnect_gemini_session("idle_after_music_stop")
            )
        return {"ok": True, "playing": False, "stopped": was_playing}

    async def handle_abort(self) -> None:
        self._cancel_emotion_reset()
        if self.music_playing:
            await self.music_player.stop()
            self.music_playing = False
            self.music_title = ""
            self.music_source = ""
            await self.broadcast_music_state()
        self.turn_generation += 1
        self._pcm_remainder.clear()
        self._clear_pcm_queue()
        self._turn_emotion_locked = False
        self._last_emotion_check_len = 0
        if self.speaking:
            self.speaking = False
            await self.send_json({"session_id": self.session_id, "type": "tts", "state": "stop"})

    def _clear_pcm_queue(self) -> None:
        while not self.pcm_queue.empty():
            with contextlib.suppress(asyncio.QueueEmpty):
                self.pcm_queue.get_nowait()

    async def _on_gemini_audio(self, pcm: bytes, rate: int) -> None:
        self.touch()
        if not pcm or self.music_playing:
            return
        gain = float(config_store.get().get("audio_gain", 0.75))
        pcm = _apply_pcm16_gain(pcm, gain)
        gen = self.turn_generation
        self._pcm_remainder.extend(pcm)
        while len(self._pcm_remainder) >= PCM_FRAME_BYTES_24K:
            frame = bytes(self._pcm_remainder[:PCM_FRAME_BYTES_24K])
            del self._pcm_remainder[:PCM_FRAME_BYTES_24K]
            await self._enqueue_pacer((gen, "frame", frame))

    async def _enqueue_pacer(self, item: tuple[int, str, bytes]) -> None:
        await self.pcm_queue.put(item)

    async def _on_gemini_interrupted(self) -> None:
        logger.info("[%s] Gemini barge-in interrupted", self.session_id)
        await self.handle_abort()

    async def _on_gemini_turn_complete(self) -> None:
        self.touch()
        gen = self.turn_generation
        if self._pcm_remainder:
            pad_len = PCM_FRAME_BYTES_24K - len(self._pcm_remainder)
            frame = bytes(self._pcm_remainder) + (b"\x00" * pad_len)
            self._pcm_remainder.clear()
            await self._enqueue_pacer((gen, "frame", frame))
        await self._enqueue_pacer((gen, "end", b""))

        await self._flush_input_subtitle()
        if self._output_subtitle_buf.strip():
            final_text = dedupe_repeated_reply(self._output_subtitle_buf)
            if self._pinned_emotion is not None:
                if not self._turn_emotion_locked and is_release_emotion_request(self._last_user_text):
                    self._pinned_emotion = None
                    await self._send_emotion("neutral", force=True, hold=False)
            elif not self._turn_emotion_locked:
                emo = classify_emotion(final_text, self._last_user_text)
                if emo != "neutral":
                    await self._send_emotion(emo, hold=False)
                elif self._last_sent_emotion != "neutral":
                    await self._send_emotion("neutral", hold=False)
            await ui_hub.broadcast(
                {
                    "type": "transcript",
                    "role": "assistant",
                    "text": final_text,
                    "session_id": self.session_id,
                }
            )
            self._output_subtitle_buf = ""
        self._turn_emotion_locked = False
        self._last_emotion_check_len = 0
        self._last_user_text = ""

    async def _flush_input_subtitle(self) -> None:
        clean_in = self._input_subtitle_buf.strip()
        if clean_in:
            self._input_subtitle_buf = ""
            self._last_user_text = clean_in
            await ui_hub.broadcast(
                {
                    "type": "transcript",
                    "role": "user",
                    "text": clean_in,
                    "partial": False,
                    "session_id": self.session_id,
                }
            )
        else:
            self._input_subtitle_buf = ""

    async def _on_gemini_input_transcript(self, text: str) -> None:
        self.touch()
        text = _CTRL_TOKEN_RE.sub("", text)
        if not text:
            return
        self._input_subtitle_buf += text
        clean = self._input_subtitle_buf.strip()
        if clean:
            self._last_user_text = clean
            await self.send_json({"session_id": self.session_id, "type": "stt", "text": clean})

    async def _on_gemini_output_transcript(self, text: str) -> None:
        self.touch()
        text = _CTRL_TOKEN_RE.sub("", text)
        if not text:
            return
        await self._flush_input_subtitle()
        self._output_subtitle_buf = dedupe_transcript_append(self._output_subtitle_buf, text)
        clean = self._output_subtitle_buf.strip()
        if clean:
            if self._pinned_emotion is None and not self._turn_emotion_locked and len(clean) >= 12 and (
                (len(clean) - self._last_emotion_check_len) >= 18 or self._last_sent_emotion == "neutral"
            ):
                self._last_emotion_check_len = len(clean)
                emo = classify_emotion(clean, self._last_user_text)
                if emo != "neutral":
                    await self._send_emotion(emo, hold=False)

    async def _on_gemini_text(self, text: str) -> None:
        self.touch()

    async def _on_gemini_error(self, message: str) -> None:
        recoverable = any(code in message for code in ("(1007)", "(1006)", "(1011)"))
        if recoverable and not self._closed:
            if not self._reconnecting_gemini:
                logger.warning("[%s] Recoverable Gemini error, reconnecting: %s", self.session_id, message)
                self._reconnecting_gemini = True
                self._reconnect_task = asyncio.create_task(self._reconnect_gemini_session(message))
            return
        await ui_hub.broadcast({"type": "error", "message": message, "session_id": self.session_id})
        await self.send_json(
            {
                "session_id": self.session_id,
                "type": "alert",
                "status": "Lỗi Gemini",
                "message": message[:120],
                "emotion": "sad",
            }
        )

    async def _reconnect_gemini_session(self, reason: str) -> None:
        try:
            if self._closed:
                return
            if self.gemini is not None:
                await self.gemini.close()
                self.gemini = None
            cfg = config_store.get()
            all_decls = [
                SET_ROBOT_EMOTION_TOOL_DECL,
                PLAY_MUSIC_TOOL_DECL,
                STOP_MUSIC_TOOL_DECL,
            ] + self.mcp.gemini_function_declarations()
            self.gemini = self._build_gemini_session(cfg, all_decls)
            await self.gemini.connect()
            self._gemini_idle_closed = False
            logger.info("[%s] Gemini Live reconnected automatically after: %s", self.session_id, reason)
            if self._pinned_emotion:
                await self._send_emotion(self._pinned_emotion, force=True, hold=True)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            logger.warning("[%s] Auto-reconnect failed: %s", self.session_id, exc)
            await ui_hub.broadcast({"type": "error", "message": f"{reason} (reconnect failed: {exc})", "session_id": self.session_id})
        finally:
            self._reconnecting_gemini = False

    async def _on_gemini_inactivity_close(self) -> None:
        if self.speaking or self.music_playing or not self.pcm_queue.empty():
            logger.info(
                "[%s] Gemini closed due to inactivity while playback is active; waiting for drain",
                self.session_id,
            )
            self._gemini_idle_closed = True
            return
        logger.info("[%s] Gemini closed due to inactivity, returning robot to standby", self.session_id)
        with contextlib.suppress(Exception):
            await self.ws.close(code=1000, reason="Gemini idle timeout")

    async def _on_gemini_tool_call(self, calls: list[dict[str, Any]]) -> None:
        self.touch()
        self.active_tool_calls += 1
        try:
            responses: list[dict[str, Any]] = []
            for call in calls:
                call_id = str(call.get("id") or "")
                name = str(call.get("name") or "")
                args = call.get("args") or {}
                logger.info("[%s] Tool call: %s(%s)", self.session_id, name, args)
                await ui_hub.broadcast(
                    {
                        "type": "tool",
                        "name": name,
                        "args": args,
                        "session_id": self.session_id,
                    }
                )
                if name == "set_robot_emotion":
                    args_dict = args if isinstance(args, dict) else {}
                    requested = str(args_dict.get("emotion") or "neutral").strip().lower()
                    hold_arg = args_dict.get("hold")
                    if requested in VALID_EMOTIONS:
                        if requested == "neutral" or hold_arg is False:
                            self._pinned_emotion = None
                        elif hold_arg is True or is_hold_emotion_request(self._last_user_text):
                            self._pinned_emotion = requested
                        self._turn_emotion_locked = True
                        await self._send_emotion(requested, force=False, hold=(self._pinned_emotion is not None))
                        if not self.speaking and self._pinned_emotion is None and requested != "neutral":
                            self._schedule_emotion_reset(3.0)
                        output: Any = {
                            "ok": True,
                            "emotion": requested,
                            "holding": self._pinned_emotion is not None,
                        }
                    else:
                        output = {"ok": False, "error": f"Unsupported emotion: {requested}"}
                elif name == "play_music":
                    args_dict = args if isinstance(args, dict) else {}
                    query = str(args_dict.get("query") or "").strip()
                    source = str(args_dict.get("source") or "auto").strip().lower()
                    output = await self.start_music(query, source=source)
                elif name == "stop_music":
                    output = await self.stop_music(send_stop=True)
                else:
                    if self._pinned_emotion is None and name in _THINKING_MCP_TOOLS:
                        await self._send_emotion("thinking", hold=False)
                    if name in _BOARD_MCP_TOOLS:
                        self._turn_emotion_locked = True
                    try:
                        output = await self.mcp.call_tool(name, args)
                        logger.info("[%s] Tool call %s -> %s", self.session_id, name, output)
                        if name in _BOARD_MCP_TOOLS:
                            await self.sync_board_from_output(output)
                    except Exception as exc:
                        logger.warning("[%s] Tool call %s failed: %s", self.session_id, name, exc)
                        output = {"error": str(exc)}
                    if (
                        name in ("self__camera__close_viewfinder", "self.camera.close_viewfinder")
                        and self._pinned_emotion is None
                        and self._last_sent_emotion == "thinking"
                    ):
                        await self._send_emotion("neutral", hold=False)
                resp_item: dict[str, Any] = {
                    "id": call_id,
                    "name": name,
                    "response": {"output": output},
                }
                if name == "set_robot_emotion" or (name == "play_music" and isinstance(output, dict) and output.get("ok")):
                    resp_item["scheduling"] = "SILENT"
                responses.append(resp_item)
            if self.gemini and self.gemini.is_connected and responses:
                await self.gemini.send_tool_responses(responses)
        finally:
            self.active_tool_calls = max(0, self.active_tool_calls - 1)

    def _build_gemini_session(self, cfg: dict[str, Any], all_decls: list[dict[str, Any]]) -> GeminiLiveSession:
        return GeminiLiveSession(
            api_key=cfg["api_key"],
            model=cfg["live_model"],
            voice_name=cfg["voice_name"],
            system_prompt=cfg["system_prompt"],
            silence_duration_ms=cfg["silence_duration_ms"],
            prefix_padding_ms=cfg["prefix_padding_ms"],
            function_declarations=all_decls,
            response_modalities=["AUDIO"],
            on_audio=self._on_gemini_audio,
            on_input_transcript=self._on_gemini_input_transcript,
            on_output_transcript=self._on_gemini_output_transcript,
            on_text=self._on_gemini_text,
            on_interrupted=self._on_gemini_interrupted,
            on_turn_complete=self._on_gemini_turn_complete,
            on_tool_call=self._on_gemini_tool_call,
            on_error=self._on_gemini_error,
            on_inactivity_close=self._on_gemini_inactivity_close,
        )

    def enqueue_mic_pcm(self, pcm: bytes) -> None:
        if self._closed or not pcm:
            return
        if self._mic_in_queue.full():
            with contextlib.suppress(asyncio.QueueEmpty):
                self._mic_in_queue.get_nowait()
        with contextlib.suppress(asyncio.QueueFull):
            self._mic_in_queue.put_nowait(pcm)

    async def _mic_forward_loop(self) -> None:
        buf = bytearray()
        try:
            while not self._closed:
                try:
                    chunk = await asyncio.wait_for(self._mic_in_queue.get(), timeout=0.04)
                except asyncio.TimeoutError:
                    chunk = b""

                should_drop = (
                    self.speaking
                    or self.active_tool_calls > 0
                    or time.monotonic() < self._text_send_until
                    or not (self.gemini and self.gemini.is_connected)
                )
                if should_drop:
                    buf.clear()
                    continue

                if chunk:
                    buf.extend(chunk)

                if len(buf) >= 1920 or (not chunk and len(buf) > 0):
                    payload = bytes(buf)
                    buf.clear()
                    if (
                        self.gemini
                        and self.gemini.is_connected
                        and not self.speaking
                        and self.active_tool_calls == 0
                        and time.monotonic() >= self._text_send_until
                    ):
                        try:
                            await self.gemini.send_audio_pcm16(payload, sample_rate=16000)
                        except Exception as exc:
                            logger.debug("[%s] Mic forward skipped: %s", self.session_id, exc)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            logger.debug("[%s] Mic forward loop ended: %s", self.session_id, exc)

    async def start_services(self) -> None:
        self._pacer_task = asyncio.create_task(self._audio_pacer_loop())
        self._mic_task = asyncio.create_task(self._mic_forward_loop())
        self._watchdog_task = asyncio.create_task(self._idle_watchdog_loop())

        vision_url = f"http://{self.host}/vision/explain"
        logger.info("[%s] Initializing MCP with vision_url=%s", self.session_id, vision_url)
        try:
            await self.mcp.initialize_and_discover(vision_url=vision_url, vision_token=self.session_id)
        except Exception as exc:
            logger.warning("[%s] MCP discovery skipped/failed: %s", self.session_id, exc)

        cfg = config_store.get()
        if not cfg["api_key"]:
            await self.send_json(
                {
                    "session_id": self.session_id,
                    "type": "alert",
                    "status": "Thiếu API Key",
                    "message": "Mở http://" + self.host + " để nhập Gemini API Key",
                    "emotion": "neutral",
                }
            )
            raise RuntimeError("Missing GEMINI_API_KEY")

        all_decls = [
            SET_ROBOT_EMOTION_TOOL_DECL,
            PLAY_MUSIC_TOOL_DECL,
            STOP_MUSIC_TOOL_DECL,
        ] + self.mcp.gemini_function_declarations()
        self.gemini = self._build_gemini_session(cfg, all_decls)
        await self.gemini.connect()
        self._gemini_idle_closed = False
        await ui_hub.broadcast(
            {
                "type": "status",
                "connected": True,
                "session_id": self.session_id,
                "device_id": self.device_id,
                "tools": len(self.mcp.tools),
                "model": cfg["live_model"],
            }
        )
        if self._pending_detect_texts:
            pending = list(self._pending_detect_texts)
            self._pending_detect_texts.clear()
            for det_text in pending:
                await self._dispatch_detect_to_gemini(det_text)
        if any(t.mcp_name == "self.focus.status" for t in self.mcp.tools):
            asyncio.create_task(self._sync_initial_board_status())

    async def _sync_initial_board_status(self) -> None:
        if self._closed:
            return
        try:
            async with self._board_mcp_lock:
                if self._closed:
                    return
                st_out = await self.mcp.call_tool("self.focus.status", {}, timeout=3.0)
                await self.sync_board_from_output(st_out)
        except Exception as exc:
            logger.debug("[%s] Initial board status sync skipped: %s", self.session_id, exc or type(exc).__name__)

    @staticmethod
    def _parse_focus_break_minutes(det_text: str) -> int:
        if "|break=" in det_text:
            raw = det_text.split("|break=", 1)[1].strip()
            with contextlib.suppress(ValueError):
                return max(0, min(60, int(raw)))
        return 5

    async def handle_detect_event(self, det_text: str) -> None:
        if det_text.startswith("Hết giờ nghỉ"):
            self.focus_active = False
            await self.broadcast_board_state()
            return
        if det_text == "Hết giờ" or det_text.startswith("Hết giờ|"):
            break_min = self._parse_focus_break_minutes(det_text)
            self.focus_active = break_min > 0
            await self.broadcast_board_state()
            self._pinned_emotion = None
            self._turn_emotion_locked = True
            self._fast_emotion_reset = True
            await self._send_emotion("happy", force=True, hold=False)
        elif det_text.startswith("Nhắc hẹn:"):
            self.note_text = ""
            self.note_remind_at = ""
            await self.broadcast_board_state()
        else:
            return

        if self.gemini and self.gemini.is_connected:
            await self._dispatch_detect_to_gemini(det_text)
        else:
            self._pending_detect_texts.append(det_text)

    async def _dispatch_detect_to_gemini(self, det_text: str) -> None:
        if not (self.gemini and self.gemini.is_connected):
            return
        if det_text == "Hết giờ" or det_text.startswith("Hết giờ|"):
            break_min = self._parse_focus_break_minutes(det_text)
            self._pinned_emotion = None
            self._turn_emotion_locked = True
            self._fast_emotion_reset = True
            self._text_send_until = time.monotonic() + 1.5
            await self._send_emotion("happy", force=True, hold=False)
            if break_min > 0:
                prompt = (
                    f"Hết giờ tập trung Pomodoro rồi! Hãy chúc mừng tôi hoàn thành phiên tập trung thật ngắn gọn, "
                    f"hào hứng bằng tiếng Việt (1-2 câu) và nhắc tôi nghỉ giải lao {break_min} phút. Không cần gọi tool."
                )
            else:
                prompt = (
                    "Hết giờ tập trung Pomodoro rồi! Hãy chúc mừng tôi hoàn thành phiên tập trung thật ngắn gọn, "
                    "hào hứng bằng tiếng Việt (1-2 câu). Không nhắc nghỉ giải lao và không cần gọi tool."
                )
            await self.gemini.send_client_text(prompt, end_of_turn=True)
        elif det_text.startswith("Nhắc hẹn:"):
            note_body = det_text[len("Nhắc hẹn:") :].strip()
            self._text_send_until = time.monotonic() + 1.5
            await self.gemini.send_client_text(
                f"Đến giờ nhắc hẹn rồi! Hãy nhắc người dùng thật ngắn gọn, tự nhiên bằng tiếng Việt: {note_body}",
                end_of_turn=True,
            )

    async def _audio_pacer_loop(self) -> None:
        target_lead_sec = 0.48
        refill_floor_sec = 0.42
        refill_interval_sec = 0.012
        turn_play_start = 0.0
        sent_audio_sec = 0.0
        try:
            while not self._closed:
                gen, kind, payload = await self.pcm_queue.get()
                if gen != self.turn_generation:
                    continue

                if kind == "frame":
                    if not self.speaking:
                        self._cancel_emotion_reset()
                        self.speaking = True
                        await self.send_json(
                            {"session_id": self.session_id, "type": "tts", "state": "start"}
                        )
                        if not self._turn_emotion_locked and self._pinned_emotion is None:
                            if is_greeting_request(self._last_user_text):
                                self._turn_emotion_locked = True
                                await self._send_emotion("greeting", force=True, hold=False)
                            else:
                                hint_emo = classify_emotion(self._output_subtitle_buf, self._last_user_text)
                                if hint_emo != "neutral":
                                    await self._send_emotion(hint_emo, hold=False)
                                elif self._last_sent_emotion != "neutral":
                                    await self._send_emotion("neutral", hold=False)
                        # Give ESP32 main task 60ms to wake I2S TX and update emotion before PCM arrives
                        await asyncio.sleep(0.06)
                        if gen != self.turn_generation or self._closed:
                            continue
                        # Send 2 silent 25ms lead-in frames so MAX98357A wakes cleanly before speech
                        silence_frame = b"\x00" * PCM_FRAME_BYTES_24K
                        for _ in range(2):
                            await self.send_binary(silence_frame)
                            await asyncio.sleep(refill_interval_sec)
                            if gen != self.turn_generation or self._closed:
                                break
                        if gen != self.turn_generation or self._closed:
                            continue
                        turn_play_start = time.perf_counter()
                        sent_audio_sec = 0.0

                    now = time.perf_counter()
                    lead_sec = sent_audio_sec - (now - turn_play_start)
                    if lead_sec < -0.05:
                        turn_play_start = now - sent_audio_sec

                    await self.send_binary(payload)
                    sent_audio_sec += PCM_FRAME_DURATION_SEC
                    now = time.perf_counter()
                    lead_sec = sent_audio_sec - (now - turn_play_start)
                    if lead_sec < refill_floor_sec:
                        await asyncio.sleep(refill_interval_sec)
                    else:
                        sleep_sec = (turn_play_start + sent_audio_sec - target_lead_sec) - now
                        if sleep_sec > 0.002:
                            await asyncio.sleep(sleep_sec)

                elif kind == "end":
                    if self.speaking and gen == self.turn_generation:
                        remaining_lead = max(0.0, sent_audio_sec - (time.perf_counter() - turn_play_start))
                        drain_wait = max(0.35, min(0.85, remaining_lead + 0.18))
                        await asyncio.sleep(drain_wait)
                        if gen == self.turn_generation:
                            self.speaking = False
                            await self.send_json(
                                {"session_id": self.session_id, "type": "tts", "state": "stop"}
                            )
                            if self._pinned_emotion is None and self._last_sent_emotion != "neutral":
                                reset_delay = 0.8 if self._fast_emotion_reset else 3.0
                                self._fast_emotion_reset = False
                                self._schedule_emotion_reset(reset_delay)
                            else:
                                self._fast_emotion_reset = False
                            if self._gemini_idle_closed and not self.music_playing and not self._closed:
                                logger.info("[%s] Playback drained after Gemini idle close, returning to standby", self.session_id)
                                with contextlib.suppress(Exception):
                                    await self.ws.close(code=1000, reason="Gemini idle timeout after playback")
        except asyncio.CancelledError:
            raise
        except Exception:
            logger.exception("[%s] Audio pacer error", self.session_id)

    async def _idle_watchdog_loop(self) -> None:
        try:
            while not self._closed:
                await asyncio.sleep(5.0)
                timeout_sec = config_store.get()["idle_timeout_sec"]
                if (
                    not self.speaking
                    and not self.music_playing
                    and (time.monotonic() - self.last_activity) > timeout_sec
                ):
                    logger.info("[%s] Idle timeout (%ds), closing channel", self.session_id, timeout_sec)
                    with contextlib.suppress(Exception):
                        await self.ws.close(code=1000, reason="Idle timeout")
                    break
        except asyncio.CancelledError:
            raise
        except Exception:
            pass

    async def trigger_direct_capture(self) -> None:
        self.direct_photo_in_flight = True
        try:
            await self.mcp.call_tool("self.camera.take_photo", {"question": ""})
        except Exception as exc:
            logger.warning("[%s] Direct capture failed: %s", self.session_id, exc)
        finally:
            self.direct_photo_in_flight = False

    async def close(self) -> None:
        if self._cleaned_up:
            return
        self._cleaned_up = True
        self._closed = True
        active_sessions.pop(self.session_id, None)
        self._cancel_emotion_reset()
        await self.music_player.stop()
        self.mcp.cancel_all()
        current_task = asyncio.current_task()
        if self._reconnect_task is not None and self._reconnect_task is not current_task:
            self._reconnect_task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await self._reconnect_task
        if self._pacer_task is not None and self._pacer_task is not current_task:
            self._pacer_task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await self._pacer_task
        if self._mic_task is not None and self._mic_task is not current_task:
            self._mic_task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await self._mic_task
        if self._watchdog_task is not None and self._watchdog_task is not current_task:
            self._watchdog_task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await self._watchdog_task
        if self.gemini is not None:
            await self.gemini.close()
        await ui_hub.broadcast({"type": "status", "connected": False, "session_id": self.session_id})


active_sessions: dict[str, DeviceSession] = {}


def get_target_session(token: str = "") -> DeviceSession | None:
    clean = token.replace("Bearer ", "").strip()
    if clean and clean in active_sessions:
        return active_sessions[clean]
    if active_sessions:
        # Fallback to most recently created active session
        return list(active_sessions.values())[-1]
    return None


@app.get("/")
async def index() -> FileResponse:
    return FileResponse(str(STATIC_DIR / "index.html"))


@app.api_route("/ota/", methods=["GET", "POST"])
@app.api_route("/ota", methods=["GET", "POST"])
async def ota_endpoint(request: Request) -> JSONResponse:
    host = _resolve_host_with_port(request.headers, request.scope)
    proto = request.headers.get("x-forwarded-proto", "http").lower()
    ws_scheme = "wss" if proto == "https" else "ws"
    now_ms = int(time.time() * 1000)
    return JSONResponse(
        {
            "websocket": {
                "url": f"{ws_scheme}://{host}/ws",
                "token": "",
                "version": 1,
            },
            "server_time": {
                "timestamp": now_ms,
                "timezone_offset": 420,
            },
        }
    )


@app.websocket("/ws")
async def device_ws(ws: WebSocket) -> None:
    await ws.accept()
    host = _resolve_host_with_port(ws.headers, ws.scope)
    device_id = ws.headers.get("device-id") or ws.query_params.get("device_id") or "esp32-s3-cam"
    client_id = ws.headers.get("client-id") or ws.query_params.get("client_id") or "marcus"
    session_id = uuid.uuid4().hex[:12]

    try:
        first_msg = await asyncio.wait_for(ws.receive(), timeout=10.0)
        raw_text = first_msg.get("text")
        if not raw_text:
            await ws.close(code=1003, reason="Expected JSON hello")
            return
        hello = json.loads(raw_text)
        if hello.get("type") != "hello":
            await ws.close(code=1002, reason="First message must be hello")
            return
    except Exception as exc:
        logger.warning("Failed reading hello: %s", exc)
        with contextlib.suppress(Exception):
            await ws.close(code=1002)
        return

    client_audio = hello.get("audio_params") or {}
    client_format = str(client_audio.get("format") or "opus").lower()
    if client_format != "pcm":
        logger.warning("Client requested unsupported format=%s (expected pcm)", client_format)

    # Evict any stale active session from the same device_id
    for old_id, old_sess in list(active_sessions.items()):
        if old_sess.device_id == device_id:
            active_sessions.pop(old_id, None)
            logger.info("[%s] Evicting duplicate session [%s] for device %s", session_id, old_id, device_id)
            asyncio.create_task(old_sess.close())
            with contextlib.suppress(Exception):
                await old_sess.ws.close(code=1000, reason="Replaced by newer session")

    session = DeviceSession(
        session_id=session_id,
        device_id=device_id,
        client_id=client_id,
        ws=ws,
        host=host,
    )
    active_sessions[session_id] = session

    # Reply immediately with server hello so ESP32 finishes OpenAudioChannel()
    await session.send_json(
        {
            "type": "hello",
            "transport": "websocket",
            "session_id": session_id,
            "audio_params": {
                "format": "pcm" if client_format == "pcm" else "opus",
                "sample_rate": 24000,
                "channels": 1,
                "frame_duration": PCM_FRAME_DURATION_MS if client_format == "pcm" else 20,
            },
        }
    )

    startup_task = asyncio.create_task(session.start_services())

    try:
        while True:
            msg = await ws.receive()
            if msg["type"] == "websocket.disconnect":
                break

            if msg.get("bytes") is not None:
                pcm_in = msg["bytes"]
                session.enqueue_mic_pcm(pcm_in)
                continue

            text_data = msg.get("text")
            if not text_data:
                continue

            session.touch()
            try:
                data = json.loads(text_data)
            except Exception:
                continue

            msg_type = data.get("type")
            if msg_type == "mcp":
                payload = data.get("payload")
                if isinstance(payload, dict):
                    session.mcp.handle_incoming_payload(payload)
            elif msg_type == "abort":
                logger.info("[%s] ESP32 abort speaking", session_id)
                await session.handle_abort()
            elif msg_type == "listen":
                state = data.get("state")
                if state == "detect":
                    det_text = str(data.get("text") or "").strip()
                    logger.info("[%s] Listen detect: %s", session_id, det_text)
                    if det_text == "Chụp ảnh đi":
                        asyncio.create_task(session.trigger_direct_capture())
                    else:
                        await session.handle_detect_event(det_text)
                elif state == "stop":
                    logger.debug("[%s] Listen stop", session_id)
            elif msg_type == "goodbye":
                break

    except WebSocketDisconnect:
        pass
    except Exception as exc:
        logger.warning("[%s] WS loop ended: %s", session_id, exc)
    finally:
        startup_task.cancel()
        with contextlib.suppress(asyncio.CancelledError, Exception):
            await startup_task
        active_sessions.pop(session_id, None)
        await session.close()


@app.post("/vision/explain")
async def vision_explain(
    request: Request,
    question: str = Form(""),
    file: UploadFile = File(...),
) -> JSONResponse:
    jpeg_bytes = await file.read()
    if not jpeg_bytes:
        return JSONResponse({"success": False, "text": "Ảnh rỗng"}, status_code=400)

    auth = request.headers.get("authorization", "")
    session = get_target_session(auth)
    cfg = config_store.get()
    q_clean = question.strip() or "Hãy mô tả ngắn gọn đồ vật hoặc nội dung chính trong ảnh bằng tiếng Việt."

    analysis_text = ""
    live_connected = bool(session and session.gemini and session.gemini.is_connected)
    use_rest_vision = bool(
        cfg["api_key"]
        and (
            cfg["vision_mode"] == "hybrid_flash"
            or not live_connected
            or (session is not None and session.active_tool_calls > 0)
        )
    )
    if use_rest_vision:
        try:
            analysis_text = await analyze_image_rest(
                api_key=cfg["api_key"],
                vision_model=cfg["vision_model"],
                jpeg_bytes=jpeg_bytes,
                question=q_clean,
            )
            logger.info("Gemini Vision analysis: %s", analysis_text[:180])
        except Exception as exc:
            logger.warning("REST vision analysis failed: %s", exc)

    if live_connected and session is not None and session.gemini is not None:
        await session.gemini.send_image_jpeg(jpeg_bytes)
        if session.direct_photo_in_flight or session.active_tool_calls == 0:
            if analysis_text:
                prompt_msg = (
                    f"Ảnh camera vừa chụp cho yêu cầu: {q_clean}\n"
                    f"Kết quả phân tích ảnh chính xác: {analysis_text}\n"
                    "Hãy đọc hoặc tóm tắt ngắn gọn, tự nhiên cho người dùng bằng tiếng Việt dựa đúng trên kết quả trên, không bịa thêm."
                )
            else:
                prompt_msg = (
                    f"Ảnh camera vừa chụp cho yêu cầu: {q_clean}\n"
                    "Hãy nhìn ảnh vừa gửi và mô tả đúng sự thật bằng tiếng Việt thật ngắn gọn, không suy đoán vật không thấy."
                )
            await session.gemini.send_client_text(prompt_msg, end_of_turn=True)
            response_text = analysis_text or "Đã gửi ảnh lên Gemini Live để phân tích."
        else:
            response_text = (
                analysis_text
                or "Ảnh camera đã được gửi vào Gemini Live. Hãy mô tả đúng những gì thực sự thấy trong ảnh."
            )
    else:
        response_text = analysis_text or "Đã nhận ảnh nhưng chưa có phiên Gemini Live đang mở."

    latest_image.save(jpeg_bytes=jpeg_bytes, question=q_clean, analysis=response_text)
    await ui_hub.broadcast(
        {
            "type": "vision",
            "question": q_clean,
            "analysis": response_text,
            "size": len(jpeg_bytes),
        }
    )

    if analysis_text:
        return JSONResponse(
            {
                "success": True,
                "vision_analysis": response_text,
                "text": response_text,
                "instruction": "Hãy trả lời người dùng bằng tiếng Việt dựa ĐÚNG trên `vision_analysis` ở trên. Tuyệt đối không bịa thêm vật thể không có trong ảnh.",
            }
        )
    return JSONResponse({"success": True, "text": response_text})


@app.get("/api/latest-image")
async def get_latest_image() -> Response:
    if not latest_image.jpeg_bytes:
        return Response(status_code=204)
    return Response(content=latest_image.jpeg_bytes, media_type="image/jpeg")


@app.get("/api/config")
async def get_config() -> JSONResponse:
    return JSONResponse(config_store.get_public())


@app.post("/api/config")
async def update_config(request: Request) -> JSONResponse:
    body = await request.json()
    if not isinstance(body, dict):
        return JSONResponse({"error": "Invalid JSON body"}, status_code=400)
    updated = config_store.update(body)
    return JSONResponse(updated)


@app.get("/api/status")
async def get_status(request: Request) -> JSONResponse:
    host = _resolve_host_with_port(request.headers, request.scope)
    sessions_info = [
        {
            "session_id": s.session_id,
            "device_id": s.device_id,
            "tools": [t.mcp_name for t in s.mcp.tools],
            "gemini_connected": bool(s.gemini and s.gemini.is_connected),
            "speaking": s.speaking,
            "music_playing": s.music_playing,
            "music_title": s.music_title,
            "music_source": s.music_source,
            "clock_mode": s.clock_mode,
            "pc_monitor_mode": s.pc_monitor_mode,
            "note_text": s.note_text,
            "note_remind_at": s.note_remind_at,
            "focus_active": s.focus_active,
        }
        for s in active_sessions.values()
    ]
    return JSONResponse(
        {
            "ota_url": f"http://{host}/ota/",
            "ws_url": f"ws://{host}/ws",
            "vision_url": f"http://{host}/vision/explain",
            "connected_devices": sessions_info,
            "local_music": list_local_tracks(),
            "latest_image_ts": latest_image.timestamp_ms,
            "latest_image_question": latest_image.question,
        }
    )


@app.get("/api/test-key")
async def test_api_key(key: str = "") -> JSONResponse:
    cfg = config_store.get()
    api_key = key.strip() or cfg["api_key"]
    if not api_key:
        return JSONResponse({"ok": False, "error": "Chưa có Gemini API Key"}, status_code=400)
    try:
        models = await list_gemini_models(api_key)
        live_models = [m["name"] for m in models if m["bidi"]]
        return JSONResponse(
            {
                "ok": True,
                "total_models": len(models),
                "live_models": live_models,
                "models": models[:40],
            }
        )
    except Exception as exc:
        return JSONResponse({"ok": False, "error": str(exc)}, status_code=400)


@app.post("/api/chat-text")
async def chat_text(request: Request) -> JSONResponse:
    body = await request.json()
    text = str((body or {}).get("text") or "").strip()
    if not text:
        return JSONResponse({"ok": False, "error": "Nội dung rỗng"}, status_code=400)

    session = get_target_session()
    if session and session.gemini and session.gemini.is_connected:
        if session.music_playing:
            await session.stop_music(send_stop=True)
        session._last_user_text = text
        session._text_send_until = time.monotonic() + 1.0
        await ui_hub.broadcast({"type": "transcript", "role": "user", "text": text, "session_id": session.session_id})
        await session.gemini.send_client_text(text, end_of_turn=True)
        return JSONResponse({"ok": True, "mode": "device_live"})

    cfg = config_store.get()
    if not cfg["api_key"]:
        return JSONResponse({"ok": False, "error": "Chưa cấu hình API Key"}, status_code=400)

    import httpx

    url = f"https://generativelanguage.googleapis.com/v1beta/models/{cfg['vision_model']}:generateContent?key={cfg['api_key']}"
    payload = {
        "systemInstruction": {"parts": [{"text": cfg["system_prompt"]}]},
        "contents": [{"role": "user", "parts": [{"text": text}]}],
    }
    try:
        async with httpx.AsyncClient(timeout=20.0) as client:
            resp = await client.post(url, json=payload)
            resp.raise_for_status()
            data = resp.json()
        parts = (((data.get("candidates") or [{}])[0].get("content") or {}).get("parts")) or []
        reply = "\n".join(p.get("text", "") for p in parts if p.get("text")).strip()
        await ui_hub.broadcast({"type": "transcript", "role": "user", "text": text})
        await ui_hub.broadcast({"type": "transcript", "role": "assistant", "text": reply})
        return JSONResponse({"ok": True, "mode": "pc_rest", "reply": reply})
    except Exception as exc:
        return JSONResponse({"ok": False, "error": str(exc)}, status_code=400)


@app.get("/api/pc-stats")
async def get_pc_stats_api() -> JSONResponse:
    return JSONResponse(pc_monitor.get_stats())


@app.post("/api/pc-stats/push")
async def push_pc_stats_api(request: Request) -> JSONResponse:
    body = await request.json()
    if not isinstance(body, dict):
        return JSONResponse({"ok": False, "error": "Invalid JSON body"}, status_code=400)
    pc_monitor.update_pushed(body)
    return JSONResponse({"ok": True})


@app.post("/api/pc-monitor")
async def set_pc_monitor_api(request: Request) -> JSONResponse:
    body = await request.json()
    enabled = bool((body or {}).get("enabled", True))
    session = get_target_session()
    if session is None:
        return JSONResponse(
            {"ok": False, "error": "ESP32 đang ở chế độ chờ — bấm nút BOOT hoặc gọi 'Hi, ESP' trước khi bấm nút."},
            status_code=400,
        )
    try:
        async with session._board_mcp_lock:
            output = await session.mcp.call_tool("self.screen.set_pc_monitor", {"enabled": enabled}, timeout=8.0)
        await session.sync_board_from_output(output)
        return JSONResponse({"ok": True, "pc_monitor_mode": session.pc_monitor_mode, "result": output})
    except asyncio.TimeoutError:
        logger.warning("[%s] /api/pc-monitor timeout after 8s", session.session_id)
        return JSONResponse(
            {"ok": False, "error": "ESP32 phản hồi chậm (timeout 8s) — thử bấm lại nhé."},
            status_code=504,
        )
    except Exception as exc:
        err_msg = str(exc) or type(exc).__name__
        logger.warning("[%s] /api/pc-monitor failed: %s", session.session_id, err_msg)
        return JSONResponse({"ok": False, "error": err_msg}, status_code=400)


@app.post("/api/clock-mode")
async def set_clock_mode_api(request: Request) -> JSONResponse:
    body = await request.json()
    enabled = bool((body or {}).get("enabled", True))
    session = get_target_session()
    if session is None:
        return JSONResponse(
            {"ok": False, "error": "ESP32 đang ở chế độ chờ — bấm nút BOOT hoặc gọi 'Hi, ESP' trước khi bấm nút."},
            status_code=400,
        )
    try:
        async with session._board_mcp_lock:
            output = await session.mcp.call_tool("self.screen.set_clock_mode", {"enabled": enabled}, timeout=8.0)
        await session.sync_board_from_output(output)
        return JSONResponse({"ok": True, "clock_mode": session.clock_mode, "result": output})
    except asyncio.TimeoutError:
        logger.warning("[%s] /api/clock-mode timeout after 8s", session.session_id)
        return JSONResponse(
            {"ok": False, "error": "ESP32 phản hồi chậm (timeout 8s) — thử bấm lại nhé."},
            status_code=504,
        )
    except Exception as exc:
        err_msg = str(exc) or type(exc).__name__
        logger.warning("[%s] /api/clock-mode failed: %s", session.session_id, err_msg)
        return JSONResponse({"ok": False, "error": err_msg}, status_code=400)


@app.post("/api/note")
async def set_note_api(request: Request) -> JSONResponse:
    body = await request.json()
    text = str((body or {}).get("text") or "").strip()
    remind_at = str((body or {}).get("remind_at") or "").strip()
    duration_minutes = int((body or {}).get("duration_minutes") or 0)
    session = get_target_session()
    if session is None:
        return JSONResponse(
            {"ok": False, "error": "ESP32 đang ở chế độ chờ — bấm nút BOOT hoặc gọi 'Hi, ESP' trước khi bấm nút."},
            status_code=400,
        )
    try:
        async with session._board_mcp_lock:
            if text:
                output = await session.mcp.call_tool(
                    "self.screen.set_note",
                    {"text": text, "remind_at": remind_at, "duration_minutes": duration_minutes},
                    timeout=8.0,
                )
            else:
                output = await session.mcp.call_tool("self.screen.clear_note", {}, timeout=8.0)
        await session.sync_board_from_output(output)
        return JSONResponse(
            {"ok": True, "note_text": session.note_text, "note_remind_at": session.note_remind_at, "result": output}
        )
    except asyncio.TimeoutError:
        logger.warning("[%s] /api/note timeout after 8s", session.session_id)
        return JSONResponse(
            {"ok": False, "error": "ESP32 phản hồi chậm (timeout 8s) — thử bấm lại nhé."},
            status_code=504,
        )
    except Exception as exc:
        err_msg = str(exc) or type(exc).__name__
        logger.warning("[%s] /api/note failed: %s", session.session_id, err_msg)
        return JSONResponse({"ok": False, "error": err_msg}, status_code=400)


@app.post("/api/focus")
async def set_focus_api(request: Request) -> JSONResponse:
    body = await request.json()
    action = str((body or {}).get("action") or "start").strip().lower()
    work_minutes = max(1, min(120, int((body or {}).get("work_minutes") or 25)))
    raw_break = (body or {}).get("break_minutes")
    break_minutes = 5 if raw_break is None or raw_break == "" else max(0, min(60, int(raw_break)))
    session = get_target_session()
    if session is None:
        return JSONResponse(
            {"ok": False, "error": "ESP32 đang ở chế độ chờ — bấm nút BOOT hoặc gọi 'Hi, ESP' trước khi bấm nút."},
            status_code=400,
        )
    try:
        async with session._board_mcp_lock:
            if action == "stop":
                output = await session.mcp.call_tool("self.focus.stop", {}, timeout=8.0)
            else:
                output = await session.mcp.call_tool(
                    "self.focus.start",
                    {"work_minutes": work_minutes, "break_minutes": break_minutes, "check_interval_minutes": 5},
                    timeout=8.0,
                )
        await session.sync_board_from_output(output)
        return JSONResponse({"ok": True, "focus_active": session.focus_active, "result": output})
    except asyncio.TimeoutError:
        logger.warning("[%s] /api/focus (%s) timeout after 8s", session.session_id, action)
        return JSONResponse(
            {"ok": False, "error": "ESP32 phản hồi chậm (timeout 8s) — thử bấm lại nhé."},
            status_code=504,
        )
    except Exception as exc:
        err_msg = str(exc) or type(exc).__name__
        logger.warning("[%s] /api/focus (%s) failed: %s", session.session_id, action, err_msg)
        return JSONResponse({"ok": False, "error": err_msg}, status_code=400)


@app.get("/api/music/list")
async def music_list_api() -> JSONResponse:
    return JSONResponse(
        {
            "ok": True,
            "tracks": list_local_tracks(),
            "music_dir": str(MUSIC_DIR),
        }
    )


@app.post("/api/music/play")
async def music_play_api(request: Request) -> JSONResponse:
    body = await request.json()
    query = str((body or {}).get("query") or "").strip()
    source = str((body or {}).get("source") or "auto").strip().lower()
    session = get_target_session()
    if session is None:
        return JSONResponse(
            {"ok": False, "error": "ESP32 đang ở chế độ chờ — bấm nút BOOT hoặc gọi 'Hi, ESP' trước khi phát nhạc."},
            status_code=400,
        )
    res = await session.start_music(query, source=source)
    return JSONResponse(res, status_code=200 if res.get("ok") else 400)


@app.post("/api/music/stop")
async def music_stop_api() -> JSONResponse:
    session = get_target_session()
    if session is None:
        return JSONResponse({"ok": True, "playing": False, "stopped": False})
    res = await session.stop_music(send_stop=True)
    return JSONResponse(res)


@app.post("/api/music/upload")
async def music_upload_api(file: UploadFile = File(...)) -> JSONResponse:
    raw_name = Path(file.filename or "").name
    if not raw_name or ".." in raw_name:
        return JSONResponse({"ok": False, "error": "Tên file không hợp lệ."}, status_code=400)
    clean_name = re.sub(r'[<>:"/\\|?*]+', "_", raw_name).strip()
    ext = Path(clean_name).suffix.lower()
    if ext not in AUDIO_EXTS:
        return JSONResponse(
            {"ok": False, "error": f"Định dạng không hỗ trợ ({ext}). Hỗ trợ: {', '.join(sorted(AUDIO_EXTS))}"},
            status_code=400,
        )
    data = await file.read()
    if not data:
        return JSONResponse({"ok": False, "error": "File nhạc rỗng."}, status_code=400)
    MUSIC_DIR.mkdir(parents=True, exist_ok=True)
    target = MUSIC_DIR / clean_name
    target.write_bytes(data)
    return JSONResponse({"ok": True, "filename": clean_name, "tracks": list_local_tracks()})


@app.websocket("/ws-ui")
async def ui_websocket(ws: WebSocket) -> None:
    await ui_hub.register(ws)
    try:
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        pass
    finally:
        ui_hub.unregister(ws)
