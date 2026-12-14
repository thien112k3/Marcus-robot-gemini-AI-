from __future__ import annotations

import re
from typing import Any

VALID_EMOTIONS: tuple[str, ...] = (
    "neutral",
    "greeting",
    "happy",
    "loving",
    "embarrassed",
    "sad",
    "crying",
    "angry",
    "sleepy",
    "thinking",
)

CORE_TOOL_EMOTIONS: tuple[str, ...] = (
    "neutral",
    "happy",
    "loving",
    "embarrassed",
    "sad",
    "crying",
    "angry",
    "sleepy",
    "thinking",
)

SET_ROBOT_EMOTION_TOOL_DECL: dict[str, Any] = {
    "name": "set_robot_emotion",
    "behavior": "NON_BLOCKING",
    "description": (
        "Set or hold the robot's animated facial expression on its screen. "
        "ONLY call this tool when the user explicitly asks to show, hold, change, or stop a facial expression "
        "(angry, sad, crying, embarrassed/shy, loving, sleepy, thinking, happy, neutral), "
        "or on a major emotional shift — do NOT call it for simple greetings like hi/hello."
    ),
    "parameters": {
        "type": "OBJECT",
        "properties": {
            "emotion": {
                "type": "STRING",
                "enum": list(CORE_TOOL_EMOTIONS),
                "description": "Target emotion name matching the character animation set.",
            },
            "hold": {
                "type": "BOOLEAN",
                "description": (
                    "Set true when the user asks to keep/hold this expression until they say stop. "
                    "Set false when stopping/resetting back to neutral."
                ),
            },
        },
        "required": ["emotion"],
    },
}

_RULES: list[tuple[str, tuple[str, ...]]] = [
    (
        "crying",
        (
            "hu hu",
            "huhu",
            "hức",
            "oà khóc",
            "khóc nức",
            "khóc òa",
            "khóc mất",
            "rơi nước mắt",
            "crying",
            "sobbing",
        ),
    ),
    (
        "angry",
        (
            "tức giận",
            "bực mình",
            "giận dỗi",
            "giận rồi",
            "quá đáng",
            "không chấp nhận",
            "đồ đáng ghét",
            "bực quá",
            "angry",
            "furious",
        ),
    ),
    (
        "loving",
        (
            "yêu bạn",
            "thương bạn",
            "yêu quá",
            "thương quá",
            "thả tim",
            "trái tim",
            "moah",
            "iu quá",
            "love you",
            "❤️",
            "😘",
        ),
    ),
    (
        "embarrassed",
        (
            "ngại quá",
            "xấu hổ",
            "đỏ mặt",
            "ngượng quá",
            "ngại ghê",
            "ngượng ngùng",
            "ngạc nhiên",
            "giật mình",
            "trời ơi thật á",
            "embarrassed",
            "blush",
        ),
    ),
    (
        "sleepy",
        (
            "buồn ngủ",
            "ngái ngủ",
            "đi ngủ",
            "ngáp",
            "chúc ngủ ngon",
            "ngủ ngon",
            "mệt quá",
            "mỏi mắt",
            "sleepy",
            "good night",
        ),
    ),
    (
        "sad",
        (
            "tiếc quá",
            "rất tiếc",
            "xin lỗi",
            "buồn quá",
            "buồn ghê",
            "đáng buồn",
            "không làm được",
            "thất vọng",
            "sorry",
            "sad",
        ),
    ),
    (
        "thinking",
        (
            "để mình nghĩ",
            "để tôi nghĩ",
            "suy nghĩ",
            "đang kiểm tra",
            "chờ một chút",
            "đợi chút",
            "hmmm",
            "hmm",
            "phân tích",
            "tính toán",
            "thinking",
        ),
    ),
    (
        "happy",
        (
            "haha",
            "hihi",
            "hehe",
            "tuyệt vời",
            "vui quá",
            "chúc mừng",
            "dễ thương",
            "hay quá",
            "tốt lắm",
            "tuyệt",
            "sẵn sàng",
            "rất vui",
            "cười",
            "happy",
        ),
    ),
]

_WORD_BOUNDARY_CACHE: dict[str, re.Pattern[str]] = {}


def _contains_kw(haystack: str, kw: str) -> bool:
    if len(kw) <= 4 and kw.isascii() and kw.isalpha():
        pat = _WORD_BOUNDARY_CACHE.get(kw)
        if pat is None:
            pat = re.compile(rf"\b{re.escape(kw)}\b")
            _WORD_BOUNDARY_CACHE[kw] = pat
        return bool(pat.search(haystack))
    return kw in haystack


def classify_emotion(assistant_text: str, user_text: str = "") -> str:
    combined_assistant = (assistant_text or "").lower()
    combined_user = (user_text or "").lower()

    for emotion, keywords in _RULES:
        for kw in keywords:
            if _contains_kw(combined_assistant, kw):
                return emotion

    # Soft fallback from user prompt intent if assistant hasn't surfaced strong words yet
    if combined_user:
        for emotion, keywords in _RULES:
            for kw in keywords:
                if _contains_kw(combined_user, kw):
                    return emotion

    return "neutral"


_HOLD_TRIGGERS: tuple[str, ...] = (
    "đến khi tôi nói dừng",
    "cho đến khi",
    "đến khi nào",
    "tới khi nói dừng",
    "giữ nguyên",
    "giữ biểu cảm",
    "giữ mặt",
    "giữ cảm xúc",
    "đừng dừng",
    "đừng tắt",
    "hold",
    "keep this",
    "until i say stop",
)

_RELEASE_TRIGGERS: tuple[str, ...] = (
    "dừng lại",
    "dừng đi",
    "dừng biểu cảm",
    "thôi không",
    "không giận nữa",
    "hết giận",
    "bình thường lại",
    "về bình thường",
    "trở lại bình thường",
    "tắt biểu cảm",
    "stop emotion",
    "stop being",
    "back to normal",
)


_GREETING_EN_RE = re.compile(r"\b(hi|hello|hey)\b", re.IGNORECASE)
_GREETING_VI_TRIGGERS: tuple[str, ...] = (
    "xin chào",
    "chào bạn",
    "chào marcus",
    "chào robot",
    "chào buổi sáng",
    "chào buổi chiều",
    "chào buổi tối",
    "chào nhé",
    "chào nha",
)


def is_greeting_request(user_text: str) -> bool:
    low = (user_text or "").lower().strip()
    if not low:
        return False
    if low == "chào" or _GREETING_EN_RE.search(low):
        return True
    return any(t in low for t in _GREETING_VI_TRIGGERS)


def is_hold_emotion_request(user_text: str) -> bool:
    low = (user_text or "").lower()
    return any(t in low for t in _HOLD_TRIGGERS)


def is_release_emotion_request(user_text: str) -> bool:
    low = (user_text or "").lower().strip()
    if not low:
        return False
    if low in ("dừng", "stop", "thôi", "bình thường", "neutral"):
        return True
    return any(t in low for t in _RELEASE_TRIGGERS)


def dedupe_transcript_append(buf: str, chunk: str) -> str:
    if not chunk:
        return buf
    if not buf:
        return chunk

    # Exact duplicate chunk or full-buffer repeat at boundary
    buf_clean = buf.strip()
    chunk_clean = chunk.strip()
    if chunk_clean and (buf_clean == chunk_clean or buf_clean.endswith(chunk_clean)):
        return buf

    # Remove overlapping suffix/prefix between existing buffer and incoming chunk
    max_ov = min(len(buf), len(chunk))
    for k in range(max_ov, 7, -1):
        if buf[-k:] == chunk[:k]:
            chunk = chunk[k:]
            if not chunk:
                return buf
            break

    # Insert space if previous chunk ended with sentence punctuation and next chunk lacks leading space
    if buf[-1] in ".!?" and chunk[0].isalnum():
        return f"{buf} {chunk}"
    return buf + chunk


def dedupe_repeated_reply(text: str) -> str:
    clean = (text or "").strip()
    if len(clean) < 12:
        return clean

    # Collapse exact S+S or S+" "+S duplication (with optional whitespace between halves)
    n = len(clean)
    if n % 2 == 0:
        half = n // 2
        if clean[:half].strip() == clean[half:].strip():
            return clean[:half].strip()

    # Check sentence-split halves separated by 0+ whitespace
    for sep_idx in range(len(clean) // 2 - 2, len(clean) // 2 + 3):
        if 4 <= sep_idx < len(clean) - 4:
            left = clean[:sep_idx].strip()
            right = clean[sep_idx:].strip()
            if left and left == right:
                return left

    # Fallback regex for any adjacent identical sentence >= 8 chars
    m = re.match(r"^(.{8,}?[.!?])\s*\1$", clean)
    if m:
        return m.group(1).strip()
    return clean
