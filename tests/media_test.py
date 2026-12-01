import json
from fractions import Fraction
from pathlib import Path
import subprocess
import sys
import tempfile


def command(*args):
    return subprocess.check_output(args)


def ffmpeg(*args):
    return command("ffmpeg", "-hide_banner", "-v", "error", "-nostdin", *args)


def probe(path, selector):
    result = command(
        "ffprobe", "-v", "error", "-select_streams", selector, "-show_streams",
        "-show_frames", "-of", "json", str(path),
    )
    return json.loads(result)


def times(path, selector):
    result = probe(path, selector)
    time_base = Fraction(result["streams"][0]["time_base"])
    return [f["best_effort_timestamp"] * time_base for f in result["frames"]]


def rgb(path):
    return ffmpeg("-i", str(path), "-map", "0:v:0", "-pix_fmt", "rgb24",
                  "-fps_mode", "passthrough", "-f", "rawvideo", "-")


def audio(path):
    return ffmpeg("-i", str(path), "-map", "0:a:0", "-f", "s16le", "-")


def verify_media(source, output):
    input_pts, output_pts = times(source, "v:0"), times(output, "v:0")
    assert len(input_pts) == len(output_pts) == 8
    assert len(set(b - a for a, b in zip(input_pts, input_pts[1:]))) > 1
    assert all(abs(a - b) <= Fraction(1, 1000) for a, b in zip(input_pts, output_pts))
    input_audio, output_audio = times(source, "a:0"), times(output, "a:0")
    assert input_audio and abs(input_audio[0] - output_audio[0]) <= Fraction(1, 1000)
    assert audio(source) == audio(output)


def verify_mask(source, output, first=2, end=6):
    original, restored = rgb(source), rgb(output)
    assert len(original) == len(restored) == 8 * 24 * 32 * 3
    changed = 0
    for i, (before, after) in enumerate(zip(original, restored)):
        pixel = i // 3
        frame, row, column = pixel // (32 * 24), pixel // 32 % 24, pixel % 32
        if first <= frame < end and 5 <= column < 17 and 4 <= row < 16:
            changed += before != after
        else:
            assert before == after, (frame, row, column)
    assert changed > 0


def verify_tracking(binary, tmp):
    width, height = 220, 195

    def value(frame, x, y):
        if frame == 6:
            return 8
        x -= 3 * frame
        y -= 2 * frame
        if 27 <= x < 131 and 29 <= y < 125:
            col, row = (x - 27) // 8, (y - 29) // 12
            return 33 + (col * 61 + row * 41 + col * row * 7) % 174
        return (x * 87 + y * 59 + x * y * 13 + 8000) & 255

    raw, source, output = [tmp / name for name in ("motion.rgb", "motion.mkv", "tracked.mkv")]
    gray = bytes(value(f, x, y) for f in range(8) for y in range(height) for x in range(width))
    raw.write_bytes(bytes(sample for component in gray for sample in (component,) * 3))
    ffmpeg("-f", "rawvideo", "-pixel_format", "rgb24", "-video_size", f"{width}x{height}",
           "-framerate", "25", "-i", str(raw), "-c:v", "ffv1", "-pix_fmt", "bgr0", str(source))
    command(binary, str(source), str(output), "lossless", "tracked")
    original, restored = rgb(source), rgb(output)
    assert len(original) == len(restored) == width * height * 8 * 3
    changed = set()
    for i, (a, b) in enumerate(zip(original, restored)):
        if a == b:
            continue
        pixel = i // 3
        frame, y, x = pixel // (width * height), pixel // width % height, pixel % width
        assert 1 <= frame <= 5 and 27 <= x - 3 * frame < 131 and 29 <= y - 2 * frame < 125 and x < 142
        changed.add(frame)
    assert changed == set(range(1, 6))


def verify_recovery(binary, tmp):
    width, height, count = 370, 185, 40
    mosaic_width, mosaic_height = 88, 96

    def visible(frame):
        return 3 <= frame <= 8 or 12 <= frame <= 17 or 24 <= frame <= 34

    def draw(frame, x, y):
        left = 90 + frame * 2
        new_shot = frame < 3 or frame >= 35
        origins = (left,) if visible(frame) else ()
        if frame == 22:
            origins = (left - 52, left + 52)
        if new_shot:
            origins = (216,)
        if 29 <= y < 29 + mosaic_height:
            for origin in origins:
                if origin <= x < origin + mosaic_width:
                    col, row = (x - origin) // 8, (y - 29) // 12
                    return 33 + (col * 61 + row * 41 + col * row * 7) % 174
        if new_shot:
            return 5 + ((x * 11 + y * 13 + x * y * 3) & 31)
        return (x * 87 + y * 59 + x * y * 13 + 8000) & 255

    raw, source, output = [tmp / name for name in ("recovery.rgb", "recovery.mkv", "recovered.mkv")]
    gray = bytes(draw(frame, x, y) for frame in range(count) for y in range(height) for x in range(width))
    raw.write_bytes(bytes(sample for component in gray for sample in (component,) * 3))
    ffmpeg("-f", "rawvideo", "-pixel_format", "rgb24", "-video_size", f"{width}x{height}",
           "-framerate", "25", "-i", str(raw), "-c:v", "ffv1", "-pix_fmt", "bgr0", str(source))
    command(binary, str(source), str(output), "lossless", "recovery")
    original, restored = rgb(source), rgb(output)
    assert len(original) == len(restored) == width * height * count * 3
    changed = set()
    for i, (a, b) in enumerate(zip(original, restored)):
        if a == b:
            continue
        pixel = i // 3
        frame, y, x = pixel // (width * height), pixel // width % height, pixel % width
        assert visible(frame) and 90 <= x - 2 * frame < 90 + mosaic_width and 29 <= y < 29 + mosaic_height
        changed.add(frame)
    assert changed == {frame for frame in range(count) if visible(frame)}


def verify_temporal(binary, tmp):
    width, height, count = 240, 192, 9
    target = (80, 56, 144, 120)

    def clean(x, y, c):
        return (x * 87 + y * 59 + x * y * 13 + 8000 + 11 * c) & 255

    def frame_at(mode, frame):
        cut = mode == "temporal-cut" and frame >= 6
        left = 80
        if mode == "temporal":
            left = 16 if frame < 4 else 160 if frame > 5 else 80
        if (mode in {"temporal-occlusion", "temporal-unrelated"} and frame in {2, 6}) or cut:
            left = 160

        dx, dy = (0, 0)
        if mode == "temporal":
            dx, dy = (-3, 2) if frame < 4 else (4, -2) if frame > 5 else (0, 0)
        data = bytearray()
        for y in range(height):
            for x in range(width):
                for c in range(3):
                    value = clean(x - dx, y - dy, c)
                    if cut and not (65 <= x < 159 and 38 <= y < 140):
                        value = 8
                    if mode == "temporal-unrelated" and frame in {2, 6}:
                        value = clean(y + 29, x + 17, c)
                    if mode == "temporal-occlusion" and frame == 6 and 80 <= x < 144 and 56 <= y < 120:
                        value ^= 128
                    data.append(value)

        stride = width * 3
        for y in range(56, 120, 8):
            for x in range(left, left + 64, 8):
                for c in range(3):
                    indexes = [row * stride + 3 * col + c for row in range(y, y + 8) for col in range(x, x + 8)]
                    mean = (sum(data[pixel] for pixel in indexes) + 32) // 64
                    for pixel in indexes:
                        data[pixel] = mean
        return data, (left, target[1], left + 64, target[3])

    for mode in ("temporal", "temporal-fixed", "temporal-occlusion", "temporal-unrelated", "temporal-cut"):
        frames = [frame_at(mode, i) for i in range(count)]
        raw, source, output = [tmp / f"{mode}.{ext}" for ext in ("rgb", "mkv", "restored.mkv")]
        raw.write_bytes(b"".join(data for data, _ in frames))
        ffmpeg("-f", "rawvideo", "-pixel_format", "rgb24", "-video_size", f"{width}x{height}",
               "-framerate", "25", "-i", str(raw), "-c:v", "ffv1", "-g", "3", "-pix_fmt", "bgr0", str(source))
        result = command(binary, str(source), str(output), "lossless", mode)
        if mode != "temporal":
            continue
        print(result.decode().strip())
        restored = rgb(output)
        assert len(restored) == width * height * count * 3
        frame_bytes = width * height * 3
        for ordinal, (data, box) in enumerate(frames):
            for i, (before, after) in enumerate(zip(data, restored[ordinal * frame_bytes:(ordinal + 1) * frame_bytes])):
                if before != after:
                    x, y = (i // 3) % width, i // (width * 3)
                    assert box[0] <= x < box[2] and box[1] <= y < box[3]
        a, b = restored[4 * frame_bytes:5 * frame_bytes], restored[5 * frame_bytes:6 * frame_bytes]
        assert a == b, "Consecutive frames with identical observations should restore consistently."


def session_fixture(tmp):
    width, height = 240, 136
    left = (20, 22, 100, 106)
    right = (134, 30, 214, 110)

    def sample(ordinal, x, y):
        for present, box, dx, dy in ((ordinal in (0, 1, 6), left, 8, 12),
                                     (ordinal in (1, 4, 5, 7), right, 10, 8)):
            a, b, c, d = box
            if present and a <= x < c and b <= y < d:
                col, row = (x - a) // dx, (y - b) // dy
                return 33 + (col * 61 + row * 41 + col * row * 7) % 174
        return 97

    raw, source = [tmp / f"session.{ext}" for ext in ("rgb", "mkv")]
    gray = bytes(sample(frame, x, y) for frame in range(8) for y in range(height) for x in range(width))
    raw.write_bytes(bytes(sample for value in gray for sample in (value,) * 3))
    ffmpeg("-f", "rawvideo", "-pixel_format", "rgb24", "-video_size", f"{width}x{height}",
           "-framerate", "25", "-i", str(raw), "-c:v", "ffv1", "-pix_fmt", "bgr0", str(source))
    return source, width, height


def verify_session(binary, tmp):
    source, width, height = session_fixture(tmp)
    clipped, left, fringe, right = (24, 24, 98, 102), (20, 22, 100, 106), (14, 18, 110, 112), (134, 30, 214, 110)
    cases = {
        "session": {0: (clipped,), 1: (clipped, right), 4: (right,), 5: (right,), 6: (clipped,)},
        "bulk": {0: (fringe,), 1: (fringe, right), 4: (right,), 5: (right,), 6: (left,)},
    }
    original = rgb(source)
    for mode, targets in cases.items():
        output = tmp / f"{mode}-export.mkv"
        print(command(binary, str(source), str(output), "lossless", mode).decode().strip())
        restored = rgb(output)
        assert len(original) == len(restored) == width * height * 8 * 3
        changed = set()
        for i, (a, b) in enumerate(zip(original, restored)):
            if a != b:
                ordinal, pixel = divmod(i // 3, width * height)
                y, x = divmod(pixel, width)
                mask = next((box for box in targets.get(ordinal, ())
                             if box[0] <= x < box[2] and box[1] <= y < box[3]), None)
                assert mask, (mode, ordinal, x, y)
                changed.add((ordinal, mask))
        assert changed == {(ordinal, box) for ordinal, masks in targets.items() for box in masks}



def main(binary, tmp):
    raw = tmp / "fixture.rgb"
    raw.write_bytes(bytes(
        (3 * frame + 6 * (5 + (x - 5) // 4 * 4 if 5 <= x < 17 and 4 <= y < 16 else x)
         + 2 * (4 + (y - 4) // 3 * 3 if 5 <= x < 17 and 4 <= y < 16 else y) + c * 7) % 256
        for frame in range(8) for y in range(24) for x in range(32) for c in range(3)
    ))

    source = tmp / "source.mkv"
    ffmpeg("-f", "rawvideo", "-pixel_format", "rgb24", "-video_size", "32x24",
           "-framerate", "25", "-i", str(raw), "-itsoffset", "0.08",
           "-f", "lavfi", "-i", "sine=frequency=440:duration=0.4:sample_rate=48000",
           "-vf", "setpts=if(lt(N\\,4)\\,N\\,2*N-3)", "-fps_mode", "vfr",
           "-c:v", "ffv1", "-g", "3", "-pix_fmt", "bgr0", "-c:a", "pcm_s16le", str(source))

    lossless = tmp / "restored.mkv"
    command(binary, str(source), str(lossless), "lossless", "export")
    verify_media(source, lossless)
    verify_mask(source, lossless)
    command(binary, str(source), str(lossless), "lossless", "indexed")

    detected = tmp / "detected.mkv"
    command(binary, str(source), str(detected), "lossless", "detected")
    verify_media(source, detected)
    verify_mask(source, detected, first=3, end=4)

    compressed = tmp / "reordered.mp4"
    ffmpeg("-i", str(source), "-c:v", "libx264", "-pix_fmt", "yuv420p", "-bf", "3",
           "-x264-params", "b-adapt=0", "-g", "4", "-fps_mode", "passthrough", "-c:a", "aac", str(compressed))
    assert any(f.get("pict_type") == "B" for f in probe(compressed, "v:0")["frames"])
    mp4 = tmp / "restored.mp4"
    command(binary, str(compressed), str(mp4), "mp4", "export")
    verify_media(compressed, mp4)
    command(binary, str(compressed), str(mp4), "lossless", "indexed")

    open_gop = tmp / "open-gop.mp4"
    ffmpeg("-i", str(source), "-an", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-bf", "2", "-g", "4",
           "-x264-params", "open-gop=1:scenecut=0:b-adapt=0", "-fps_mode", "passthrough", str(open_gop))
    assert sum(f.get("key_frame", 0) for f in probe(open_gop, "v:0")["frames"]) > 1
    command(binary, str(open_gop), str(mp4), "lossless", "open-gop")

    duplicate = tmp / "duplicate.mkv"
    ffmpeg("-i", str(source), "-an", "-vf", "setpts=floor(N/2)", "-fps_mode", "passthrough",
           "-c:v", "ffv1", str(duplicate))
    command(binary, str(duplicate), str(lossless), "lossless", "duplicate-presentation-time")

    cancelled = tmp / "keep.mkv"
    cancelled.write_bytes(b"existing destination")
    command(binary, str(source), str(cancelled), "lossless", "cancel")
    assert cancelled.read_bytes() == b"existing destination"
    assert not list(tmp.glob(".mosaic-export-*"))
    verify_tracking(binary, tmp)
    verify_recovery(binary, tmp)
    verify_temporal(binary, tmp)
    verify_session(binary, tmp)
    print("Indexed reads, seek fallback, tracking, export, VFR, audio copy, exact mask, and cancellation passed.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="mosaic-test-") as directory:
        main(str(Path(sys.argv[1]).resolve()), Path(directory))
