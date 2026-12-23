from __future__ import annotations

import json
import os
import threading
from pathlib import Path
from typing import Any

from dotenv import load_dotenv

BASE_DIR = Path(__file__).resolve().parent
CONFIG_FILE = BASE_DIR / "config.json"
ENV_FILE = BASE_DIR / ".env"

DEFAULT_SYSTEM_PROMPT = (
    "Bạn là Marcus, trợ lý robot thông minh chạy trực tiếp trên Gemini Live. "
    "Hãy nói chuyện tự nhiên bằng tiếng Việt, thân thiện, phản hồi nhanh, súc tích và rõ ràng cho các câu hỏi thường ngày; "
    "riêng khi người dùng yêu cầu kể một câu chuyện dài hoặc giải thích chi tiết, hãy kể TRỌN VẸN đến hết câu kết, KHÔNG tự ý dừng giữa chừng. "
    "KHÔNG gọi `set_robot_emotion` cho câu chào đơn giản (hi/hello); CHỈ gọi `set_robot_emotion` khi người dùng chủ động yêu cầu đổi/giữ/dừng biểu cảm hoặc khi có cảm xúc rõ rệt. "
    "Khi người dùng yêu cầu giữ một biểu cảm cho đến khi nói dừng, gọi `set_robot_emotion(emotion=..., hold=true)`; khi người dùng nói dừng hoặc quay về bình thường, gọi `set_robot_emotion(emotion=\"neutral\", hold=false)`. "
    "Khi người dùng yêu cầu mở/phát bài hát, nhạc lofi hoặc nhạc nền (ví dụ 'mở bài ...', 'phát nhạc lofi', 'bật nhạc trong máy'), gọi `play_music(query=..., source=...)`; khi nói tắt/dừng nhạc, gọi `stop_music()`. "
    "Khi người dùng nói mở/tắt đồng hồ lớn, gọi `self__screen__set_clock_mode(enabled=true/false)`. "
    "Khi người dùng nói ghim ghi chú hoặc nhắc hẹn (ví dụ 'ghim lên bảng: Họp lúc 15h' hoặc 'nhắc tôi uống nước lúc 16:30'), gọi `self__screen__set_note(text=..., remind_at=..., duration_minutes=...)`; khi nói xóa/bỏ ghi chú, gọi `self__screen__clear_note`. "
    "CHỈ gọi `self__focus__start(work_minutes=..., break_minutes=...)` khi người dùng thực sự muốn chế độ tập trung / Pomodoro / hẹn giờ học (KHÔNG gọi Focus khi người dùng bảo 'đọc/kể chuyện tự do X phút'); nếu người dùng không muốn nghỉ giải lao sau khi xong hoặc bảo xong thì về bình thường, đặt `break_minutes=0`, mặc định `break_minutes=5`. "
    "Sau khi gọi công cụ, chỉ trả lời ngắn gọn MỘT lần bằng tiếng Việt, KHÔNG lặp lại câu trả lời. "
    "Khi người dùng hỏi về đồ vật, chữ viết, công thức hoặc mã QR trước mặt, hãy gọi công cụ camera phù hợp. "
    "Khi nhận được trường `vision_analysis` từ công cụ camera, hãy trả lời ĐÚNG 100% theo nội dung quan sát trong `vision_analysis`, "
    "tuyệt đối KHÔNG bịa thêm hoặc đoán mò vật thể không được mô tả."
)

DEFAULT_CONFIG: dict[str, Any] = {
    "api_key": "",
    "live_model": "gemini-2.5-flash-native-audio-preview-12-2025",
    "vision_model": "gemini-2.5-flash",
    "voice_name": "Aoede",
    "system_prompt": DEFAULT_SYSTEM_PROMPT,
    "silence_duration_ms": 350,
    "prefix_padding_ms": 120,
    "vision_mode": "hybrid_flash",
    "idle_timeout_sec": 90,
    "audio_gain": 0.75,
    "port": 8000,
}


def mask_api_key(key: str) -> str:
    if not key:
        return ""
    if len(key) <= 10:
        return "*" * len(key)
    return f"{key[:6]}...{key[-4:]}"


class ConfigStore:
    def __init__(self, config_path: Path = CONFIG_FILE, env_path: Path = ENV_FILE) -> None:
        self._lock = threading.Lock()
        self._config_path = config_path
        self._env_path = env_path
        self._config = self._load_initial()

    def _load_initial(self) -> dict[str, Any]:
        if self._env_path.exists():
            load_dotenv(self._env_path, override=False)

        cfg = dict(DEFAULT_CONFIG)
        if self._config_path.exists():
            try:
                loaded = json.loads(self._config_path.read_text(encoding="utf-8"))
                if isinstance(loaded, dict):
                    for k, v in loaded.items():
                        if k in cfg:
                            cfg[k] = v
            except Exception:
                pass

        env_overrides = {
            "api_key": os.getenv("GEMINI_API_KEY", "").strip(),
            "live_model": os.getenv("GEMINI_LIVE_MODEL", "").strip(),
            "vision_model": os.getenv("GEMINI_VISION_MODEL", "").strip(),
            "voice_name": os.getenv("GEMINI_VOICE", "").strip(),
            "vision_mode": os.getenv("VISION_MODE", "").strip(),
        }
        for key, val in env_overrides.items():
            if val and not cfg.get(key):
                cfg[key] = val
            elif key == "api_key" and val and not cfg.get("api_key"):
                cfg["api_key"] = val

        port_env = os.getenv("PORT", "").strip()
        if port_env.isdigit() and not self._config_path.exists():
            cfg["port"] = int(port_env)

        return self._sanitize(cfg)

    def _sanitize(self, cfg: dict[str, Any]) -> dict[str, Any]:
        clean = dict(DEFAULT_CONFIG)
        clean.update(cfg)
        clean["api_key"] = str(clean.get("api_key") or "").strip()
        clean["live_model"] = str(clean.get("live_model") or DEFAULT_CONFIG["live_model"]).strip()
        clean["vision_model"] = str(clean.get("vision_model") or DEFAULT_CONFIG["vision_model"]).strip()
        clean["voice_name"] = str(clean.get("voice_name") or "Aoede").strip()
        clean["system_prompt"] = str(clean.get("system_prompt") or DEFAULT_SYSTEM_PROMPT).strip()
        clean["vision_mode"] = (
            "hybrid_flash" if str(clean.get("vision_mode")) == "hybrid_flash" else "live_direct"
        )
        clean["silence_duration_ms"] = max(150, min(2000, int(clean.get("silence_duration_ms") or 350)))
        clean["prefix_padding_ms"] = max(40, min(600, int(clean.get("prefix_padding_ms") or 120)))
        clean["idle_timeout_sec"] = max(15, min(600, int(clean.get("idle_timeout_sec") or 90)))
        try:
            gain_val = float(clean.get("audio_gain") if clean.get("audio_gain") is not None else 0.75)
        except (TypeError, ValueError):
            gain_val = 0.75
        clean["audio_gain"] = round(max(0.2, min(1.2, gain_val)), 2)
        clean["port"] = max(1, min(65535, int(clean.get("port") or 8000)))
        return clean

    def _save_locked(self) -> None:
        tmp_path = self._config_path.with_suffix(".tmp")
        tmp_path.write_text(
            json.dumps(self._config, ensure_ascii=False, indent=2),
            encoding="utf-8",
        )
        tmp_path.replace(self._config_path)

    def get(self) -> dict[str, Any]:
        with self._lock:
            return dict(self._config)

    def get_public(self) -> dict[str, Any]:
        with self._lock:
            out = dict(self._config)
            raw_key = out.pop("api_key", "")
            out["has_api_key"] = bool(raw_key)
            out["api_key_masked"] = mask_api_key(raw_key)
            return out

    def update(self, patch: dict[str, Any]) -> dict[str, Any]:
        with self._lock:
            merged = dict(self._config)
            for k, v in patch.items():
                if k not in DEFAULT_CONFIG:
                    continue
                if k == "api_key":
                    s = str(v or "").strip()
                    if s and "..." not in s and not set(s) <= {"*"}:
                        merged["api_key"] = s
                    elif v == "":
                        merged["api_key"] = ""
                else:
                    merged[k] = v
            self._config = self._sanitize(merged)
            self._save_locked()
            out = dict(self._config)
            raw_key = out.pop("api_key", "")
            out["has_api_key"] = bool(raw_key)
            out["api_key_masked"] = mask_api_key(raw_key)
            return out
