"""End-to-end regression tests for legacy H.264/H.265 -> ANCLE/VMF1 conversion.

Run after building libancle:
    PYTHONPATH=python python3 -m unittest discover -s tests -v
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PYTHON = sys.executable
ENV = dict(os.environ, PYTHONPATH=str(ROOT / "python") + os.pathsep + os.environ.get("PYTHONPATH", ""))


def run(args, **kwargs):
    return subprocess.run(args, env=ENV, text=True, capture_output=True, **kwargs)


class LegacyConversionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not shutil.which("ffmpeg") or not shutil.which("ffprobe"):
            raise unittest.SkipTest("FFmpeg and ffprobe are required")
        probe = run([PYTHON, "-c", "import ancle"])
        if probe.returncode:
            raise unittest.SkipTest("libancle is not built or importable")
        enc = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], text=True,
                             capture_output=True).stdout
        cls.encoders = {line.split()[1] for line in enc.splitlines()
                        if len(line.split()) > 1 and line.startswith(" ")}
        cls.source_encoders = [name for name in ("libx264", "libx265") if name in cls.encoders]
        if not cls.source_encoders:
            raise unittest.SkipTest("FFmpeg has neither libx264 nor libx265")

    def test_legacy_video_and_audio_conversion(self):
        with tempfile.TemporaryDirectory(prefix="vmf1-convert-test-") as directory:
            tmp = Path(directory)
            for source_encoder in self.source_encoders:
                with self.subTest(source_encoder=source_encoder):
                    source = tmp / (source_encoder + ".mp4")
                    vmf = tmp / (source_encoder + ".vmf1")
                    ancl = tmp / (source_encoder + ".ancl")
                    command = [
                        "ffmpeg", "-hide_banner", "-v", "error", "-y",
                        "-f", "lavfi", "-i", "testsrc2=size=160x90:rate=24:duration=1",
                        "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=1",
                        "-map", "0:v:0", "-map", "1:a:0", "-c:v", source_encoder,
                        "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest", str(source),
                    ]
                    generated = subprocess.run(command, text=True, capture_output=True)
                    if generated.returncode:
                        self.skipTest("could not generate fixture: " + generated.stderr[-500:])

                    converted = run([PYTHON, "-m", "vmf1", "convert", str(source), str(vmf),
                                     "--video", "hevc-sw", "--preset", "8", "--crf", "35"])
                    self.assertEqual(converted.returncode, 0, converted.stderr)
                    verified = run([PYTHON, "-m", "vmf1", "verify", str(vmf)])
                    self.assertEqual(verified.returncode, 0, verified.stdout + verified.stderr)
                    self.assertIn("OK", verified.stdout)

                    audio_only = run([PYTHON, "-m", "vmf1", "convert", str(source), str(ancl),
                                      "--audio-bitrate", "96"])
                    self.assertEqual(audio_only.returncode, 0, audio_only.stderr)
                    self.assertGreater(ancl.stat().st_size, 64)
                    parsed = run([
                        PYTHON, "-c",
                        "import sys; from ancle import read_ancl; "
                        "h,p=read_ancl(sys.argv[1]); "
                        "assert h[:4] == b'ANCL' and p; "
                        "d=open(sys.argv[1],'rb').read(); "
                        "assert d.endswith(b'AnEd'); "
                        "ix=int.from_bytes(d[-12:-4],'little'); "
                        "assert d[ix:ix+4] == b'AnIx'",
                        str(ancl),
                    ])
                    self.assertEqual(parsed.returncode, 0, parsed.stderr)

                    anne = tmp / (source_encoder + ".anne")
                    anle_tool = ROOT / "anle" / "build" / "anle"
                    if anle_tool.exists():
                        lossless = run([PYTHON, "-m", "vmf1", "convert", str(source), str(anne)])
                        self.assertEqual(lossless.returncode, 0, lossless.stderr)
                        tested = run([str(anle_tool), "test", str(anne)])
                        self.assertEqual(tested.returncode, 0, tested.stderr)
                        self.assertIn("PCM hash matches", tested.stderr)
                        # The .anne must hold exactly what FFmpeg decodes from the source at 16 bits.
                        ref = tmp / "ref.wav"
                        dec = tmp / "dec.wav"
                        subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", str(source), "-map", "0:a:0",
                                        "-c:a", "pcm_s16le", str(ref)], check=True)
                        subprocess.run([str(anle_tool), "decode", str(anne), str(dec)], check=True,
                                       capture_output=True)
                        same = run([PYTHON, "-c",
                                    "import sys,soundfile as sf,numpy as np;"
                                    "a,_=sf.read(sys.argv[1],dtype='int16');b,_=sf.read(sys.argv[2],dtype='int16');"
                                    "sys.exit(0 if np.array_equal(a,b) else 1)", str(ref), str(dec)])
                        self.assertEqual(same.returncode, 0, "ANLE output differs from FFmpeg's decode")

    def test_m4a_to_anne_and_ancl(self):
        anle_tool = ROOT / "anle" / "build" / "anle"
        if not anle_tool.exists():
            self.skipTest("anle is not built")
        with tempfile.TemporaryDirectory(prefix="vmf1-m4a-test-") as directory:
            tmp = Path(directory)
            for name, codec in (("aac", ["-c:a", "aac", "-b:a", "128k"]), ("alac", ["-c:a", "alac"])):
                with self.subTest(codec=name):
                    src = tmp / (name + ".m4a")
                    made = subprocess.run(["ffmpeg", "-hide_banner", "-v", "error", "-y", "-f", "lavfi", "-i",
                                           "sine=frequency=330:sample_rate=44100:duration=2", "-ac", "2",
                                           *codec, str(src)], text=True, capture_output=True)
                    if made.returncode:
                        self.skipTest("could not make an .m4a: " + made.stderr[-300:])
                    for ext in (".anne", ".ancl"):
                        out = tmp / (name + ext)
                        r = run([PYTHON, "-m", "vmf1", "convert", str(src), str(out)])
                        self.assertEqual(r.returncode, 0, r.stderr)
                        self.assertGreater(out.stat().st_size, 64)
                    tested = run([str(anle_tool), "test", str(tmp / (name + ".anne"))])
                    self.assertIn("PCM hash matches", tested.stderr)


if __name__ == "__main__":
    unittest.main()
