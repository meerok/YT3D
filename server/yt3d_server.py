#!/usr/bin/env python3
"""YT3D helper server.

Resolves videos with yt-dlp and transcodes them with ffmpeg into formats a
Nintendo 3DS can decode: small MJPEG frames for video and raw PCM for audio.

Endpoints (all GET, plain HTTP, local network only):
  /health                 -> "YT3D 1"
  /search?q=TEXT&n=15     -> TSV lines: id, title, channel, duration_seconds
  /thumb/ID               -> 128x64 raw ABGR image (32768 bytes)
  /v/ID?t=0&w=320&h=180&fps=15&q=6
                          -> "YT3V" + u16 w + u16 h + u16 fps, then repeated
                             (u32 length, JPEG bytes)
  /a/ID?t=0               -> raw signed 16-bit little-endian mono PCM, 22050 Hz
"""

import argparse
import ipaddress
import re
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ID_RE = re.compile(r"^[A-Za-z0-9_-]{11}$")
AUDIO_RATE = 22050
THUMB_W, THUMB_H = 128, 64
THUMB_BYTES = THUMB_W * THUMB_H * 4
FORMAT_SELECTOR = "bv*[height<=360]+ba/b[height<=360]/b"
RESOLVE_TTL_SECONDS = 600
MAX_START_SECONDS = 24 * 3600
MAX_THUMB_CACHE = 256

_resolve_cache = {}
_resolve_lock = threading.Lock()
_thumb_cache = {}
_thumb_lock = threading.Lock()


class BadRequest(Exception):
    pass


def clean_field(text):
    """Make a string safe for the tab separated search format."""
    return re.sub(r"[\t\r\n]+", " ", str(text or "")).strip()


def clamp_int(params, name, default, low, high, step=1):
    raw = params.get(name, [str(default)])[0]
    try:
        value = int(raw)
    except ValueError:
        raise BadRequest(f"{name} must be an integer")
    if value < low or value > high:
        raise BadRequest(f"{name} must be between {low} and {high}")
    return value - (value % step)


def split_jpeg_frames(buffer):
    """Pull complete JPEG frames out of a bytearray.

    The MJPEG encoder emits plain baseline JPEGs. Inside entropy coded data
    every 0xFF byte is followed by 0x00, so the first 0xFF 0xD9 pair after the
    start of a frame is its end of image marker. Consumed bytes are removed
    from the buffer. Returns a list of bytes objects.
    """
    frames = []
    while True:
        start = buffer.find(b"\xff\xd8")
        if start < 0:
            buffer.clear()
            break
        if start > 0:
            del buffer[:start]
        end = buffer.find(b"\xff\xd9", 2)
        if end < 0:
            break
        end += 2
        frames.append(bytes(buffer[:end]))
        del buffer[:end]
    return frames


def resolve(video_id):
    now = time.time()
    with _resolve_lock:
        hit = _resolve_cache.get(video_id)
        if hit and hit["expires"] > now:
            return hit
    import yt_dlp

    options = {
        "quiet": True,
        "no_warnings": True,
        "noplaylist": True,
        "format": FORMAT_SELECTOR,
    }
    with yt_dlp.YoutubeDL(options) as ydl:
        info = ydl.extract_info(
            "https://www.youtube.com/watch?v=" + video_id, download=False
        )
    if info.get("is_live"):
        raise BadRequest("live streams are not supported")
    formats = info.get("requested_formats") or [info]
    video = formats[0]
    audio = formats[1] if len(formats) > 1 else formats[0]
    entry = {
        "expires": now + RESOLVE_TTL_SECONDS,
        "video": video["url"],
        "audio": audio["url"],
        "user_agent": (video.get("http_headers") or {}).get("User-Agent"),
        "duration": int(info.get("duration") or 0),
    }
    with _resolve_lock:
        _resolve_cache[video_id] = entry
    return entry


def search(query, count):
    import yt_dlp

    options = {"quiet": True, "no_warnings": True, "extract_flat": True}
    with yt_dlp.YoutubeDL(options) as ydl:
        info = ydl.extract_info(f"ytsearch{count}:{query}", download=False)
    lines = []
    for entry in info.get("entries") or []:
        video_id = entry.get("id") or ""
        if not ID_RE.match(video_id):
            continue
        channel = entry.get("channel") or entry.get("uploader") or ""
        duration = int(entry.get("duration") or 0)
        lines.append(
            "\t".join(
                [video_id, clean_field(entry.get("title")), clean_field(channel), str(duration)]
            )
        )
    return "\n".join(lines) + "\n"


def make_thumb(video_id):
    with _thumb_lock:
        cached = _thumb_cache.get(video_id)
    if cached:
        return cached
    url = f"https://i.ytimg.com/vi/{video_id}/mqdefault.jpg"
    request = urllib.request.Request(url, headers={"User-Agent": "YT3D/1.0"})
    with urllib.request.urlopen(request, timeout=10) as response:
        jpeg = response.read(2_000_000)
    result = subprocess.run(
        [
            "ffmpeg", "-nostdin", "-loglevel", "error", "-i", "pipe:0",
            "-vf",
            f"scale={THUMB_W - 14}:{THUMB_H}:force_original_aspect_ratio=decrease,"
            f"pad={THUMB_W}:{THUMB_H}:0:0",
            "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "abgr", "pipe:1",
        ],
        input=jpeg, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20,
    )
    if result.returncode != 0 or len(result.stdout) != THUMB_BYTES:
        raise RuntimeError("thumbnail conversion failed")
    with _thumb_lock:
        if len(_thumb_cache) >= MAX_THUMB_CACHE:
            _thumb_cache.pop(next(iter(_thumb_cache)))
        _thumb_cache[video_id] = result.stdout
    return result.stdout


def ffmpeg_input_args(source_url, user_agent, start):
    args = ["ffmpeg", "-nostdin", "-loglevel", "error"]
    if user_agent:
        args += ["-user_agent", user_agent]
    if start > 0:
        args += ["-ss", str(start)]
    return args + ["-i", source_url]


def video_command(source_url, user_agent, start, w, h, fps, quality):
    scale = (
        f"fps={fps},scale={w}:{h}:force_original_aspect_ratio=decrease:flags=fast_bilinear,"
        f"pad={w}:{h}:(ow-iw)/2:(oh-ih)/2"
    )
    return ffmpeg_input_args(source_url, user_agent, start) + [
        "-an", "-vf", scale, "-c:v", "mjpeg", "-q:v", str(quality),
        "-pix_fmt", "yuvj420p", "-f", "image2pipe", "pipe:1",
    ]


def audio_command(source_url, user_agent, start):
    return ffmpeg_input_args(source_url, user_agent, start) + [
        "-vn", "-ac", "1", "-ar", str(AUDIO_RATE), "-f", "s16le", "pipe:1",
    ]


class Handler(BaseHTTPRequestHandler):
    server_version = "YT3D/1.0"
    allow_public = False

    def log_message(self, fmt, *args):
        sys.stderr.write("%s %s\n" % (self.address_string(), fmt % args))

    def reply(self, code, body=b"", content_type="text/plain; charset=utf-8"):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def client_allowed(self):
        if self.allow_public:
            return True
        try:
            address = ipaddress.ip_address(self.client_address[0])
        except ValueError:
            return False
        return address.is_private or address.is_loopback

    def do_GET(self):
        if not self.client_allowed():
            self.reply(403, "forbidden\n")
            return
        parsed = urllib.parse.urlparse(self.path)
        params = urllib.parse.parse_qs(parsed.query)
        parts = [p for p in parsed.path.split("/") if p]
        try:
            self.route(parts, params)
        except BadRequest as error:
            self.reply(400, f"{error}\n")
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as error:  # noqa: BLE001 - report and keep serving
            sys.stderr.write(f"error: {error!r}\n")
            try:
                self.reply(502, f"upstream error: {error}\n")
            except OSError:
                pass

    def route(self, parts, params):
        if parts == ["health"]:
            self.reply(200, "YT3D 1\n")
        elif parts == ["search"]:
            query = (params.get("q") or [""])[0].strip()
            if not query or len(query) > 200:
                raise BadRequest("q is required and must be under 200 characters")
            count = clamp_int(params, "n", 15, 1, 30)
            self.reply(200, search(query, count))
        elif len(parts) == 2 and parts[0] in ("thumb", "v", "a"):
            video_id = parts[1]
            if not ID_RE.match(video_id):
                raise BadRequest("invalid video id")
            if parts[0] == "thumb":
                self.reply(200, make_thumb(video_id), "application/octet-stream")
            elif parts[0] == "v":
                self.stream_video(video_id, params)
            else:
                self.stream_audio(video_id, params)
        else:
            self.reply(404, "not found\n")

    def pump(self, command, header, frame_mode):
        process = subprocess.Popen(
            command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, bufsize=0
        )
        try:
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(header)
            pending = bytearray()
            while True:
                chunk = process.stdout.read(16384)
                if not chunk:
                    break
                if frame_mode:
                    pending += chunk
                    for frame in split_jpeg_frames(pending):
                        self.wfile.write(struct.pack("<I", len(frame)) + frame)
                else:
                    self.wfile.write(chunk)
            self.wfile.flush()
        finally:
            process.kill()
            process.stdout.close()
            process.wait()

    def stream_video(self, video_id, params):
        start = clamp_int(params, "t", 0, 0, MAX_START_SECONDS)
        w = clamp_int(params, "w", 320, 128, 400, 2)
        h = clamp_int(params, "h", 180, 72, 240, 2)
        fps = clamp_int(params, "fps", 15, 5, 30)
        quality = clamp_int(params, "q", 6, 2, 31)
        source = resolve(video_id)
        command = video_command(source["video"], source["user_agent"], start, w, h, fps, quality)
        self.pump(command, b"YT3V" + struct.pack("<HHH", w, h, fps), True)

    def stream_audio(self, video_id, params):
        start = clamp_int(params, "t", 0, 0, MAX_START_SECONDS)
        source = resolve(video_id)
        self.pump(audio_command(source["audio"], source["user_agent"], start), b"", False)


def main():
    parser = argparse.ArgumentParser(description="YT3D helper server")
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument(
        "--allow-public", action="store_true",
        help="accept clients outside private network ranges (not recommended)",
    )
    args = parser.parse_args()
    Handler.allow_public = args.allow_public
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"YT3D server listening on {args.host}:{args.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
