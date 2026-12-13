from __future__ import annotations

import re
from typing import Any

VALID_EMOTIONS: tuple[str, ...] = (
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
    "description": (
        "Set the robot's animated facial expression on its screen immediately. "
        "Call this whenever the user asks you to show a facial expression (angry, sad, crying, embarrassed/shy, loving, sleepy, thinking, happy, neutral) "
        "or during a strong emotional reaction."
    ),
    "parameters": {
        "type": "OBJECT",
        "properties": {
            "emotion": {
                "type": "STRING",
                "enum": list(VALID_EMOTIONS),
                "description": "Target emotion name matching the character animation set.",
            }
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
