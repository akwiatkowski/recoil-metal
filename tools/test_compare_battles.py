"""Exercise the battle comparison gate without a renderer or mounted game data."""
import json
import shutil
import unittest
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
from tempfile import TemporaryDirectory

from PIL import Image

from capture_battles import HEIGHT, TRIALS, WIDTH
from compare_battles import VIEWS, main


class BattleComparisonTest(unittest.TestCase):
    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.baseline = Path(temporary.name) / "baseline"
        self.current = Path(temporary.name) / "current"
        self.output = Path(temporary.name) / "output"
        self.baseline.mkdir()
        for unit in TRIALS:
            for index, (side, seconds) in enumerate(VIEWS):
                frame = Image.new("RGB", (WIDTH, HEIGHT))
                frame.paste((0, 100, 255), (630, 350, 650, 370))
                x = 700 + index * 10
                frame.paste("white", (x, 350, x + 10, 360))
                frame.save(self.baseline / f"{unit}-{side}-{seconds}s.png", compress_level=1)
        shutil.copytree(self.baseline, self.current)
        self.shot = self.current / "UEL0201-east-0.1s.png"

    def compare(self, expected_exit):
        with redirect_stdout(StringIO()), redirect_stderr(StringIO()):
            code = main([str(self.baseline), str(self.current), str(self.output)])
        report = json.loads((self.output / "report.json").read_text())
        self.assertEqual(code, expected_exit, report)
        return report

    def test_hud_and_isolated_noise_pass_but_a_thin_blue_bolt_fails(self):
        with Image.open(self.shot) as frame:
            frame.paste("white", (0, 0, WIDTH, 80))
            frame.paste((0, 0, 24), (10, 360, 33, 361))
            frame.save(self.shot)
            self.compare(0)
            frame.putpixel((33, 360), (0, 0, 24))
            frame.save(self.shot)
        report = self.compare(1)
        failures = [pair for pair in report["pairs"] if not pair["passed"]]
        self.assertEqual([pair["capture"] for pair in failures], [self.shot.name])
        self.assertEqual(failures[0]["changed_pixels"], 24)
        with Image.open(self.output / failures[0]["diff"]) as diff:
            self.assertEqual(diff.getbbox(), (10, 130, 34, 131))

    def test_broad_brightening_below_pixel_threshold_fails_mean_error(self):
        with Image.open(self.shot) as frame:
            frame.point(lambda value: value + 2).save(self.shot)
        report = self.compare(1)
        self.assertTrue(all(pair["changed_pixels"] == 0 for pair in report["pairs"]))

    def test_missing_in_both_corrupt_wrong_size_and_frozen_are_invalid(self):
        self.compare(0)
        self.shot.unlink()
        (self.baseline / self.shot.name).unlink()
        (self.current / "UEL0201-west-0.6s.png").write_bytes(b"not a PNG")
        Image.new("RGB", (64, 64)).save(self.baseline / "UEL0303-west-0.6s.png")
        shutil.copyfile(self.current / "URL0402-west-0.1s.png", self.current / "URL0402-west-0.6s.png")
        Image.new("RGB", (WIDTH, HEIGHT)).save(self.current / "UEL0303-east-0.1s.png")
        report = self.compare(2)
        self.assertEqual(report["status"], "invalid")
        self.assertFalse((self.output / f"{self.shot.stem}-diff.png").exists())
        for reason in (self.shot.name, "UEL0201-west-0.6s.png", "wrong size", "frozen battle", "no visible trial hull"):
            self.assertTrue(any(reason in error for error in report["errors"]), reason)


if __name__ == "__main__":
    unittest.main()
