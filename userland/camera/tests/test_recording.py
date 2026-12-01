#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""On macOS, run with Xcode Command Line Tools and ffmpeg/ffprobe on PATH."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class RecordingTest(unittest.TestCase):
    def check_movie(self, path, expected_times, duration, channels):
        probe = subprocess.check_output([
            "ffprobe", "-v", "error", "-show_format", "-show_streams", "-show_frames",
            "-of", "json", str(path),
        ])
        data = json.loads(probe)
        self.assertIn("mov", data["format"]["format_name"].split(","))
        self.assertEqual(data["format"]["tags"]["major_brand"], "qt  ")
        self.assertEqual(len(data["streams"]), 1)
        stream = data["streams"][0]
        self.assertEqual((stream["codec_name"], stream["width"], stream["height"]),
                         ("mjpeg", 64, 48))
        self.assertAlmostEqual(float(stream["duration"]), duration, delta=0.003)
        pts = [float(frame["pts_time"]) for frame in data["frames"]]
        self.assertEqual(len(pts), len(expected_times))
        for actual, expected in zip(pts, expected_times):
            self.assertAlmostEqual(actual, expected, delta=0.003)

        raw = subprocess.check_output([
            "ffmpeg", "-nostdin", "-v", "error", "-i", str(path), "-map", "0:v:0",
            "-vsync", "0", "-pix_fmt", "rgb24", "-f", "rawvideo", "-",
        ])
        frame_bytes = 64 * 48 * 3
        self.assertEqual(len(raw), frame_bytes * len(channels))
        for index, channel in enumerate(channels):
            offset = index * frame_bytes + (24 * 64 + 32) * 3
            rgb = raw[offset:offset + 3]
            self.assertGreater(rgb[channel], 150, tuple(rgb))
            self.assertLess(max(v for i, v in enumerate(rgb) if i != channel), 80, tuple(rgb))

    @unittest.skipUnless(sys.platform == "darwin", "requires macOS AppKit and AVFoundation")
    def test_recorder(self):
        camera = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            fixture = work / "movie_fixture"
            subprocess.run([
                "xcrun", "--sdk", "macosx", "clang", "-fobjc-arc", "-fblocks", "-Wall",
                "-Wextra", "-Werror", "-mmacosx-version-min=14.0",
                str(camera / "MovieRecorder.m"), str(camera / "tests/movie_fixture.m"),
                "-framework", "AppKit", "-framework", "Foundation", "-framework", "AVFoundation",
                "-framework", "CoreMedia", "-framework", "CoreFoundation", "-o", str(fixture),
            ], check=True)
            movies = work / "movies"
            movies.mkdir()
            subprocess.run([fixture, movies], check=True, timeout=90)
            self.assertEqual(sorted(p.name for p in movies.iterdir()),
                             ["collision.mov", "colours.mov", "single.mov"])
            self.assertEqual((movies / "collision.mov").read_bytes(), b"keep this file")
            self.check_movie(movies / "colours.mov", [0, 0.2, 0.65], 1.0, [0, 1, 2])
            self.check_movie(movies / "single.mov", [0], 0.5, [2])


if __name__ == "__main__":
    unittest.main()
