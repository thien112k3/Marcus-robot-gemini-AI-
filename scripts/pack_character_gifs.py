from __future__ import annotations

from io import BytesIO
from pathlib import Path
from PIL import Image, ImageChops

SRC_ROOT = Path(r"D:\work\gemini server\deskbot cube\charater\assets")
DST_ROOT = Path(
    r"D:\work\gemini server\firmware\main\boards\bread-compact-wifi-s3cam\character_gifs"
)

# Canonical emotion asset mapping (all names <= 18 chars to fit mmap_assets_table[32])
ASSET_MAP: list[tuple[str, str]] = [
    ("neutral/neutral_loop.gif", "neutral.gif"),
    ("thinking/thinking_loop.gif", "thinking.gif"),
    ("happy/happy_loop.gif", "happy.gif"),
    ("happy/happy_in (1).gif", "happy_in.gif"),
    ("happy/happy_out.gif", "happy_out.gif"),
    ("loving/loving_loop.gif", "loving.gif"),
    ("loving/loving_in.gif", "loving_in.gif"),
    ("loving/loving_out.gif", "loving_out.gif"),
    ("embarrassed/embarrassed_v2_loop.gif", "embarrassed.gif"),
    ("embarrassed/embarrassed_v2_in.gif", "embarrassed_in.gif"),
    ("embarrassed/embarrassed_v2_out.gif", "embarrassed_out.gif"),
    ("sad/sad_loop.gif", "sad.gif"),
    ("sad/sad_in.gif", "sad_in.gif"),
    ("sad/sad_out.gif", "sad_out.gif"),
    ("crying/crying_hands_v2_loop.gif", "crying.gif"),
    ("crying/crying_hands_v2_in.gif", "crying_in.gif"),
    ("crying/crying_hands_v2_out.gif", "crying_out.gif"),
    ("angry/angry_loop.gif", "angry.gif"),
    ("angry/angry_in.gif", "angry_in.gif"),
    ("angry/angry_out.gif", "angry_out.gif"),
    ("sleepy/sleepy_hand_loop.gif", "sleepy.gif"),
    ("sleepy/sleepy_hand_in (1).gif", "sleepy_in.gif"),
    ("sleepy/sleepy_hand_out.gif", "sleepy_out.gif"),
]

TARGET_SIZE = (240, 240)
PALETTE_COLORS = 95  # index 0..94 opaque colors, index 95 reserved for delta transparency
TRANS_IDX = 95
DELTA_THRESH = 12


def optimize_gif(src_path: Path, dst_path: Path) -> tuple[int, int, bool]:
    im = Image.open(src_path)
    n_frames = getattr(im, "n_frames", 1)
    frames: list[Image.Image] = []
    durs: list[int] = []

    for i in range(n_frames):
        im.seek(i)
        frame_rgb = im.convert("RGB")
        if frame_rgb.size != TARGET_SIZE:
            frame_rgb = frame_rgb.resize(TARGET_SIZE, Image.Resampling.LANCZOS)
        frames.append(frame_rgb)
        durs.append(int(im.info.get("duration", 80) or 80))

    # Build one global shared palette across sampled frames (gifdec.c requires GCT fdsz & 0x80)
    sample_count = min(6, len(frames))
    sample_strip = Image.new("RGB", (TARGET_SIZE[0], TARGET_SIZE[1] * sample_count))
    step = max(1, len(frames) // sample_count)
    for idx in range(sample_count):
        src_idx = min(idx * step, len(frames) - 1)
        sample_strip.paste(frames[src_idx], (0, idx * TARGET_SIZE[1]))

    pal_img = sample_strip.quantize(
        colors=PALETTE_COLORS,
        method=Image.Quantize.MEDIANCUT,
        dither=Image.Dither.NONE,
    )
    qframes = [f.quantize(palette=pal_img, dither=Image.Dither.NONE) for f in frames]

    # Ensure Frame 0 is 100% opaque (never uses trans_idx)
    assert max(qframes[0].getdata()) < TRANS_IDX

    palette_data = pal_img.getpalette()
    trans_fill = Image.new("P", TARGET_SIZE, TRANS_IDX)
    trans_fill.putpalette(palette_data)

    out_frames: list[Image.Image] = [qframes[0]]
    prev_rgb = qframes[0].convert("RGB")

    for k in range(1, len(qframes)):
        cur_rgb = qframes[k].convert("RGB")
        diff = ImageChops.difference(prev_rgb, cur_rgb).convert("L")
        mask = diff.point(lambda v: 255 if v > DELTA_THRESH else 0)
        delta = Image.composite(qframes[k], trans_fill, mask)
        delta.putpalette(palette_data)
        out_frames.append(delta)
        prev_rgb = Image.composite(cur_rgb, prev_rgb, mask)

    buf = BytesIO()
    out_frames[0].save(
        buf,
        format="GIF",
        save_all=True,
        append_images=out_frames[1:],
        duration=durs,
        loop=0,
        optimize=True,
        transparency=TRANS_IDX,
        disposal=1,
    )
    data = buf.getvalue()
    has_gct = len(data) > 10 and bool(data[10] & 0x80)
    if not has_gct:
        raise RuntimeError(f"Generated GIF {dst_path.name} missing Global Color Table")

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    dst_path.write_bytes(data)
    return len(data), len(frames), has_gct


def main() -> None:
    if DST_ROOT.exists():
        for old in DST_ROOT.glob("*.gif"):
            old.unlink()
    DST_ROOT.mkdir(parents=True, exist_ok=True)

    total_bytes = 0
    gct_ok = 0
    for rel_src, dst_name in ASSET_MAP:
        src_path = SRC_ROOT / rel_src
        if not src_path.exists():
            raise FileNotFoundError(f"Missing source GIF: {src_path}")
        dst_path = DST_ROOT / dst_name
        sz, nf, gct = optimize_gif(src_path, dst_path)
        total_bytes += sz
        gct_ok += int(gct)
        print(f"OK {dst_name:18s} ({nf:2d}f, {sz / 1024:6.1f} KB, GCT={gct})")

    print(
        f"\nSUMMARY: {len(ASSET_MAP)} GIFs packed to {DST_ROOT} | "
        f"Total={total_bytes / 1024 / 1024:.2f} MB | GCT_OK={gct_ok}/{len(ASSET_MAP)}"
    )


if __name__ == "__main__":
    main()
