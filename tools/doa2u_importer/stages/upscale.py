"""The command `upscale`: has the pictures of the three stages made four times as wide and high, checks them and keeps them.

    python -m doa2u_importer upscale --user-data D --game G --tool <realesrgan-ncnn-vulkan> [--from-game] [--progress]

The pictures come from the DOA2U files that the command `stages` kept (kept.py) and from DOA4's stg.afs in --game. --tool is the program
of the upscaler package; its model lies beside it in models/.

  <ud>/stages_work/pictures/<key>.png   the finished pictures. The key is made from the picture that was sent, the model, the program's
                                        version and the tile size (key_of), so a picture of something else never counts
  <ud>/stages_work/upscale/             the work folder of one start of the upscaler: in/ and out/. It goes at the start and the end
  <ud>/stages_work/doa2u.lock           the lock of the command `stages`
  <ud>/stages_work/doa2u-upscale-<stamp>.json   the report
Sets, their markers and the kept files are never touched.

The run can be killed at any moment. An answer is checked in the work folder and then renamed into pictures/, so at most the pictures of
one start are made again. Pictures from there are checked like new ones, since a PC that loses its power can leave broken files.

A picture whose answer is missing or wrong twice stays original. The run is refused (codes in __init__.py) when that happens to more
than a tenth of all, when there is no graphics chip for the upscaler (no-gpu), when two starts in a row fail without one good picture
(upscaler-failed), and when the disk is too full. What was finished stays for the next run.

Lines with --progress: `@phase pictures`, `@progress <finished pictures> <all>` after each start of the upscaler, then
`@result pictures <report>` with exit 0, or `@refused <code> <text>` and `@result failed -` with exit 1.
--from-game changes nothing, as for `stages`.
"""
import collections
import contextlib
import hashlib
import io
import os
import re
import shutil
import subprocess
from typing import NamedTuple

import numpy as np
from PIL import Image

from .. import importer, reuse
from . import FAILED, NO_GPU, NO_SPACE, TOO_MANY_BAD, UPSCALER_FAILED, StagesRefused, convert, kept, run

MODEL, SCALE = "realesrgan-x4plus", 4
VERSION = "v0.2.5.0-20220424"           # the release that tools/doa2u_upscaler_asset.py packs
TILE = 200                              # the same on every chip, so that the results differ as little as possible

# One start of the upscaler ends at so many pictures, or points of the originals, whichever comes first.
BATCH, BATCH_POINTS = 8, 350000
LONGEST_START = 1800                    # seconds; a program that hangs is stopped then

# The limits of the picture check (fault). They were measured on all pictures of the three stages as an RTX 5070 made them, and lie about
# a third above the worst right answer; no other chip was measured. Every black answer is over one of them, and a one-coloured one when
# the original has a contrast over 5.4 levels. A shifted, mirrored or recoloured answer is found for many pictures, not for all: the
# check is there for what a chip or a driver does wrong.
LIKENESS, COLOUR = 0.35, 35
NOT_MADE = "was not made"
BLOCK = 4                               # points of the original that are compared as one, in each direction: fine grain may differ
STEADY = 10                             # levels added to the contrast, so that a faint picture is not measured by its grain

# Bytes for a point of the original: the largest finished picture of the three stages, and one with its copy in the work folder.
FINISHED_BYTES, WORK_BYTES = 37, 40

NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
BELOW_NORMAL = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)
NO_MESSAGE_BOXES = 1 | 2                # SEM_FAILCRITICALERRORS, SEM_NOGPFAULTERRORBOX
LIBRARY_MISSING = 0xC0000135            # Windows found no vulkan-1.dll; the upscaler brings its other library itself
CHIP = re.compile(r"^\[\d+ (.*)\]  queueC=", re.M)
PICTURE_FILE = re.compile(r"([0-9a-f]{64})\.png")


class UpscaleReport(NamedTuple):
    """What upscale_pictures gives. done: {name: Image}, in memory, no file is open. kept_original: the names that stay original. gpu:
    the graphics chips that the upscaler listed, "" when it was not started. keys: of all the pictures, for remove_unused."""
    done: dict
    kept_original: list
    gpu: str
    made: int
    from_store: int
    keys: set


# ---- one picture ----


def key_of(picture, tile=TILE):
    """The name of the finished picture in the store."""
    head = "%d %d\n%s\n%s\n%d\n" % (*picture.size, MODEL, VERSION, tile)
    return hashlib.sha256(head.encode("ascii") + picture.convert("RGB").tobytes()).hexdigest()


def _blocks(picture):
    points = np.asarray(picture, dtype=np.float32)
    h, w = points.shape[:2]
    n = min(BLOCK, h, w)
    return points[:h // n * n, :w // n * n].reshape(h // n, n, w // n, n, 3).mean((1, 3))


def fault(picture, data):
    """What is wrong with a finished picture, or None. data: the bytes of its file.

    Shrunk back it must look like the original. The upscaler makes some pictures lighter or darker as a whole and takes grain away,
    so two things are measured on blocks of points: how far the three mean colours are off, and how far the rest is off against the
    original's contrast. An original of nearly one colour has only the first."""
    try:
        with Image.open(io.BytesIO(data), formats=("PNG",)) as answer:
            size = picture.width * SCALE, picture.height * SCALE
            if answer.size != size:
                return "is %d x %d, not %d x %d" % (*answer.size, *size)
            small = answer.convert("RGB").resize(picture.size, Image.Resampling.BOX)
    except MemoryError:
        raise
    except Exception as e:              # Pillow's readers raise several kinds; all of them mean a broken file here
        return "cannot be read (%s)" % importer._one_line(e)
    before, after = _blocks(picture.convert("RGB")), _blocks(small)
    colour = (after - before).mean((0, 1))
    difference = float(np.sqrt(((after - before - colour) ** 2).mean()))
    contrast = float(np.sqrt(((before - before.mean((0, 1))) ** 2).mean()))
    likeness, colour = difference / (contrast + STEADY), float(np.abs(colour).max())
    if likeness > LIKENESS or colour > COLOUR:
        return "does not look like the original (%.2f of %.2f, colour %.0f of %d)" % (likeness, LIKENESS, colour, COLOUR)
    return None


# ---- the program ----


def program(tool):
    """The start of the command line (a test puts another program there). The upscaler runs in the work folder: its own must stay free,
    since Windows cannot replace a folder that a program runs in."""
    return [os.path.abspath(tool)]


def error_mode(new=None):
    """Windows' setting for message boxes of this process, which the programs it starts take over; sets it when `new` is given."""
    import ctypes
    kernel = ctypes.WinDLL("kernel32")
    return kernel.GetErrorMode() if new is None else kernel.SetErrorMode(new)


@contextlib.contextmanager
def _no_message_boxes():
    """A program that lacks a library ends with a code then. Without this Windows shows a box and waits for a click."""
    if os.name != "nt":
        yield
        return
    before = error_mode()
    error_mode(before | NO_MESSAGE_BOXES)
    try:
        yield
    finally:
        error_mode(before)


def _short_name(path):
    """The path in Windows' old 8.3 form, or as it is when the drive has no such names."""
    import ctypes
    found = ctypes.create_unicode_buffer(1024)
    return found.value if 0 < ctypes.WinDLL("kernel32").GetShortPathNameW(ctypes.c_wchar_p(path), found, 1024) < 1024 else path


def _nameable(folder):
    """The folder by a name that the upscaler can work with. On Windows it dies when it writes a picture and the whole path of its
    working folder has a letter outside the PC's ANSI code page, for example a Japanese user data folder on an English Windows."""
    if os.name != "nt":
        return folder
    for path in (lambda: folder, lambda: _short_name(folder)):
        with contextlib.suppress(UnicodeEncodeError):
            path().encode("mbcs", "strict")
            return path()
    raise StagesRefused(UPSCALER_FAILED, "the upscaler cannot work in a folder with these letters: %s" % folder)


def _start(command, folder):
    """(exit code, what it said) of a program that runs to its end in the folder. The code is None when it cannot be started or hangs.
    It gets no session or job of its own: the game ends the importer with all that it started."""
    try:
        with _no_message_boxes():
            process = subprocess.Popen(command, cwd=folder, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                       creationflags=NO_WINDOW | BELOW_NORMAL)
    except OSError as e:
        return None, "it could not be started: %s" % e
    with process:
        try:
            if os.name != "nt":
                with contextlib.suppress(OSError):
                    os.setpriority(os.PRIO_PROCESS, process.pid, os.getpriority(os.PRIO_PROCESS, 0) + 10)
            said = process.communicate(timeout=LONGEST_START)[0]
        except subprocess.TimeoutExpired:
            process.kill()
            return None, "it was stopped after %d seconds" % LONGEST_START
        except BaseException:
            process.kill()
            raise
    return process.returncode, said.decode("utf-8", "replace")


# ---- all pictures ----


class _Upscaling:
    def __init__(self, pictures, tool, work, tile, batch, progress, log):
        self.tool, self.work, self.tile, self.batch = tool, work, tile, batch
        self.progress, self.log = progress or (lambda done, total: None), log or (lambda line: None)
        self.store, self.room = os.path.join(work, "pictures"), os.path.join(work, "upscale")
        self.names, self.sent = {}, {}          # by key: the names of a picture, and the picture
        for name, picture in pictures.items():
            key = key_of(picture, tile)
            self.names.setdefault(key, []).append(name)
            self.sent[key] = picture.convert("RGB")
        self.order, self.total = list(pictures), len(pictures)
        self.finished = {}                      # by key: the bytes of the file
        self.wrong = collections.Counter()      # by key: wrong or missing answers
        self.original, self.gpu, self.failed_starts = [], "", 0

    def path(self, key):
        return os.path.join(self.store, key + ".png")

    def count(self, keys):
        return sum(len(self.names[key]) for key in keys)

    def run(self):
        self.clear_room()
        os.makedirs(self.store, exist_ok=True)
        waiting = collections.deque(key for key in self.names if not self.from_store(key))
        from_store = self.count(self.finished)
        self.progress(from_store, self.total)
        self.check_space(waiting)
        try:
            while waiting:
                self.one_start(waiting)
                self.progress(self.count(self.finished) + self.count(self.original), self.total)
        finally:
            with contextlib.suppress(StagesRefused):        # the next run clears it
                self.clear_room()
        original = {name for key in self.original for name in self.names[key]}
        done = {name: Image.open(io.BytesIO(self.finished[key])) for key in self.finished for name in self.names[key]}
        return UpscaleReport({name: done[name] for name in self.order if name in done}, [name for name in self.order if name in original],
                             self.gpu, self.count(self.finished) - from_store, from_store, set(self.names))

    def clear_room(self):
        with run._using(self.room):
            reuse.remove_path(self.room)

    def from_store(self, key):
        """Takes a finished picture from the store; one that is not right goes."""
        path = self.path(key)
        if not os.path.lexists(path):
            return False
        try:
            data = kept.read_file(path)
            what = fault(self.sent[key], data)
        except OSError as e:
            what = "cannot be read (%s)" % e
        if what is None:
            self.finished[key] = data
            return True
        self.log("%s from an earlier run %s" % (self.names[key][0], what))
        with run._using(path):
            reuse.remove_path(path)
        return False

    def check_space(self, keys):
        """Refuses when the disk has no room for the finished pictures of these and for one batch."""
        points = [self.sent[key].width * self.sent[key].height for key in keys]
        if not points:
            return
        needed = sum(points) * FINISHED_BYTES + min(sum(points), max(BATCH_POINTS, *points)) * WORK_BYTES
        free = shutil.disk_usage(self.work).free
        if free < needed:
            raise StagesRefused(NO_SPACE, "the upscaled pictures need %d MB, %d MB are free" % (-(-needed // 10 ** 6), free // 10 ** 6))

    def next_batch(self, waiting):
        found, points = [], 0
        while waiting and len(found) < self.batch:
            picture = self.sent[waiting[0]]
            points += picture.width * picture.height
            if found and points > BATCH_POINTS:
                break
            found.append(waiting.popleft())
        return found

    def one_start(self, waiting):
        """One start of the upscaler with the next pictures. Those that need another try come back to the front, so that a chip that makes
        only wrong pictures is found after a few starts."""
        batch = self.next_batch(waiting)
        self.clear_room()
        os.makedirs(os.path.join(self.room, "in"))
        os.mkdir(os.path.join(self.room, "out"))
        for n, key in enumerate(batch):
            self.sent[key].save(os.path.join(self.room, "in", "%03d.png" % n))
        code, said = _start([*program(self.tool), "-i", "in", "-o", "out", "-n", MODEL, "-s", str(SCALE), "-t", str(self.tile)],
                            _nameable(self.room))
        self.name_chips(said)
        faults = {key: self.take(key, os.path.join(self.room, "out", "%03d.png" % n)) for n, key in enumerate(batch)}
        left = [key for key in batch if faults[key]]
        tried = left if code == 0 else [key for key in left if faults[key] != NOT_MADE]     # it did not come to the others
        if code != 0:
            self.look_at_failure(code, said, any_good=len(left) < len(batch))
        if code != 0 and len(left) == len(batch):
            waiting.extendleft(reversed(left))              # the program failed, not the pictures
            return
        self.failed_starts = 0
        for key in tried:
            self.wrong[key] += 1
            self.log("%s %s%s" % (self.names[key][0], faults[key], "; it stays original" if self.wrong[key] == 2 else ""))
        again = [key for key in left if self.wrong[key] < 2]
        self.original += [key for key in left if self.wrong[key] == 2]
        waiting.extendleft(reversed(again))
        if left:
            self.check_space(waiting)           # a full disk gives wrong pictures too
        if self.count(self.original) * 10 > self.total:
            raise StagesRefused(TOO_MANY_BAD, "%d of %d pictures came out wrong" % (self.count(self.original), self.total))

    def take(self, key, path):
        """Puts an answer into the store, or says what is wrong with it."""
        try:
            data = kept.read_file(path)
        except OSError:
            return NOT_MADE
        what = fault(self.sent[key], data)
        if what is None:
            with run._using(path):
                importer._rename(path, self.path(key))
            self.finished[key] = data
        return what

    def name_chips(self, said):
        chips = ", ".join(dict.fromkeys(CHIP.findall(said)))
        if chips and chips != self.gpu:
            self.gpu = chips
            self.log("graphics chips: %s. The upscaler does not say which one it uses" % chips)

    def look_at_failure(self, code, said, any_good):
        last = [line for line in said.splitlines() if line.strip()][-3:]
        how = "the upscaler did not run to its end"
        if code is not None:
            how = "the upscaler ended with the code %d (0x%08x)" % (code, code & 0xFFFFFFFF)
        self.log("%s: %s" % (how, " / ".join(last) or "it said nothing"))
        if any_good:
            return
        if "invalid gpu device" in said or code == LIBRARY_MISSING or "libvulkan" in said:
            raise StagesRefused(NO_GPU, "the upscaler found no graphics chip with Vulkan")
        self.failed_starts += 1
        if self.failed_starts == 2:
            raise StagesRefused(UPSCALER_FAILED, how)


def upscale_pictures(pictures, tool, work, *, tile=TILE, batch=BATCH, progress=None, log=None):
    """Has the upscaler make the pictures that the store in the folder `work` (stages_work) does not have yet. pictures: {name: Image}. The
    caller holds the lock. progress(finished, all) after each start; log(line). StagesRefused as the head of this file says."""
    return _Upscaling(pictures, tool, work, tile, batch, progress, log).run()


def remove_unused(work, keys, log):
    """Removes the finished pictures of other keys from the store. For the end of a run that knew all pictures."""
    store = os.path.join(work, "pictures")
    for name in os.listdir(store):
        found, path = PICTURE_FILE.fullmatch(name), os.path.join(store, name)
        if found and found[1] not in keys and os.path.isfile(path):
            try:
                os.remove(path)
            except OSError as e:        # the next run removes it
                log("%s could not be removed (%s)" % (name, e))


# ---- the command ----


class _Run(run._Run):
    REPORT = "doa2u-upscale-"

    def __init__(self, user_data, game, tool, from_game, progress, clock):
        super().__init__(user_data, game, None, True, from_game, None, progress, clock)
        self.tool = tool
        self.report["inputs"] = {"user_data": self.ud, "game": game, "tool": tool, "from_game": from_game}

    def clear_restored(self):
        """Only `stages` makes such a folder, and clears it."""

    def steps(self):
        self.at("phase", "pictures")
        self.report["step"] = "reading the pictures"
        files = self.open_sources()
        sent, failed = {}, []
        for stage, name in run.NAMES.items():
            try:
                sent[stage] = convert.pictures_to_upscale(stage, files, log=self.note)
            except Exception as e:
                refusal = run._as_refusal(e)
                if refusal.code not in run.ONE_STAGE or refusal.text == run.NO_MEMORY:
                    raise
                failed.append(refusal)
                self.report["failed"].append({"stage": name, "code": refusal.code, "reason": refusal.text, **run._cause(e)})
                self.say("the pictures of %s could not be read: %s" % (name, refusal.text))
        if not sent:
            raise failed[0]
        self.report["step"] = "upscaling"
        names = {(stage, name): "%s/%s" % (run.NAMES[stage], name) for stage, one in sent.items() for name in one}
        found = upscale_pictures({both: sent[stage][name] for (stage, name), both in names.items()}, self.tool, self.work,
                                 progress=lambda done, total: self.at("progress", done, total), log=self.say)
        self.report.update(graphics_chips=found.gpu, pictures={"all": len(found.done) + len(found.kept_original), "made": found.made,
                                                               "from_store": found.from_store, "kept_original": found.kept_original})
        self.say("%d pictures made, %d there already, %d stay original" % (found.made, found.from_store, len(found.kept_original)))
        if not failed:
            remove_unused(self.work, found.keys, self.note)
        self.use_pictures(files, {stage: {name: found.done[names[stage, name]] for name in one if names[stage, name] in found.done}
                                  for stage, one in sent.items()})

    def use_pictures(self, files, finished):
        """What becomes of the finished pictures: so far they only stay in the store. It sets the report's result, which is also the word
        of the `@result` line. files: the convert.StageSources; finished: {stage: {name: Image}}, each as convert.build_stage takes them. A
        stage whose pictures could not be read is not in it, nor is a picture that stays original."""
        self.report.update(result="pictures")


def run_upscale(user_data, *, game_dir, tool, from_game=False, progress=None, clock=None):
    """Runs the command and gives its report (also written to <ud>/stages_work/). StagesRefused for every refusal. progress and clock as in
    run.run_stages."""
    return _Run(user_data, game_dir, tool, from_game, progress, clock).run()
