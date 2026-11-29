"""Server tests that need only ffmpeg: frame splitting, stream framing and the
private network check. yt-dlp is replaced by a local test video."""

import struct
import subprocess
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from http.server import ThreadingHTTPServer
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "server"))
import yt3d_server as server  # noqa: E402

VIDEO_ID = "abcdefghijk"


def make_test_video(path):
    subprocess.run(
        ["ffmpeg", "-nostdin", "-loglevel", "error", "-y",
         "-f", "lavfi", "-i", "testsrc=size=640x360:rate=30:duration=2",
         "-f", "lavfi", "-i", "sine=frequency=440:duration=2",
         "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest", str(path)],
        check=True,
    )


class ServerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.video = Path(cls.tmp.name) / "test.mp4"
        make_test_video(cls.video)
        cls.original_resolve = server.resolve
        server.resolve = lambda vid: {
            "video": str(cls.video), "audio": str(cls.video),
            "user_agent": None, "duration": 2, "expires": 1e18,
        }
        server.Handler.allow_public = False
        cls.httpd = ThreadingHTTPServer(("127.0.0.1", 0), server.Handler)
        cls.port = cls.httpd.server_address[1]
        threading.Thread(target=cls.httpd.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        server.resolve = cls.original_resolve
        cls.tmp.cleanup()

    def get(self, path):
        return urllib.request.urlopen(f"http://127.0.0.1:{self.port}{path}", timeout=60)

    def test_split_frames_handles_partial_input(self):
        frame_a = b"\xff\xd8" + b"a" * 10 + b"\xff\x00" + b"b" * 4 + b"\xff\xd9"
        frame_b = b"\xff\xd8" + b"c" * 7 + b"\xff\xd9"
        data = bytearray(frame_a + frame_b[:5])
        self.assertEqual(server.split_jpeg_frames(data), [frame_a])
        data += frame_b[5:]
        self.assertEqual(server.split_jpeg_frames(data), [frame_b])
        self.assertEqual(len(data), 0)

    def test_health(self):
        self.assertEqual(self.get("/health").read(), b"YT3D 1\n")

    def test_rejects_bad_ids_and_parameters(self):
        for path in ("/v/short", "/a/..%2F..%2Fetc", "/v/abcdefghijk?w=9999", "/v/abcdefghijk?fps=x"):
            with self.assertRaises(urllib.error.HTTPError) as ctx:
                self.get(path)
            self.assertEqual(ctx.exception.code, 400, path)

    def test_video_stream_framing(self):
        body = self.get(f"/v/{VIDEO_ID}?w=320&h=180&fps=10&q=8").read()
        self.assertEqual(body[:4], b"YT3V")
        w, h, fps = struct.unpack("<HHH", body[4:10])
        self.assertEqual((w, h, fps), (320, 180, 10))
        pos, frames = 10, 0
        while pos < len(body):
            (length,) = struct.unpack("<I", body[pos:pos + 4])
            frame = body[pos + 4:pos + 4 + length]
            self.assertEqual(len(frame), length)
            self.assertEqual(frame[:2], b"\xff\xd8")
            self.assertEqual(frame[-2:], b"\xff\xd9")
            pos += 4 + length
            frames += 1
        self.assertEqual(pos, len(body))
        self.assertGreaterEqual(frames, 18)  # 2 s at 10 fps
        self.assertLessEqual(frames, 22)

    def test_audio_stream_is_pcm(self):
        body = self.get(f"/a/{VIDEO_ID}").read()
        seconds = len(body) / 2 / server.AUDIO_RATE
        self.assertAlmostEqual(seconds, 2.0, delta=0.15)
        self.assertEqual(len(body) % 2, 0)
        self.assertTrue(any(body))  # not silence

    def test_start_offset_shortens_stream(self):
        full = len(self.get(f"/a/{VIDEO_ID}").read())
        part = len(self.get(f"/a/{VIDEO_ID}?t=1").read())
        self.assertLess(part, full * 0.7)

    def test_thumbnail_conversion_size(self):
        jpeg = subprocess.run(
            ["ffmpeg", "-nostdin", "-loglevel", "error", "-f", "lavfi", "-i",
             "testsrc=size=320x180:rate=1", "-frames:v", "1", "-f", "mjpeg", "pipe:1"],
            check=True, stdout=subprocess.PIPE).stdout

        class FakeResponse:
            def __enter__(self_inner):
                return self_inner

            def __exit__(self_inner, *args):
                return False

            def read(self_inner, n=-1):
                return jpeg

        original = urllib.request.urlopen
        urllib.request.urlopen = lambda *a, **k: FakeResponse()
        try:
            data = server.make_thumb("zzzzzzzzzzz")
        finally:
            urllib.request.urlopen = original
        self.assertEqual(len(data), server.THUMB_BYTES)


if __name__ == "__main__":
    unittest.main()
