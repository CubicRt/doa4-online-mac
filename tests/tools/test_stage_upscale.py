"""Tests for the command `upscale` (tools/doa2u_importer/stages/upscale.py and its part of cli.py).

  <the importer's python> -B tests/tools/test_stage_upscale.py -v        needs numpy and Pillow

The upscaler is fake_upscaler.py, started as a program of its own; pictures and game files are made up. Class WithTheGames needs the games
and says "skipped" with the variable's name without them: DOA2U_TEST_FOLDER, DOA4_TEST_FOLDER.
"""
import contextlib
import importlib.util
import io
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))


def _load(name):
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


stage_run = _load("test_stage_run")
made_up, needs_numpy = stage_run.made_up, stage_run.needs_numpy
read, write, tree, sha1, sha256 = stage_run.read, stage_run.write, stage_run.tree, stage_run.sha1, stage_run.sha256
if made_up.HAS_NUMPY:
    import numpy as np
    from PIL import Image
    from doa2u_importer import cli, importer
    from doa2u_importer.stages import StagesRefused, convert, kept, upscale

FAKE = os.path.join(HERE, "fake_upscaler.py")
REPORT = "stages_work/doa2u-upscale-20261226-203001.json"
NEVER = 10 ** 15            # free bytes

# Runs upscale_pictures in a program of its own, which a test can kill: the folder with the pictures, the work folder, the fake
KILLED = """import os, sys
sys.path.insert(0, sys.argv[1])
from PIL import Image
from doa2u_importer.stages import upscale
upscale.program = lambda tool: [sys.executable, "-I", "-B", tool]
pictures = {name: Image.open(os.path.join(sys.argv[2], name)) for name in sorted(os.listdir(sys.argv[2]))}
upscale.upscale_pictures(pictures, sys.argv[4], sys.argv[3])
"""


def picture(number, w=16, h=16, mode="RGB"):
    """A picture of its own for each number, with coarse shapes and a good contrast."""
    values = np.random.default_rng(number).integers(0, 256, (h // 4, w // 4, 3), dtype=np.uint8).repeat(4, 0).repeat(4, 1)
    return Image.fromarray(values, "RGB") if mode == "RGB" else Image.fromarray(values[:, :, 0], "L")


def some(count, **more):
    return {"p%03d" % n: picture(n, **more) for n in range(count)}


def points(image):
    return image.convert("RGB").tobytes()


def four_times(image):
    return image.convert("RGB").resize((image.width * 4, image.height * 4), Image.NEAREST)


def as_png(image):
    data = io.BytesIO()
    image.save(data, "PNG")
    return data.getvalue()


@needs_numpy
class WithTheFake(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.use_fake(os.path.join(folder.name, "fake"))
        self.work = os.path.join(folder.name, "Spiel \u00e9 \u30b2\u30fc\u30e0", "stages_work")
        os.makedirs(self.work)
        self.store = os.path.join(self.work, "pictures")

    def use_fake(self, home):
        self.home = home
        os.makedirs(home)
        self.orders()
        for patched in (mock.patch.dict(os.environ, {"FAKE_UPSCALER": home}),
                        mock.patch.object(upscale, "program", lambda tool: [sys.executable, "-I", "-B", tool])):
            patched.start()
            self.addCleanup(patched.stop)

    def orders(self, pictures=None, **more):
        """pictures: {picture: [answers]}"""
        more["pictures"] = {sha256(points(one)): answers for one, answers in pictures or ()}
        write(json.dumps(more).encode(), self.home, "orders.json")

    def starts(self):
        """What the upscaler was given at each start since the last call"""
        path = os.path.join(self.home, "starts.jsonl")
        if not os.path.exists(path):
            return []
        found = [json.loads(line) for line in read(path).decode("utf-8").splitlines()]
        os.remove(path)
        return found

    def upscale(self, pictures, **more):
        self.counts, self.lines = [], []
        return upscale.upscale_pictures(pictures, FAKE, self.work, progress=lambda *n: self.counts.append(n), log=self.lines.append, **more)

    @contextlib.contextmanager
    def refused(self, code, *texts):
        with self.assertRaises(StagesRefused) as e:
            yield
        self.assertEqual(e.exception.code, code, e.exception)
        for text in texts:
            self.assertIn(text, e.exception.text)

    def stored(self):
        return tree(self.store) if os.path.isdir(self.store) else {}

    def right(self, report, pictures):
        """Every picture has its own answer"""
        self.assertEqual(sorted(report.done), sorted(pictures))
        for name, one in pictures.items():
            self.assertEqual(report.done[name].size, (one.width * 4, one.height * 4), name)
            self.assertTrue(points(report.done[name]) == points(four_times(one)), name)


class Made(WithTheFake):
    def test_each_answer_goes_to_its_own_name(self):
        pictures = {**some(18), "wide": picture(50, 64, 16), "high": picture(51, 16, 64), "grey": picture(52, mode="L")}
        for order in ("forwards", "backwards"):
            with self.subTest(order):
                shutil.rmtree(self.store, ignore_errors=True)
                self.orders(order=order)
                report = self.upscale(pictures)
                self.right(report, pictures)
                self.assertEqual((report.kept_original, report.made, report.from_store), ([], 21, 0))

    def test_the_same_picture_under_two_names_is_made_once(self):
        pictures = {"a": picture(1), "b": picture(2), "c": picture(1), "grey": picture(3, mode="L"),
                    "grey too": picture(3, mode="L").convert("RGB")}
        self.right(self.upscale(pictures), pictures)
        self.assertEqual([len(one["files"]) for one in self.starts()], [3])
        self.assertEqual(self.counts, [(0, 5), (5, 5)])

    def test_the_same_points_in_another_size_are_another_picture(self):
        wide = picture(1, 64, 16)
        pictures = {"wide": wide, "high": Image.frombytes("RGB", (16, 64), wide.tobytes())}
        self.right(self.upscale(pictures), pictures)

    def test_how_the_upscaler_is_started(self):
        if os.name == "nt":             # this process may have been started with the setting already
            self.addCleanup(upscale.error_mode, upscale.error_mode(0))
        self.upscale(some(3))
        one, = self.starts()
        self.assertEqual(one["argv"], ["-i", "in", "-o", "out", "-n", "realesrgan-x4plus", "-s", "4", "-t", "200"])
        self.assertTrue(os.path.realpath(one["cwd"]).startswith(os.path.realpath(self.work) + os.sep), one["cwd"])
        self.assertTrue(all(name.isascii() and " " not in name for name in one["files"]), one["files"])
        if os.name == "nt":
            self.assertEqual(one["error_mode"] & 3, 3, "a missing library would show a message box")
            self.assertEqual((one["priority"], one["window"]), (0x4000, 0))       # below normal
            self.assertEqual(upscale.error_mode(), 0, "the importer's own setting is as before")
        else:
            self.assertGreater(one["priority"], os.getpriority(os.PRIO_PROCESS, 0))

    @unittest.skipUnless(os.name == "nt", "only the program for Windows has this fault")
    def test_a_folder_that_the_program_cannot_name(self):
        """Its short name is used, or the refusal says why. A folder that fits the code page keeps its name."""
        with contextlib.suppress(UnicodeEncodeError):
            self.work.encode("mbcs", "strict")
            self.skipTest("every letter fits this PC's code page")
        fits, asked = tempfile.gettempdir(), []
        with mock.patch.object(upscale, "_short_name", lambda path: asked.append(path) or path):
            self.assertEqual((upscale._nameable(fits), asked), (fits, []))
            with self.refused("upscaler-failed", "letters", os.path.join(self.work, "upscale")):
                self.upscale(some(3))
        self.assertEqual((self.starts(), len(asked), os.listdir(self.work)), ([], 1, ["pictures"]))

    def test_the_program_itself_is_started_by_its_whole_path(self):
        """The upscaler runs in another folder, where a relative path leads nowhere."""
        mock.patch.stopall()
        found = upscale.program(os.path.join("up scaler", "x.exe"))
        self.assertEqual(found, [os.path.join(os.getcwd(), "up scaler", "x.exe")])

    def batches(self, *sizes):
        """How many pictures of these sizes each start of the upscaler gets."""
        shutil.rmtree(self.store, ignore_errors=True)
        self.upscale({"p%d" % n: picture(n, *size) for n, size in enumerate(sizes)})
        return [len(one["files"]) for one in self.starts()]

    def test_batches_end_at_8_pictures_or_350000_points(self):
        self.assertEqual((upscale.BATCH, upscale.BATCH_POINTS), (8, 350000))
        self.assertEqual(self.batches(*[(16, 16)] * 17), [8, 8, 1])
        self.assertEqual(self.batches((512, 512), (256, 256), (512, 16), (512, 512), (512, 512)), [3, 1, 1])    # 335872; 262144 twice
        self.assertEqual(self.batches((700, 500), (16, 16)), [1, 1])                    # 350000 is full
        self.assertEqual(self.batches((400, 500), (300, 500), (16, 16)), [2, 1])        # so it is with two
        self.assertEqual(self.batches((16, 16), (1024, 512), (16, 16)), [1, 1, 1])      # one larger picture

    def test_progress_after_each_batch(self):
        self.upscale(some(18))
        self.assertEqual(self.counts, [(0, 18), (8, 18), (16, 18), (18, 18)])

    def test_the_log_names_every_chip_and_says_that_the_choice_is_not_known(self):
        report = self.upscale(some(9))
        self.assertEqual(report.gpu, "Fake Chip 5070, Fake(TM) Graphics")
        lines = [line for line in self.lines if "Fake" in line]
        self.assertEqual(lines, ["graphics chips: Fake Chip 5070, Fake(TM) Graphics. The upscaler does not say which one it uses"])

    def test_no_pictures(self):
        report = self.upscale({})
        self.assertEqual((report.done, report.kept_original, self.starts(), self.counts), ({}, [], [], [(0, 0)]))

    def test_nothing_but_the_finished_pictures_stays(self):
        self.upscale(some(3))
        self.assertEqual(os.listdir(self.work), ["pictures"])
        self.assertEqual(len(self.stored()), 3)
        for name in self.stored():
            self.assertRegex(name, r"^[0-9a-f]{64}\.png$")

    def test_finished_pictures_hold_no_file_open(self):
        pictures = some(3)
        for _ in ("made", "from the store"):
            report = self.upscale(pictures)
            os.rename(self.store, self.store + "x")
            shutil.rmtree(self.store + "x")
            self.right(report, pictures)
            self.upscale(pictures)


class Store(WithTheFake):
    def test_a_second_run_makes_none(self):
        pictures = some(10)
        self.upscale(pictures)
        before = self.stored()
        self.starts()
        report = self.upscale(pictures)
        self.right(report, pictures)
        self.assertEqual((self.starts(), self.counts, self.stored()), ([], [(10, 10)], before))
        self.assertEqual((report.made, report.from_store), (0, 10))

    def test_only_what_is_new_is_made(self):
        self.upscale(some(10))
        self.starts()
        pictures = some(12)
        report = self.upscale(pictures)
        self.right(report, pictures)
        self.assertEqual([len(one["files"]) for one in self.starts()], [2])
        self.assertEqual((self.counts, report.made, report.from_store), ([(10, 12), (12, 12)], 2, 10))

    def test_a_picture_in_the_store_that_is_not_right_is_made_again(self):
        pictures = some(7)
        self.upscale(pictures)
        whole = self.stored()
        names = [upscale.key_of(one) + ".png" for one in pictures.values()]
        good = read(self.store, names[0])
        for name, data in zip(names, (good[:len(good) // 2], b"", as_png(Image.new("RGB", (64, 64))),
                                      as_png(four_times(picture(1)).resize((32, 32))),
                                      b"something else")):
            write(data, self.store, name)
        os.remove(os.path.join(self.store, names[5]))
        os.makedirs(os.path.join(self.store, names[5]))
        self.starts()
        report = self.upscale(pictures)
        self.right(report, pictures)
        self.assertEqual([len(one["files"]) for one in self.starts()], [6])
        self.assertEqual(self.stored(), whole)

    def test_a_damaged_picture_goes_even_when_no_better_one_comes(self):
        pictures = some(12)
        self.upscale(pictures)
        name = upscale.key_of(pictures["p000"]) + ".png"
        write(b"", self.store, name)
        self.orders([(pictures["p000"], ["black"])])
        self.assertEqual(self.upscale(pictures).kept_original, ["p000"])
        self.assertNotIn(name, self.stored())

    def test_another_tile_model_or_version_makes_no_old_picture_count(self):
        pictures = some(3)
        self.upscale(pictures)
        for what in (dict(tile=100), "MODEL", "VERSION"):
            with self.subTest(what):
                self.starts()
                with contextlib.nullcontext() if isinstance(what, dict) else mock.patch.object(upscale, what, "another"):
                    self.assertEqual(self.upscale(pictures, **(what if isinstance(what, dict) else {})).made, 3)
                argv, = [one["argv"] for one in self.starts()]
                self.assertEqual(argv[argv.index("-t") + 1], "100" if what == dict(tile=100) else "200")
        self.assertEqual(self.upscale(pictures).made, 0)

    def test_the_version_is_the_one_of_the_package(self):
        with open(os.path.join(made_up.TOOLS, "doa2u_upscaler_asset.py"), encoding="utf-8") as f:
            text = f.read()
        release, date = upscale.VERSION.split("-")
        self.assertEqual(text.count("releases/download/%s/" % release), 1)
        self.assertEqual(text.count("ncnn-vulkan-%s-" % date), 2)               # the archives of both systems

    def test_only_unused_pictures_are_removed(self):
        pictures = some(5)
        report = self.upscale(pictures)
        used = self.stored()
        old, others = "0123456789abcdef" * 4 + ".png", ["notes.txt", "A" * 64 + ".png", "a" * 63 + ".png", "a" * 64 + ".png.bak"]
        for name in [old, *others]:
            write(b"x", self.store, name)
        os.makedirs(os.path.join(self.store, "b" * 64 + ".png"))
        upscale.remove_unused(self.work, report.keys, self.lines.append)
        self.assertEqual(sorted(self.stored()), sorted([*used, *others, "b" * 64 + ".png"]))
        self.assertEqual([line for line in self.lines if "removed" in line], [])


class Check(WithTheFake):
    """The picture check. The limits are those of ruling R56."""

    def fault(self, original, answer):
        return upscale.fault(original, answer if isinstance(answer, bytes) else as_png(answer))

    @staticmethod
    def squares(low, high, w=32, h=32):
        """Squares of 4 x 4 points in two greys: their contrast is half the difference."""
        y, x = np.mgrid[:h, :w] // 4
        return Image.fromarray(np.where((x + y) % 2, high, low).astype(np.uint8), "L").convert("RGB")

    def test_right_answers(self):
        for original in (picture(1), picture(2, 64, 16), self.squares(100, 180), Image.new("RGB", (16, 16), (9, 9, 9)),
                         Image.new("RGB", (2, 3), (200, 9, 9))):
            self.assertIsNone(self.fault(original, four_times(original)))

    def test_wrong_answers(self):
        one = picture(1, 64, 64)
        big = four_times(one)
        upper_half = Image.linear_gradient("L").point(lambda v: 255 * (v < 128))
        for what, answer in (("black", Image.new("RGB", big.size)), ("one colour", big.resize((1, 1), Image.BOX).resize(big.size)),
                             ("noise", Image.fromarray(np.random.default_rng(1).integers(0, 256, (256, 256, 3), dtype=np.uint8), "RGB")),
                             ("another picture", four_times(picture(2, 64, 64))),
                             ("half black", Image.composite(big, Image.new("RGB", big.size), upper_half))):
            with self.subTest(what):
                self.assertIn("does not look like", self.fault(one, answer) or "")

    def test_wrong_size_and_broken_files(self):
        one = picture(1)
        data = as_png(four_times(one))
        for size in ((64, 63), (63, 64), (32, 32), (128, 128), (16, 16)):
            self.assertIn("is %d x %d, not 64 x 64" % size, self.fault(one, four_times(one).resize(size)))
        for broken in (b"", data[:20], data[:len(data) // 2], b"GIF89a" + data, data[:60] + bytes([data[60] ^ 255]) + data[61:]):
            self.assertIn("cannot be read", self.fault(one, broken) or "")

    def test_grain_may_be_lost_or_made(self):
        """The upscaler does both, and it says nothing against the picture."""
        coarse = np.asarray(self.squares(80, 160)).astype(int)
        y, x = np.mgrid[:128, :128]
        grain = ((x + y) % 2 * 2 - 1)[:, :, None] * 60
        self.assertIsNone(self.fault(Image.fromarray((coarse + grain[:32, :32]).astype(np.uint8)), four_times(self.squares(80, 160))))
        big = np.asarray(four_times(self.squares(80, 160))).astype(int)
        self.assertIsNone(self.fault(self.squares(80, 160), Image.fromarray((big + grain).astype(np.uint8))))

    def test_an_original_smaller_than_a_block(self):
        self.assertIsNotNone(self.fault(Image.new("RGB", (2, 3), (200, 9, 9)), Image.new("RGB", (8, 12))))

    def test_the_limit_of_the_likeness(self):
        """An answer with less contrast: the difference is (1 - f) x 40 levels, divided by 40 + 10."""
        original = self.squares(80, 160)
        self.assertIsNone(self.fault(original, four_times(self.squares(120 - 23, 120 + 23))))       # 17 / 50 = 0.34
        self.assertIsNotNone(self.fault(original, four_times(self.squares(120 - 22, 120 + 22))))    # 18 / 50 = 0.36

    def test_the_limit_of_the_colour(self):
        original = self.squares(80, 160)
        for by, right in ((35, True), (-35, True), (36, False), (-36, False)):
            self.assertEqual(self.fault(original, four_times(self.squares(80 + by, 160 + by))) is None, right, by)
        blue = np.array(four_times(original))
        blue[:, :, 2] += 36
        self.assertIsNotNone(self.fault(original, Image.fromarray(blue)), "one of the three colours is enough")

    def test_originals_of_nearly_one_colour(self):
        """The likeness says nothing about them; the colour still tells black from right."""
        white = Image.new("RGB", (16, 16), (255, 255, 255))
        self.assertIsNotNone(self.fault(white, Image.new("RGB", (64, 64))))
        self.assertIsNone(self.fault(white, Image.new("RGB", (64, 64), (247, 247, 250))))
        faint = self.squares(200, 206)                       # contrast 3
        self.assertIsNone(self.fault(faint, Image.new("RGB", (128, 128), (203, 203, 203))))
        self.assertIsNotNone(self.fault(faint, Image.new("RGB", (128, 128))))

    def test_full_memory_is_not_a_broken_picture(self):
        with mock.patch.object(upscale.Image, "open", side_effect=MemoryError), self.assertRaises(MemoryError):
            self.fault(picture(1), picture(2))


class WrongAnswers(WithTheFake):
    def test_tried_once_more_and_taken(self):
        for what in ("black", "one colour", "small", "cut", "empty", "none"):
            with self.subTest(what):
                shutil.rmtree(self.store, ignore_errors=True)
                pictures = some(9)
                self.orders([(pictures["p002"], [what, "good"])])
                report = self.upscale(pictures)
                self.right(report, pictures)
                self.assertEqual(report.kept_original, [])
                self.assertEqual([len(one["files"]) for one in self.starts()], [8, 2])
                self.assertEqual(self.counts, [(0, 9), (7, 9), (9, 9)])
                self.assertTrue([line for line in self.lines if "p002" in line])

    def test_wrong_twice_the_original_stays(self):
        pictures = some(20)
        self.orders([(pictures["p002"], ["black"]), (pictures["p011"], ["none", "cut"])])
        report = self.upscale(pictures)
        self.assertEqual(report.kept_original, ["p002", "p011"])
        self.assertEqual(sorted(report.done), sorted(set(pictures) - {"p002", "p011"}))
        given = [key for one in self.starts() for key in one["pictures"]]
        self.assertEqual({given.count(key) for key in given}, {1, 2})
        self.assertEqual([given.count(sha256(points(pictures[name]))) for name in ("p002", "p011")], [2, 2])
        self.assertEqual(self.counts[-1], (20, 20))
        self.assertEqual(len(self.stored()), 18)

    def test_more_than_a_tenth_is_too_many(self):
        pictures = some(221)
        wrong = list(pictures)[::9][:23]
        self.orders([(pictures[name], ["black"]) for name in wrong[:22]])
        report = self.upscale(pictures)
        self.assertEqual((report.kept_original, len(report.done)), (wrong[:22], 199))
        self.orders([(pictures[name], ["black"]) for name in wrong])
        os.remove(os.path.join(self.store, upscale.key_of(pictures[wrong[22]]) + ".png"))       # the others count too, from the store
        with self.refused("too-many-bad", "23 of 221"):
            self.upscale(pictures)
        self.assertEqual(len(self.stored()), 198)

    def test_two_names_of_a_wrong_picture_are_two(self):
        pictures = {**some(19), "again": picture(0)}
        self.orders([(picture(0), ["black"])])
        self.assertEqual(self.upscale(pictures).kept_original, ["p000", "again"])
        pictures["and again"] = picture(0)
        with self.refused("too-many-bad", "3 of 21"):
            self.upscale(pictures)

    def test_a_chip_that_only_gives_black_is_not_tried_with_every_picture(self):
        self.orders(every=["black"])
        with self.refused("too-many-bad", "24 of 221"):
            self.upscale(some(221))
        self.assertEqual(len(self.starts()), 6)
        self.assertEqual(self.stored(), {})


class Starts(WithTheFake):
    def test_no_graphics_chip(self):
        for start in ("no driver", "no such chip", "missing library"):
            with self.subTest(start):
                self.orders(starts=[start])
                with self.refused("no-gpu", "Vulkan"):
                    self.upscale(some(20))
                self.assertEqual(len(self.starts()), 1)
                self.assertEqual(os.listdir(self.work), ["pictures"])

    def test_two_failed_starts_in_a_row(self):
        for start, last in (("no models", "unknown model dir type"), ("cut model", "layer load_model 272 Conv_319 failed"),
                            ("crash after 0", "Fake(TM) Graphics")):
            with self.subTest(start):
                self.orders(starts=[start])
                with self.refused("upscaler-failed"):
                    self.upscale(some(20))
                self.assertEqual(len(self.starts()), 2)
                self.assertTrue([line for line in self.lines if last in line], self.lines)

    def test_one_failed_start_is_forgiven(self):
        pictures = some(20)
        self.orders(starts=["crash after 0", "good", "crash after 0", "good"])
        self.right(self.upscale(pictures), pictures)
        self.assertEqual(len(self.starts()), 5)
        shutil.rmtree(self.store)
        self.orders(starts=["crash after 0", "crash after 3", "crash after 0", "good"])         # the second made something
        self.right(self.upscale(pictures), pictures)

    def test_a_failed_start_is_no_try_of_its_pictures(self):
        pictures = some(8)
        self.orders([(pictures["p003"], ["good", "black", "good"])], starts=["cut model", "good"])
        self.right(self.upscale(pictures), pictures)

    def test_what_was_finished_before_a_crash_is_taken(self):
        pictures = some(16)
        self.orders(starts=["crash after 3", "crash after 2", "crash after 1", "good"])
        self.right(self.upscale(pictures), pictures)            # the pictures it did not come to have not used up a try
        self.assertEqual(self.counts, [(0, 16), (3, 16), (5, 16), (6, 16), (14, 16), (16, 16)])

    def test_a_wrong_answer_before_a_crash_is_a_try(self):
        pictures = some(20)
        self.orders([(pictures["p001"], ["black"])], starts=["crash after 3", "good"])
        self.assertEqual(self.upscale(pictures).kept_original, ["p001"])
        self.assertEqual(sum(sha256(points(pictures["p001"])) in one["pictures"] for one in self.starts()), 2)

    def test_what_was_finished_stays_after_a_refusal(self):
        self.orders(starts=["good", "crash after 3", "cut model"])
        with self.refused("upscaler-failed"):
            self.upscale(some(30))
        self.assertEqual((len(self.starts()), len(self.stored())), (4, 11))

    def test_the_program_ends_well_but_gives_nothing(self):
        """That is not a failed start: each picture has its two tries."""
        self.orders(every=["none"])
        with self.refused("too-many-bad"):
            self.upscale(some(20))
        self.assertEqual(len(self.starts()), 2)

    def test_the_program_is_not_there(self):
        with mock.patch.object(upscale, "program", lambda tool: [os.path.join(self.home, "nothing.exe")]), self.refused("upscaler-failed"):
            self.upscale(some(20))

    def test_a_start_without_an_end(self):
        self.orders(starts=["wait after 2"])
        with mock.patch.object(upscale, "LONGEST_START", 3):
            started = time.monotonic()
            self.orders(starts=["wait after 2", "good"])
            pictures = some(4)
            self.right(self.upscale(pictures), pictures)
        self.assertLess(time.monotonic() - started, 60)
        self.assertTrue([line for line in self.lines if "3 seconds" in line], self.lines)


class Space(WithTheFake):
    def free(self, *free):
        """free bytes at each look; the last one stays"""
        free = list(free)
        return mock.patch.object(upscale.shutil, "disk_usage", lambda path: mock.Mock(free=free.pop(0) if len(free) > 1 else free[0]))

    def test_looked_for_before_the_start(self):
        pictures = {"p%d" % n: picture(n, 512, 512) for n in range(4)}
        needed = 4 * 512 * 512 * 37 + 40 * 350000        # each picture, and one batch of pictures and answers
        with self.free(needed - 1), self.refused("no-space", "%d MB" % -(-needed // 10 ** 6), "%d MB" % ((needed - 1) // 10 ** 6)):
            self.upscale(pictures)
        self.assertEqual(self.starts(), [])
        with self.free(needed):
            self.upscale(pictures)

    def test_a_small_run_needs_no_more_room_for_its_batch_than_it_has(self):
        with self.free(16 * 16 * (37 + 40)):
            self.upscale(some(1))

    def test_leftovers_go_before_the_look(self):
        write(b"half", self.work, "upscale/out/00.png")
        with self.free(0), self.refused("no-space"):
            self.upscale(some(1))
        self.assertEqual(os.listdir(self.work), ["pictures"])

    def test_finished_pictures_need_none(self):
        pictures = some(5)
        self.upscale(pictures)
        with self.free(0):
            self.right(self.upscale(pictures), pictures)

    def test_a_disk_that_fills_up_is_not_the_chips_fault(self):
        self.orders(every=["cut"])
        with self.free(NEVER, 1000), self.refused("no-space"):
            self.upscale(some(20))
        self.assertEqual(len(self.starts()), 1)


class Killed(WithTheFake):
    def test_at_most_one_batch_is_made_again(self):
        pictures = some(40)
        folder = os.path.join(self.home, "pictures")
        os.makedirs(folder)
        for name, one in pictures.items():
            one.save(os.path.join(folder, name), "PNG")
        self.orders(starts=["good", "good", "wait after 5"])
        run = subprocess.Popen([sys.executable, "-B", "-c", KILLED, made_up.TOOLS, folder, self.work, FAKE], stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        with run:
            waiting = os.path.join(self.home, "waiting")
            until = time.monotonic() + 60
            while not (os.path.exists(waiting) and read(waiting)) and time.monotonic() < until and run.poll() is None:
                time.sleep(0.05)
            run.kill()                      # the game kills both, by its job object
            os.kill(int(read(waiting)), signal.SIGTERM if os.name == "nt" else signal.SIGKILL)
        first, before = [set(one["pictures"]) for one in self.starts()], self.stored()
        self.assertEqual(([len(one) for one in first], len(before)), ([8, 8, 8], 16))
        self.assertIn("upscale", os.listdir(self.work))
        self.orders()
        self.right(self.upscale(pictures), pictures)
        again = set().union(*(one["pictures"] for one in self.starts()))
        self.assertEqual(again & set().union(*first), first[2])
        self.assertEqual({name: data for name, data in self.stored().items() if name in before}, before)
        self.assertEqual(os.listdir(self.work), ["pictures"])

    def test_leftovers_go_also_when_nothing_is_to_be_made(self):
        self.upscale(some(3))
        write(b"half", self.work, "upscale/out/00.png")
        self.upscale(some(3))
        self.assertEqual(os.listdir(self.work), ["pictures"])

    @unittest.skipUnless(os.name == "nt", "only Windows refuses to remove an open file")
    def test_leftovers_that_are_in_use(self):
        write(b"half", self.work, "upscale/out/00.png")
        with open(os.path.join(self.work, "upscale", "out", "00.png"), "rb"), mock.patch("doa2u_importer.reuse.RENAME_WAIT", 0), \
                self.refused("locked", "upscale"):
            self.upscale(some(3))


@needs_numpy
class Command(stage_run.Command):
    """The command line, with the made-up games of test_stage_run.py and the DOA2U files kept by an earlier run."""
    use_fake, orders, starts = WithTheFake.use_fake, WithTheFake.orders, WithTheFake.starts

    def setUp(self):
        super().setUp()
        self.use_fake(os.path.join(self.root, "fake"))
        self.kept = {name: self.source().doa2u(name) for name in kept.ENTRIES}
        self.kept[kept.XBE] = self.source().xbe()
        for name, data in {**self.kept, kept.LIST: kept.write_list(self.kept)}.items():
            write(data, self.ud, "stages_work/sources", name)
        self.sent = {stage: {"tex_%03d_rgb" % n: picture(100 * i + n) for n in range(5)} for i, stage in enumerate(convert.STAGES)}
        self.sent[convert.STAGES[0]]["tex_000_a"] = picture(77, mode="L")
        self.patch(convert, "pictures_to_upscale", lambda stage, files, log=None: self.answer(stage))
        self.finished = None
        real = upscale._Run.use_pictures

        def use_pictures(run, files, finished):
            self.files, self.finished = files, finished
            return real(run, files, finished)
        self.patch(upscale._Run, "use_pictures", use_pictures)

    def source(self):
        return convert.StageSources(*(os.path.join(self.doa2u, name) for name in ("datahdd.afs", "datadvd.afs")),
                                    os.path.join(self.game, "stg.afs"), os.path.join(self.doa2u, "DOA2.xbe"))

    def answer(self, stage):
        if isinstance(self.sent[stage], Exception):
            raise self.sent[stage]
        return self.sent[stage]

    def arguments(self, *more):
        return ["upscale", "--user-data", self.ud, "--game", self.game, "--tool", FAKE, "--progress", *more]

    def report(self):
        return json.loads(read(self.ud, REPORT))

    def result(self, code, text, *arguments):
        """The command is refused with these lines at its end, and with a text that starts so."""
        exit_code, lines = self.command(*arguments)
        self.assertEqual((exit_code, lines[-1]), (1, "@result failed -"))
        self.assertTrue(lines[-2].startswith("@refused %s %s" % (code, text)), lines[-2])
        self.assertTrue(self.errors.getvalue().startswith("upscaling refused: %s: %s" % (code, text)), self.errors.getvalue())
        self.assertIsNone(self.finished)

    def stored(self):
        return {name for name in tree(self.ud) if name.startswith("stages_work/pictures/")}


class Commands(Command):
    def test_from_nothing_and_again(self):
        before = tree(self.ud)
        code, lines = self.command()
        self.assertEqual((code, self.errors.getvalue()), (0, ""))
        self.assertEqual([line for line in lines if line.startswith("@")],
                         ["@phase pictures", "@progress 0 16", "@progress 8 16", "@progress 16 16",
                          "@result pictures " + os.path.join(self.ud, *REPORT.split("/"))])
        self.assertEqual(sorted(self.finished), sorted(convert.STAGES))
        for stage, sent in self.sent.items():
            self.assertEqual({name: points(one) for name, one in self.finished[stage].items()},
                             {name: points(four_times(one)) for name, one in sent.items()})
        report = self.report()
        self.assertEqual((report["result"], report["pictures"]), ("pictures", {"all": 16, "made": 16, "from_store": 0, "kept_original": []}))
        self.assertEqual((report["graphics_chips"], report["failed"]), ("Fake Chip 5070, Fake(TM) Graphics", []))
        self.assertEqual({name: data for name, data in tree(self.ud).items() if name not in self.stored()},
                         {**before, "stages_work/doa2u.lock": "lock", "stages_work/pictures": "folder", REPORT: sha1(read(self.ud, REPORT))})
        self.starts()
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        code, lines = self.command()
        self.assertEqual((code, self.starts()), (0, []))
        self.assertIn("@progress 16 16", lines)
        self.assertEqual(self.report()["pictures"], {"all": 16, "made": 0, "from_store": 16, "kept_original": []})

    def test_the_report_names_the_pictures_that_stay_original(self):
        self.orders([(self.sent["03_aquarium_sea"]["tex_004_rgb"], ["black"])])
        self.assertEqual(self.command()[0], 0)
        self.assertEqual(self.report()["pictures"], {"all": 16, "made": 15, "from_store": 0, "kept_original": ["aquarium/tex_004_rgb"]})
        self.assertNotIn("tex_004_rgb", self.finished["03_aquarium_sea"])
        self.assertIn("tex_004_rgb", self.finished["01_frozen_peaks"])

    def test_no_set_marker_or_kept_file_is_touched(self):
        """Not even what the command `stages` would clear away."""
        self.installed(upscaled=("aquarium",))
        self.waits(set_aside=True)
        write(b"half", self.ud, "stages_work/doa2u.new/manifest.txt")
        for name in ("doa2u.part/x", "doa2u.part.ready", "doa2u.ready.before", "sources.new/env_GL.wva", "doa2u-xbe/DOA2.xbe", "doa2u-xbe.ours"):
            write(b"x", self.ud, "stages_work", name)
        before = tree(self.ud)
        self.assertEqual(self.command()[0], 0)
        after = tree(self.ud)
        self.assertEqual({name: after.get(name) for name in before}, before)
        self.orders(starts=["no driver"])
        shutil.rmtree(os.path.join(self.ud, "stages_work", "pictures"))
        self.finished = None
        self.result("no-gpu", "")
        self.assertEqual({name: tree(self.ud).get(name) for name in before}, before)

    def test_refusals_of_the_upscaler(self):
        for code, orders in (("no-gpu", dict(starts=["no driver"])), ("upscaler-failed", dict(starts=["cut model"])),
                             ("too-many-bad", dict(every=["black"]))):
            with self.subTest(code):
                self.orders(**orders)
                self.result(code, "")
                report = self.report()
                self.assertEqual((report["result"], report["refusal"]["code"]), ("refused", code))
                self.assertTrue(report["refusal"]["traceback"])
                self.no_report()

    def no_report(self):
        os.remove(os.path.join(self.ud, *REPORT.split("/")))

    def test_no_space(self):
        with mock.patch.object(upscale.shutil, "disk_usage", lambda path: mock.Mock(free=1000)):
            self.result("no-space", "")

    def test_files_that_are_missing(self):
        os.rename(os.path.join(self.game, "stg.afs"), os.path.join(self.game, "away"))
        self.result("missing-file", "stg.afs")
        os.rename(os.path.join(self.game, "away"), os.path.join(self.game, "stg.afs"))
        os.remove(os.path.join(self.ud, "stages_work", "sources", "env_GL.wva"))
        self.result("missing-file", "env_GL.wva")
        shutil.rmtree(os.path.join(self.ud, "stages_work", "sources"))
        self.result("missing-file", "no DOA2U files were kept")
        self.assertEqual(self.starts(), [])
        self.result("failed", "there is no user data folder", "upscale", "--user-data", self.ud + "x", "--game", self.game, "--tool", FAKE,
                    "--progress")

    def test_the_lock_is_the_one_of_the_command_stages(self):
        with importer._Lock(os.path.join(self.ud, "stages_work", "doa2u.lock")):
            self.result("locked", "another DOA2U import is running")
        self.assertEqual((self.starts(), os.path.exists(os.path.join(self.ud, *REPORT.split("/")))), ([], False))

    def test_a_stage_that_cannot_be_read_does_not_stop_the_others(self):
        self.assertEqual(self.command()[0], 0)
        all_three = self.stored()
        self.no_report()
        self.sent["01_frozen_peaks"] = StagesRefused("game-files", "01_frozen_peaks")
        self.assertEqual(self.command()[0], 0)
        self.assertEqual(sorted(self.finished), ["02_new_zack_island_bc", "03_aquarium_sea"])
        self.assertEqual([(one["stage"], one["code"]) for one in self.report()["failed"]], [("frozen_peaks", "game-files")])
        self.assertEqual(self.stored(), all_three, "its pictures are not unused")
        self.finished = None
        self.sent = {stage: StagesRefused("game-files", stage) for stage in convert.STAGES}
        self.result("game-files", "01_frozen_peaks")

    def test_a_fault_that_is_about_all_stages_ends_the_run(self):
        for error, code, text in ((StagesRefused("locked", "stg.afs"), "locked", "stg.afs"), (MemoryError(), "failed", "not enough memory")):
            self.sent["01_frozen_peaks"] = error
            self.result(code, text)
        self.assertEqual(self.starts(), [])

    def test_pictures_that_no_stage_uses_any_more(self):
        self.assertEqual(self.command()[0], 0)
        before = self.stored()
        old = self.sent["03_aquarium_sea"].pop("tex_001_rgb")
        self.sent["03_aquarium_sea"]["tex_009_rgb"] = picture(999)
        self.orders(starts=["no driver"])
        self.finished = None
        self.result("no-gpu", "")
        self.assertEqual(self.stored(), before, "only a complete run removes them")
        self.orders()
        self.assertEqual(self.command()[0], 0)
        self.assertEqual(before - self.stored(), {"stages_work/pictures/%s.png" % upscale.key_of(old)})
        self.assertEqual(len(self.stored()), 16)

    def test_without_the_switch_there_are_no_marked_lines_and_the_game_changes_nothing(self):
        arguments = self.arguments("--from-game")
        arguments.remove("--progress")
        code, lines = self.command(*arguments)
        self.assertEqual((code, [line for line in lines if line.startswith("@")]), (0, []))
        self.assertTrue(lines)
        self.assertEqual(len(self.stored()), 16)

    def test_the_arguments(self):
        for missing in ("--user-data", "--game", "--tool"):
            arguments = self.arguments()
            at = arguments.index(missing)
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(cli.main(arguments[:at] + arguments[at + 2:]), 2, missing)

    def test_an_importer_that_is_not_whole(self):
        with mock.patch.dict(sys.modules, {"doa2u_importer.stages.upscale": None}):
            with mock.patch.object(sys.modules["doa2u_importer.stages"], "upscale", None):
                del sys.modules["doa2u_importer.stages"].upscale
                self.result("failed", "the importer is not whole")

    def test_an_unfinished_report_is_cleared_by_the_command_stages(self):
        self.assertTrue(stage_run.run.TEMPORARY.fullmatch("doa2u-upscale-20260101-000000.json.tmp7"))
        self.assertFalse(stage_run.run.TEMPORARY.fullmatch("doa2u-upscale-20260101-000000.json"))


class WholeStages(Command):
    """The made-up stages themselves, with all their pictures."""

    def test_one_run_from_an_empty_store_gives_the_stages(self):
        """The old converter needed two for Frozen Peaks."""
        real = REAL_PICTURES
        self.sent = {stage: real(stage, self.source()) for stage in convert.STAGES}
        self.assertEqual(self.command()[0], 0)
        first = self.finished
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        self.assertEqual(self.command()[0], 0)
        for stage in convert.STAGES:
            self.assertEqual(sorted(first[stage]), sorted(self.sent[stage]))
            one, other = (stage_run.REAL_BUILD(stage, self.files, pictures) for pictures in (first[stage], self.finished[stage]))
            self.assertTrue(one == other, stage)


REAL_PICTURES = convert.pictures_to_upscale if made_up.HAS_NUMPY else None


@needs_numpy
class WithTheGames(made_up.WithTheGames):
    def test_pictures_that_we_drew_for_new_zack_island_are_not_sent(self):
        made = convert._new_zack_island(self.sources, True, lambda _: None)
        ours = range(len(made.textures) - 3, len(made.textures))
        sent = convert.pictures_to_upscale(convert.STAGES[1], self.sources)
        self.assertEqual([name for name in sent if int(name.split("_")[1]) in ours], [])
        self.assertTrue({mesh[3]["tex0"] for mesh in made.meshes} & set(ours), "they are in use, so this says something")


if __name__ == "__main__":
    unittest.main()
