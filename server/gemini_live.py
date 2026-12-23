from __future__ import annotations

import asyncio
import base64
import contextlib
import json
import logging
from typing import Any, Awaitable, Callable

import httpx
import websockets

logger = logging.getLogger("gemini_live")

GEMINI_WS_BASE = (
    "wss://generativelanguage.googleapis.com/ws/"
    "google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent"
)
GEMINI_REST_BASE = "https://generativelanguage.googleapis.com/v1beta"


async def list_gemini_models(api_key: str) -> list[dict[str, Any]]:
    url = f"{GEMINI_REST_BASE}/models"
    models: list[dict[str, Any]] = []
    page_token = ""
    async with httpx.AsyncClient(timeout=15.0) as client:
        for _ in range(10):
            params: dict[str, Any] = {"key": api_key, "pageSize": 1000}
            if page_token:
                params["pageToken"] = page_token
            resp = await client.get(url, params=params)
            resp.raise_for_status()
            data = resp.json()
            models.extend(data.get("models") or [])
            page_token = str(data.get("nextPageToken") or "").strip()
            if not page_token:
                break

    result: list[dict[str, Any]] = []
    for m in models:
        name = str(m.get("name") or "").replace("models/", "")
        methods = m.get("supportedGenerationMethods") or []
        result.append(
            {
                "name": name,
                "displayName": m.get("displayName", name),
                "methods": methods,
                "bidi": "bidiGenerateContent" in methods,
            }
        )
    return result


async def analyze_image_rest(
    api_key: str,
    vision_model: str,
    jpeg_bytes: bytes,
    question: str,
) -> str:
    url = f"{GEMINI_REST_BASE}/models/{vision_model}:generateContent?key={api_key}"
    user_q = question.strip() or "Hãy mô tả ngắn gọn đồ vật hoặc cảnh vật chính trong ảnh bằng tiếng Việt."
    prompt = (
        "Hãy quan sát THẬT KỸ bức ảnh từ camera robot và trả lời chính xác yêu cầu sau bằng tiếng Việt.\n"
        "Quy tắc bắt buộc:\n"
        "- Chỉ mô tả đúng những gì THỰC SỰ NHÌN THẤY rõ ràng trong ảnh.\n"
        "- Tuyệt đối KHÔNG suy đoán hay bịa thêm vật thể không có trong ảnh.\n"
        "- Nếu ảnh bị mờ, tối, lóa hoặc chỉ thấy một phần vật thể/bàn tay, hãy nói thật rõ điều đó.\n"
        f"- Yêu cầu: {user_q}"
    )

    def _build_payload(include_thinking: bool) -> dict[str, Any]:
        gen_cfg: dict[str, Any] = {
            "temperature": 0.1,
            "maxOutputTokens": 350,
        }
        if include_thinking:
            gen_cfg["thinkingConfig"] = {"thinkingBudget": 0}
        return {
            "contents": [
                {
                    "role": "user",
                    "parts": [
                        {"text": prompt},
                        {
                            "inline_data": {
                                "mime_type": "image/jpeg",
                                "data": base64.b64encode(jpeg_bytes).decode("ascii"),
                            }
                        },
                    ],
                }
            ],
            "generationConfig": gen_cfg,
        }

    async with httpx.AsyncClient(timeout=25.0) as client:
        resp = await client.post(url, json=_build_payload(include_thinking=True))
        if resp.status_code == 400:
            resp = await client.post(url, json=_build_payload(include_thinking=False))
        resp.raise_for_status()
        data = resp.json()
    candidates = data.get("candidates") or []
    if not candidates:
        return "Không phân tích được ảnh."
    parts = ((candidates[0].get("content") or {}).get("parts")) or []
    texts = [p.get("text", "") for p in parts if isinstance(p, dict) and p.get("text")]
    return "\n".join(texts).strip() or "Không có kết quả văn bản."


class GeminiLiveSession:
    def __init__(
        self,
        *,
        api_key: str,
        model: str,
        voice_name: str,
        system_prompt: str,
        silence_duration_ms: int = 350,
        prefix_padding_ms: int = 120,
        function_declarations: list[dict[str, Any]] | None = None,
        response_modalities: list[str] | None = None,
        on_audio: Callable[[bytes, int], Awaitable[None]] | None = None,
        on_input_transcript: Callable[[str], Awaitable[None]] | None = None,
        on_output_transcript: Callable[[str], Awaitable[None]] | None = None,
        on_text: Callable[[str], Awaitable[None]] | None = None,
        on_interrupted: Callable[[], Awaitable[None]] | None = None,
        on_turn_complete: Callable[[], Awaitable[None]] | None = None,
        on_tool_call: Callable[[list[dict[str, Any]]], Awaitable[None]] | None = None,
        on_error: Callable[[str], Awaitable[None]] | None = None,
        on_inactivity_close: Callable[[], Awaitable[None]] | None = None,
    ) -> None:
        self.api_key = api_key
        self.model = model
        self.voice_name = voice_name
        self.system_prompt = system_prompt
        self.silence_duration_ms = silence_duration_ms
        self.prefix_padding_ms = prefix_padding_ms
        self.function_declarations = function_declarations or []
        self.response_modalities = response_modalities or ["AUDIO"]

        self.on_audio = on_audio
        self.on_input_transcript = on_input_transcript
        self.on_output_transcript = on_output_transcript
        self.on_text = on_text
        self.on_interrupted = on_interrupted
        self.on_turn_complete = on_turn_complete
        self.on_tool_call = on_tool_call
        self.on_error = on_error
        self.on_inactivity_close = on_inactivity_close

        self._ws: Any = None
        self._recv_task: asyncio.Task[None] | None = None
        self._send_lock = asyncio.Lock()
        self._setup_event = asyncio.Event()
        self._closed = False
        self._turn_completed = False
        self._audio_streaming = False
        self.last_error: str = ""

    @property
    def is_connected(self) -> bool:
        return self._ws is not None and not self._closed

    async def connect(self, timeout: float = 12.0) -> None:
        if not self.api_key:
            raise RuntimeError("Chưa cấu hình GEMINI_API_KEY")

        ws_url = f"{GEMINI_WS_BASE}?key={self.api_key}"
        logger.info("Connecting Gemini Live model=%s voice=%s", self.model, self.voice_name)
        self._ws = await websockets.connect(
            ws_url,
            max_size=8 * 1024 * 1024,
            ping_interval=20,
            ping_timeout=20,
            open_timeout=timeout,
        )

        generation_cfg: dict[str, Any] = {
            "responseModalities": self.response_modalities,
            "maxOutputTokens": 4096,
        }
        if "2.5" in self.model:
            generation_cfg["thinkingConfig"] = {"thinkingBudget": 0}
        if "AUDIO" in self.response_modalities:
            generation_cfg["speechConfig"] = {
                "voiceConfig": {
                    "prebuiltVoiceConfig": {
                        "voiceName": self.voice_name,
                    }
                }
            }

        setup_body: dict[str, Any] = {
            "model": f"models/{self.model}",
            "generationConfig": generation_cfg,
            "realtimeInputConfig": {
                "automaticActivityDetection": {
                    "disabled": False,
                    "startOfSpeechSensitivity": "START_SENSITIVITY_HIGH",
                    "endOfSpeechSensitivity": "END_SENSITIVITY_HIGH",
                    "prefixPaddingMs": self.prefix_padding_ms,
                    "silenceDurationMs": self.silence_duration_ms,
                },
                "activityHandling": "START_OF_ACTIVITY_INTERRUPTS",
                "turnCoverage": "TURN_INCLUDES_ALL_INPUT",
            },
        }
        if "AUDIO" in self.response_modalities:
            setup_body["inputAudioTranscription"] = {}
            setup_body["outputAudioTranscription"] = {}

        if self.system_prompt:
            setup_body["systemInstruction"] = {
                "parts": [{"text": self.system_prompt}]
            }

        if self.function_declarations:
            setup_body["tools"] = [{"functionDeclarations": self.function_declarations}]

        self._recv_task = asyncio.create_task(self._recv_loop())
        await self._send_json({"setup": setup_body})
        await asyncio.wait_for(self._setup_event.wait(), timeout=timeout)
        if self.last_error:
            raise RuntimeError(self.last_error)
        logger.info("Gemini Live setupComplete received")

    async def _send_json(self, payload: dict[str, Any]) -> None:
        if self._ws is None or self._closed:
            return
        raw = json.dumps(payload, ensure_ascii=False)
        async with self._send_lock:
            if self._ws is not None and not self._closed:
                await self._ws.send(raw)

    async def send_audio_pcm16(self, pcm_bytes: bytes, sample_rate: int = 16000) -> None:
        if not pcm_bytes or not self.is_connected:
            return
        self._audio_streaming = True
        await self._send_json(
            {
                "realtimeInput": {
                    "audio": {
                        "mimeType": f"audio/pcm;rate={sample_rate}",
                        "data": base64.b64encode(pcm_bytes).decode("ascii"),
                    }
                }
            }
        )

    async def send_image_jpeg(self, jpeg_bytes: bytes) -> None:
        if not jpeg_bytes or not self.is_connected:
            return
        await self._send_json(
            {
                "realtimeInput": {
                    "video": {
                        "mimeType": "image/jpeg",
                        "data": base64.b64encode(jpeg_bytes).decode("ascii"),
                    }
                }
            }
        )

    async def send_client_text(self, text: str, end_of_turn: bool = True) -> None:
        if not text or not self.is_connected:
            return
        if self._audio_streaming:
            self._audio_streaming = False
            await self._send_json({"realtimeInput": {"audioStreamEnd": True}})
        # Use realtimeInput.text so audio streaming and text chat share the same realtime timeline
        # without triggering 1007 CONTENT_TYPE_AUDIO conflicts on native-audio models.
        await self._send_json(
            {
                "realtimeInput": {
                    "text": text,
                }
            }
        )

    async def send_tool_responses(self, responses: list[dict[str, Any]]) -> None:
        if not responses or not self.is_connected:
            return
        await self._send_json({"toolResponse": {"functionResponses": responses}})

    async def _recv_loop(self) -> None:
        assert self._ws is not None
        try:
            async for raw in self._ws:
                if isinstance(raw, bytes):
                    raw_str = raw.decode("utf-8", errors="ignore")
                else:
                    raw_str = raw
                try:
                    msg = json.loads(raw_str)
                except Exception:
                    continue

                if "setupComplete" in msg:
                    self._setup_event.set()
                    continue

                if "error" in msg:
                    err = msg["error"]
                    self.last_error = f"Gemini error: {err}"
                    logger.error(self.last_error)
                    self._setup_event.set()
                    if self.on_error:
                        await self.on_error(self.last_error)
                    continue

                tool_call = msg.get("toolCall")
                if isinstance(tool_call, dict):
                    calls = tool_call.get("functionCalls") or []
                    if calls and self.on_tool_call:
                        await self.on_tool_call(calls)

                sc = msg.get("serverContent")
                if not isinstance(sc, dict):
                    continue

                if sc.get("interrupted"):
                    self._turn_completed = False
                    if self.on_interrupted:
                        await self.on_interrupted()

                in_trans = sc.get("inputTranscription")
                if isinstance(in_trans, dict):
                    txt = str(in_trans.get("text") or "")
                    if txt and self.on_input_transcript:
                        await self.on_input_transcript(txt)

                out_trans = sc.get("outputTranscription")
                if isinstance(out_trans, dict):
                    txt = str(out_trans.get("text") or "")
                    if txt:
                        self._turn_completed = False
                        if self.on_output_transcript:
                            await self.on_output_transcript(txt)

                model_turn = sc.get("modelTurn")
                if isinstance(model_turn, dict):
                    for part in model_turn.get("parts") or []:
                        if not isinstance(part, dict):
                            continue
                        inline = part.get("inlineData")
                        if isinstance(inline, dict):
                            mime = str(inline.get("mimeType") or "")
                            b64 = inline.get("data") or ""
                            if mime.startswith("audio/pcm") and b64:
                                rate = 24000
                                if "rate=" in mime:
                                    try:
                                        rate = int(mime.split("rate=")[1].split(";")[0])
                                    except Exception:
                                        rate = 24000
                                pcm = base64.b64decode(b64)
                                if pcm:
                                    self._turn_completed = False
                                    if self.on_audio:
                                        await self.on_audio(pcm, rate)
                        if isinstance(part.get("text"), str) and part["text"].strip():
                            self._turn_completed = False
                            if self.on_text:
                                await self.on_text(part["text"].strip())

                if sc.get("turnComplete") or sc.get("generationComplete"):
                    if not self._turn_completed:
                        self._turn_completed = True
                        if self.on_turn_complete:
                            await self.on_turn_complete()

        except websockets.exceptions.ConnectionClosed as exc:
            self.last_error = f"Gemini WS closed ({exc.code}): {exc.reason}"
            logger.info(self.last_error)
            self._setup_event.set()
            is_inactivity = exc.code == 1008 and "inactivity" in str(exc.reason or "").lower()
            if is_inactivity:
                if not self._closed and self.on_inactivity_close:
                    await self.on_inactivity_close()
            elif not self._closed and self.on_error and exc.code not in (1000, 1001):
                await self.on_error(self.last_error)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            self.last_error = f"Gemini recv exception: {exc}"
            logger.exception("Gemini receive loop failed")
            self._setup_event.set()
            if not self._closed and self.on_error:
                await self.on_error(self.last_error)

    async def close(self) -> None:
        self._closed = True
        self._setup_event.set()
        if self._recv_task is not None:
            self._recv_task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await self._recv_task
            self._recv_task = None
        if self._ws is not None:
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await self._ws.close()
            self._ws = None
