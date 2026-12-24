from __future__ import annotations

import asyncio
import contextlib
import logging
import re
import shutil
import unicodedata
from pathlib import Path
from typing import Any, Awaitable, Callable

logger = logging.getLogger("music_player")

BASE_DIR = Path(__file__).resolve().parent
MUSIC_DIR = BASE_DIR / "music"
AUDIO_EXTS: frozenset[str] = frozenset(
    {".mp3", ".wav", ".m4a", ".flac", ".ogg", ".opus", ".aac", ".webm"}
)

MUSIC_DIR.mkdir(parents=True, exist_ok=True)
_README_PATH = MUSIC_DIR / "README.txt"
if not _README_PATH.exists():
    _README_PATH.write_text(
        "Dat file nhac (.mp3, .wav, .m4a, .flac, .ogg, .opus, .aac) vao thu muc nay\n"
        "de Marcus co the phat truc tiep tu may tinh (khong can mang, khong bi chan).\n",
        encoding="utf-8",
    )

PLAY_MUSIC_TOOL_DECL: dict[str, Any] = {
    "name": "play_music",
    "behavior": "NON_BLOCKING",
    "description": (
        "Play music on the robot speaker from local files in server/music/ or from YouTube. "
        "Use when the user asks to play a song, music, lofi, or background audio "
        "(e.g. 'mo bai ...', 'phat nhac lofi', 'bat nhac trong may'). "
        "When this tool succeeds, audio streams automatically to the speaker — do NOT speak over it."
    ),
    "parameters": {
        "type": "OBJECT",
        "properties": {
            "query": {
                "type": "STRING",
                "description": "Song name, artist, search keywords, or YouTube URL.",
            },
            "source": {
                "type": "STRING",
                "enum": ["auto", "local", "youtube"],
                "description": "Use 'auto' (default: check local folder first, then YouTube), 'local', or 'youtube'.",
            },
        },
        "required": ["query"],
    },
}

STOP_MUSIC_TOOL_DECL: dict[str, Any] = {
    "name": "stop_music",
    "behavior": "NON_BLOCKING",
    "description": "Stop the currently playing music on the robot speaker.",
    "parameters": {
        "type": "OBJECT",
        "properties": {},
    },
}

_GENERIC_LOCAL_QUERIES = frozenset(
    {"", "local", "nhac trong may", "nhac may", "nhac cuc bo", "bai trong may", "nhac"}
)


def _strip_accents(text: str) -> str:
    s = (text or "").strip().lower().replace("đ", "d").replace("Đ", "d")
    s = unicodedata.normalize("NFKD", s)
    s = "".join(ch for ch in s if not unicodedata.combining(ch))
    s = re.sub(r"[\s_\-]+", " ", s).strip()
    return s


def list_local_tracks() -> list[dict[str, Any]]:
    MUSIC_DIR.mkdir(parents=True, exist_ok=True)
    tracks: list[dict[str, Any]] = []
    for p in sorted(MUSIC_DIR.iterdir(), key=lambda x: x.name.lower()):
        if not p.is_file() or p.suffix.lower() not in AUDIO_EXTS:
            continue
        size_kb = max(1, round(p.stat().st_size / 1024))
        tracks.append(
            {
                "filename": p.name,
                "title": p.stem,
                "size_kb": size_kb,
            }
        )
    return tracks


def find_local_track(query: str) -> Path | None:
    MUSIC_DIR.mkdir(parents=True, exist_ok=True)
    files = sorted(
        (p for p in MUSIC_DIR.iterdir() if p.is_file() and p.suffix.lower() in AUDIO_EXTS),
        key=lambda x: x.name.lower(),
    )
    if not files:
        return None

    norm_q = _strip_accents(query)
    if norm_q in _GENERIC_LOCAL_QUERIES:
        return files[0]

    # Exact filename or stem match first
    for p in files:
        if _strip_accents(p.name) == norm_q or _strip_accents(p.stem) == norm_q:
            return p

    # Substring match
    for p in files:
        if norm_q in _strip_accents(p.stem) or norm_q in _strip_accents(p.name):
            return p

    # Token overlap match for spoken queries
    q_tokens = [tok for tok in norm_q.split() if len(tok) >= 2]
    if q_tokens:
        best_path: Path | None = None
        best_score = 0
        for p in files:
            p_norm = _strip_accents(p.stem)
            score = sum(1 for tok in q_tokens if tok in p_norm)
            if score > best_score and score >= len(q_tokens):
                best_score = score
                best_path = p
        if best_path is not None:
            return best_path

    return None


def get_ffmpeg_exe() -> str:
    found = shutil.which("ffmpeg")
    if found:
        return found
    import imageio_ffmpeg

    return imageio_ffmpeg.get_ffmpeg_exe()


def _detect_js_runtimes() -> dict[str, dict[str, str]]:
    runtimes: dict[str, dict[str, str]] = {}
    for name in ("deno", "node", "bun", "quickjs"):
        path = shutil.which(name)
        if path:
            runtimes[name] = {"path": path}
    return runtimes


def _extract_youtube_sync(query: str) -> dict[str, Any]:
    import yt_dlp

    q = query.strip()
    is_url = q.startswith("http://") or q.startswith("https://")
    target_url = q

    if not is_url:
        search_opts: dict[str, Any] = {
            "quiet": True,
            "no_warnings": True,
            "extract_flat": True,
            "noplaylist": True,
            "playlistend": 5,
            "socket_timeout": 10,
            "source_address": "0.0.0.0",
        }
        with yt_dlp.YoutubeDL(search_opts) as ydl:
            res = ydl.extract_info(f"ytsearch5:{q}", download=False)
        entries = (res or {}).get("entries") or []
        picked_url: str | None = None
        for entry in entries:
            if not isinstance(entry, dict):
                continue
            u = str(entry.get("url") or "")
            vid = str(entry.get("id") or "")
            ie = str(entry.get("ie_key") or "")
            if (
                "/channel/" in u
                or "/@" in u
                or "/c/" in u
                or "/user/" in u
                or entry.get("_type") == "playlist"
            ):
                continue
            if len(vid) == 11 and (ie == "Youtube" or "watch?v=" in u or not u.startswith("http")):
                picked_url = f"https://www.youtube.com/watch?v={vid}"
                break
            if "watch?v=" in u:
                picked_url = u
                break
        if not picked_url:
            return {
                "ok": False,
                "error": f"Không tìm thấy video nhạc phù hợp cho '{q}' trên YouTube.",
            }
        target_url = picked_url

    js_runtimes = _detect_js_runtimes()
    fmt_selector = (
        "bestaudio[ext=m4a]/bestaudio[protocol^=m3u8]/234/233/bestaudio/best"
        if js_runtimes
        else "bestaudio[protocol^=m3u8]/234/233/bestaudio[ext=m4a]/bestaudio/best"
    )
    ydl_opts: dict[str, Any] = {
        "quiet": True,
        "no_warnings": True,
        "noplaylist": True,
        "playlist_items": "1",
        "format": fmt_selector,
        "socket_timeout": 12,
        "source_address": "0.0.0.0",
    }
    if js_runtimes:
        ydl_opts["js_runtimes"] = js_runtimes
    with yt_dlp.YoutubeDL(ydl_opts) as ydl:
        info = ydl.extract_info(target_url, download=False)
        if not info:
            return {"ok": False, "error": "Không tìm thấy kết quả trên YouTube."}
        if "entries" in info:
            entries = [e for e in (info.get("entries") or []) if e]
            if not entries:
                return {"ok": False, "error": f"Không tìm thấy bài hát '{q}' trên YouTube."}
            info = entries[0]

        stream_url = info.get("url")
        if not stream_url:
            # Fallback: pick first audio format with direct URL
            for fmt in reversed(info.get("formats") or []):
                if fmt.get("acodec") != "none" and fmt.get("url"):
                    stream_url = fmt["url"]
                    break
        if not stream_url:
            return {"ok": False, "error": "Không lấy được đường dẫn audio từ YouTube."}

        stream_url_str = str(stream_url)
        primary_proto = str(info.get("protocol") or "").lower()
        primary_id = str(info.get("format_id") or "")
        primary_is_m3u8 = "m3u8" in primary_proto or ".m3u8" in stream_url_str.lower()
        fallback_url = ""
        best_score = (-1, -1.0)
        for fmt in info.get("formats") or []:
            f_url = str(fmt.get("url") or "")
            if not f_url or f_url == stream_url_str:
                continue
            f_id = str(fmt.get("format_id") or "")
            f_proto = str(fmt.get("protocol") or "").lower()
            vcodec = fmt.get("vcodec")
            acodec = fmt.get("acodec")
            res_str = str(fmt.get("resolution") or "").lower()
            is_m3u8 = "m3u8" in f_proto or ".m3u8" in f_url.lower()
            is_audio_only = (
                f_id in ("233", "234", "139", "140", "141", "249", "250", "251")
                or res_str == "audio only"
                or (vcodec in (None, "none") and (is_m3u8 or acodec not in (None, "none")))
            )
            if not is_audio_only:
                continue
            if not primary_is_m3u8 and is_m3u8:
                prio = 3 if f_id == "234" else (2 if f_id == "233" else 1)
                tbr = float(fmt.get("tbr") or fmt.get("abr") or 0.0)
                score = (prio, tbr)
                if score > best_score:
                    best_score = score
                    fallback_url = f_url
            elif primary_is_m3u8 and not is_m3u8:
                prio = 3 if f_id == "140" else 1
                tbr = float(fmt.get("tbr") or fmt.get("abr") or 0.0)
                score = (prio, tbr)
                if score > best_score:
                    best_score = score
                    fallback_url = f_url

        logger.info(
            "YouTube format picked: id=%s proto=%s fallback=%s",
            primary_id,
            primary_proto,
            bool(fallback_url),
        )
        headers = dict(info.get("http_headers") or {})
        return {
            "ok": True,
            "source": "youtube",
            "title": str(info.get("title") or q),
            "webpage_url": str(info.get("webpage_url") or target_url),
            "stream_url": stream_url_str,
            "fallback_url": fallback_url,
            "http_headers": headers,
            "duration": int(info.get("duration") or 0),
        }


async def resolve_track(query: str, source: str = "auto") -> dict[str, Any]:
    import time

    q = (query or "").strip()
    src = (source or "auto").strip().lower()
    if src not in ("auto", "local", "youtube"):
        src = "auto"

    t0 = time.perf_counter()
    if q.startswith("http://") or q.startswith("https://"):
        try:
            res = await asyncio.wait_for(asyncio.to_thread(_extract_youtube_sync, q), timeout=22.0)
            if res.get("ok"):
                logger.info(
                    "Resolved %s track in %.2fs: %s",
                    res.get("source"),
                    time.perf_counter() - t0,
                    res.get("title"),
                )
            return res
        except asyncio.TimeoutError:
            logger.warning("YouTube URL resolve timed out for %s", q)
            return {"ok": False, "error": "Tìm nhạc YouTube quá thời gian (22s). Thử lại hoặc chọn bài cụ thể hơn."}
        except Exception as exc:
            logger.warning("YouTube URL resolve failed for %s: %s", q, exc)
            return {"ok": False, "error": f"Lỗi YouTube: {exc}"}

    if src in ("auto", "local"):
        local_path = find_local_track(q)
        if local_path is not None:
            logger.info("Resolved local track in %.2fs: %s", time.perf_counter() - t0, local_path.name)
            return {
                "ok": True,
                "source": "local",
                "title": local_path.stem,
                "filename": local_path.name,
                "stream_url": str(local_path),
                "http_headers": {},
                "duration": 0,
            }
        if src == "local":
            return {
                "ok": False,
                "error": "Không tìm thấy bài hát trong thư mục server/music/.",
            }

    if not q:
        return {"ok": False, "error": "Chưa nhập tên bài hát hoặc đường link."}

    try:
        res = await asyncio.wait_for(asyncio.to_thread(_extract_youtube_sync, q), timeout=22.0)
        if res.get("ok"):
            logger.info(
                "Resolved %s track in %.2fs: %s",
                res.get("source"),
                time.perf_counter() - t0,
                res.get("title"),
            )
        else:
            logger.warning("YouTube search returned error for '%s': %s", q, res.get("error"))
        return res
    except asyncio.TimeoutError:
        logger.warning("YouTube search timed out for '%s'", q)
        return {"ok": False, "error": "Tìm nhạc YouTube quá thời gian (22s). Thử ghi rõ tên bài hát hơn."}
    except Exception as exc:
        logger.warning("YouTube search resolve failed for '%s': %s", q, exc)
        return {"ok": False, "error": f"Lỗi tìm nhạc YouTube: {exc}"}


class MusicStreamController:
    def __init__(self) -> None:
        self._proc: asyncio.subprocess.Process | None = None
        self._task: asyncio.Task[None] | None = None
        self._generation = 0

    @property
    def is_running(self) -> bool:
        return self._task is not None and not self._task.done()

    async def start(
        self,
        track: dict[str, Any],
        *,
        frame_bytes: int,
        on_frame: Callable[[bytes], Awaitable[bool]],
        on_finish: Callable[[bool], Awaitable[None]],
        gain_provider: Callable[[bytes, float], bytes],
        get_gain: Callable[[], float],
    ) -> None:
        await self.stop()
        self._generation += 1
        gen = self._generation
        self._task = asyncio.create_task(
            self._run_stream(
                gen=gen,
                track=track,
                frame_bytes=frame_bytes,
                on_frame=on_frame,
                on_finish=on_finish,
                gain_provider=gain_provider,
                get_gain=get_gain,
            )
        )

    async def _terminate_proc(self, proc: asyncio.subprocess.Process | None) -> None:
        if proc is None:
            return
        if proc.returncode is None:
            with contextlib.suppress(ProcessLookupError, OSError):
                proc.terminate()
            try:
                await asyncio.wait_for(proc.wait(), timeout=1.5)
            except asyncio.TimeoutError:
                with contextlib.suppress(ProcessLookupError, OSError):
                    proc.kill()
                with contextlib.suppress(Exception):
                    await proc.wait()

    async def stop(self) -> None:
        self._generation += 1
        task = self._task
        proc = self._proc
        self._task = None
        self._proc = None

        await self._terminate_proc(proc)
        if task is not None and not task.done():
            task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await task

    async def _run_stream(
        self,
        *,
        gen: int,
        track: dict[str, Any],
        frame_bytes: int,
        on_frame: Callable[[bytes], Awaitable[bool]],
        on_finish: Callable[[bool], Awaitable[None]],
        gain_provider: Callable[[bytes, float], bytes],
        get_gain: Callable[[], float],
    ) -> None:
        primary_url = str(track.get("stream_url") or "")
        fallback_url = str(track.get("fallback_url") or "")
        candidates: list[str] = [primary_url] if primary_url else []
        if fallback_url and fallback_url != primary_url:
            candidates.append(fallback_url)
        http_headers: dict[str, Any] = track.get("http_headers") or {}
        ended_normally = False
        frames_sent = 0
        proc: asyncio.subprocess.Process | None = None

        try:
            ffmpeg_exe = get_ffmpeg_exe()
            for idx, stream_url in enumerate(candidates):
                if gen != self._generation:
                    return
                is_http = stream_url.startswith("http://") or stream_url.startswith("https://")
                ended_normally = False
                frames_sent = 0
                cmd: list[str] = [ffmpeg_exe, "-hide_banner", "-loglevel", "error"]
                if is_http:
                    cmd.extend(
                        ["-reconnect", "1", "-reconnect_streamed", "1", "-reconnect_delay_max", "3"]
                    )
                    if http_headers:
                        header_lines = "".join(f"{k}: {v}\r\n" for k, v in http_headers.items())
                        cmd.extend(["-headers", header_lines])
                cmd.extend(
                    [
                        "-i",
                        stream_url,
                        "-vn",
                        "-acodec",
                        "pcm_s16le",
                        "-ar",
                        "24000",
                        "-ac",
                        "1",
                        "-f",
                        "s16le",
                        "pipe:1",
                    ]
                )

                proc = await asyncio.create_subprocess_exec(
                    *cmd,
                    stdout=asyncio.subprocess.PIPE,
                    stderr=asyncio.subprocess.PIPE,
                )
                if gen != self._generation:
                    await self._terminate_proc(proc)
                    return
                self._proc = proc
                label = "primary" if idx == 0 else "fallback"
                logger.info(
                    "Music ffmpeg started (%s): %s (%s)",
                    label,
                    track.get("title"),
                    track.get("source"),
                )
                assert proc.stdout is not None

                remainder = bytearray()
                read_size = max(frame_bytes * 4, 4800)
                while gen == self._generation:
                    chunk = await proc.stdout.read(read_size)
                    if not chunk:
                        ended_normally = True
                        break
                    remainder.extend(chunk)
                    while len(remainder) >= frame_bytes and gen == self._generation:
                        raw_frame = bytes(remainder[:frame_bytes])
                        del remainder[:frame_bytes]
                        gain = max(0.05, min(1.2, float(get_gain())))
                        scaled = gain_provider(raw_frame, gain)
                        keep_going = await on_frame(scaled)
                        frames_sent += 1
                        if not keep_going:
                            return

                if ended_normally and remainder and gen == self._generation:
                    pad_len = frame_bytes - len(remainder)
                    raw_frame = bytes(remainder) + (b"\x00" * pad_len)
                    gain = max(0.05, min(1.2, float(get_gain())))
                    scaled = gain_provider(raw_frame, gain)
                    await on_frame(scaled)
                    frames_sent += 1

                if proc.returncode is None:
                    await proc.wait()
                if (not ended_normally or frames_sent == 0) and proc.stderr is not None:
                    err_txt = (await proc.stderr.read()).decode("utf-8", errors="ignore").strip()
                    if err_txt:
                        logger.warning("ffmpeg stderr (%s): %s", label, err_txt[:300])
                logger.info(
                    "Music ffmpeg finished (%s): %s (frames=%d, normal=%s)",
                    label,
                    track.get("title"),
                    frames_sent,
                    ended_normally,
                )
                await self._terminate_proc(proc)
                if self._proc is proc:
                    self._proc = None
                proc = None

                if frames_sent > 0 or gen != self._generation:
                    break
                if idx + 1 < len(candidates):
                    logger.warning(
                        "Primary stream returned 0 frames for '%s', retrying with fallback URL",
                        track.get("title"),
                    )
            ended_normally = ended_normally and frames_sent > 0
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            logger.warning("Music stream failed for '%s': %s", track.get("title"), exc)
        finally:
            await self._terminate_proc(proc)
            if self._proc is proc:
                self._proc = None
            if gen == self._generation:
                self._task = None
                with contextlib.suppress(Exception):
                    await on_finish(ended_normally)
