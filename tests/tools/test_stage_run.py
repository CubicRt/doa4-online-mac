"""Tests for the command `stages` (tools/doa2u_importer/stages/run.py and its part of cli.py).

  <the importer's python> -B tests/tools/test_stage_run.py -v        needs numpy and Pillow

Most tests use the small made-up game files of test_stage_convert.py. Class WithTheGames needs the games and says "skipped" with the
variable's name when a folder is not given: DOA2U_TEST_FOLDER, DOA4_TEST_FOLDER and DOA2U_STAGES_REFERENCE, as described there.
User data folders are made here, in the temporary folder; no other one is touched.
"""
import contextlib
import datetime
import errno
import hashlib
import importlib.util
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))


def _load(name):
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


made_up = _load("test_stage_convert")
TOOLS, needs_numpy = made_up.TOOLS, made_up.needs_numpy
if made_up.HAS_NUMPY:
    import numpy as np
    from doa2u_importer import ImportRefused, cli, importer, sources
    from doa2u_importer.stages import convert, motion, pack, run, sounds

STAGES = {"frozen_peaks": "01_frozen_peaks", "new_zack_island": "02_new_zack_island_bc", "aquarium": "03_aquarium_sea"}
WHEN = datetime.datetime(2026, 12, 26, 20, 30, 1)
REPORT = "stages_work/doa2u-stages-20261226-203001.json"
VERSION = 7                 # of the made-up list; the older sets here have 3
LOCK_HOLDER = """import sys
sys.path.insert(0, sys.argv[1])
from doa2u_importer import importer
with importer._Lock(sys.argv[2]):
    print("held", flush=True)
    sys.stdin.read()
"""


def sha1(data):
    return hashlib.sha1(data).hexdigest()


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def read(*path):
    with open(os.path.join(*path), "rb") as f:
        return f.read()


def write(data, *path):
    os.makedirs(os.path.dirname(os.path.join(*path)), exist_ok=True)
    with open(os.path.join(*path), "wb") as f:
        f.write(data)


def tree(root):
    """{path: SHA-1, or "folder"} of everything in a folder. The lock file cannot be read while it is held."""
    found = {}
    for folder, folders, files in os.walk(root):
        for name in folders:
            found[os.path.relpath(os.path.join(folder, name), root).replace(os.sep, "/")] = "folder"
        for name in files:
            path = os.path.relpath(os.path.join(folder, name), root).replace(os.sep, "/")
            found[path] = "lock" if name == "doa2u.lock" else sha1(read(folder, name))
    return found


def all_tables():
    """What read_tables gives, made up: test_stage_convert's tables and those of motion.bin."""
    found = made_up.made_up_tables()
    for i, name in enumerate(sorted({name for names in motion.STAGE_TABLES.values() for name in names})):
        found.setdefault(name, np.arange(3 + i, dtype="<f4").reshape(-1, 1))
    return found


BUILT, RIGHT = {}, {}


def built(name, files=None, log=None):
    """convert.build_stage of the unchanged made-up files, made once: it takes seconds and has its own tests."""
    if name not in BUILT:
        with made_up.Files() as own:
            BUILT[name] = REAL_BUILD(name, own.sources())
    if log:
        log("built %s" % name)
    return BUILT[name]


def unpacked(stage, files):
    """{file: bytes} of a stage as the converter's parts give it, without the command; made once from the unchanged made-up files."""
    tp, dat = built(STAGES[stage])
    if stage not in RIGHT:
        RIGHT[stage] = {"stage.tp": tp, "stage_dat.bin": dat, "motion.bin": motion.write_motion(stage, all_tables()),
                        **sounds.build_sounds(STAGES[stage], files)}
    return RIGHT[stage]


@needs_numpy
class Command(unittest.TestCase):
    """The command with made-up games in one folder that has a space and letters outside ASCII."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = os.path.join(folder.name, "Spiel \u00e9 \u30b2\u30fc\u30e0")
        self.ud = os.path.join(self.root, "user data")
        self.doa2u, self.game = os.path.join(self.root, "DOA2U"), os.path.join(self.root, "DOA4")
        os.makedirs(self.ud)
        self.put_games()
        # The real program is pinned by its SHA-256; test_other_version runs without this stand-in, which gives what
        # check_doa2u gives for the pinned one: its path.
        self.patch(sources, "check_doa2u", lambda folder, work_dir: os.path.join(self.doa2u, "DOA2.xbe"))
        self.patch(convert, "read_tables", lambda **_: all_tables())
        self.patch(convert, "build_stage", built)
        source = convert.StageSources(*(os.path.join(self.doa2u, name) for name in ("datahdd.afs", "datadvd.afs")),
                                      os.path.join(self.game, "stg.afs"), os.path.join(self.doa2u, "DOA2.xbe"))
        self.right = {stage: unpacked(stage, source) for stage in STAGES}
        self.expected = {"stages_version": VERSION, "doa4": {"stage_AQU.tp": self.size_and_hash(source.doa4("stage_AQU.tp"))},
                         "stages": {stage: {file: self.size_and_hash(data) for file, data in files.items()}
                                    for stage, files in self.right.items()}}
        self.patch(run, "load_data", lambda name: self.expected)

    @staticmethod
    def size_and_hash(data):
        return [len(data), sha256(data)]

    def patch(self, where, name, what):
        patched = mock.patch.object(where, name, what)
        patched.start()
        self.addCleanup(patched.stop)

    def put_games(self, **changed):
        with made_up.Files(**changed) as files:
            for name in ("datahdd.afs", "datadvd.afs", "DOA2.xbe"):
                write(read(files.path(name)), self.doa2u, name)
            write(read(files.path("stg.afs")), self.game, "stg.afs")
        write(made_up.archive({}), self.doa2u, "datahdd2.afs")      # the stages do not use it, the folder check wants it

    def arguments(self, *more):
        return ["stages", "--user-data", self.ud, "--game", self.game, "--doa2u", self.doa2u, "--progress", *more]

    def command(self, *arguments):
        """(exit code, lines) of the command line"""
        out = io.TextIOWrapper(io.BytesIO(), encoding="ascii")      # as on a PC with another code page: the lines are UTF-8 anyway
        self.errors = io.StringIO()
        with mock.patch.object(sys, "stdout", out), contextlib.redirect_stderr(self.errors), \
                mock.patch.object(run.datetime, "datetime", mock.Mock(now=lambda: WHEN)):
            code = cli.main(list(arguments or self.arguments()))
        return code, out.buffer.getvalue().decode("utf-8").splitlines()

    def report(self):
        return json.loads(read(self.ud, REPORT))

    def refused(self, code, text, *arguments, report=True):
        """The command refuses with exactly these lines at its end; nothing but the report is new or changed."""
        before = tree(self.ud)
        exit_code, lines = self.command(*arguments)
        self.assertEqual(lines[-2:], ["@refused %s %s" % (code, text), "@result failed -"])
        self.assertEqual(exit_code, 1)
        self.assertEqual(self.errors.getvalue(), "stages refused: %s: %s\n" % (code, text))
        after = tree(self.ud)
        for own in ("stages_work", "stages_work/doa2u.lock", REPORT):
            if own not in before:
                self.assertEqual(own in after, report, own)
                after.pop(own, None)
        self.assertEqual(after, before)
        if report:
            got = self.report()
            self.assertEqual((got["result"], got["refusal"]["code"], got["refusal"]["text"]), ("refused", code, text))
            self.assertTrue(got["refusal"]["cause"] and got["refusal"]["traceback"])

    def installed(self, stages=tuple(STAGES), upscaled=(), version=3):
        """Puts an older set in place, with bytes of its own; {file: bytes}."""
        files, lines = {}, ["version 1", "stages_version %d" % version]
        for stage in stages:
            lines.append("stage %s %d %s" % (stage, version, sha256(stage.encode())))
            names = ["stage.tp.pak", "stage_dat.bin.pak", "motion.bin", "sfx_old_one.wav"]
            for name in names + ["stage_hd.tp.pak"] * (stage in upscaled):
                files["%s.%s" % (stage, name)] = ("older %s %s" % (stage, name)).encode()
        lines += ["file %s %d %s" % (name, len(data), sha1(data)) for name, data in files.items()]
        for name, data in files.items():
            write(data, self.ud, "stages/doa2u", name)
        write(("\n".join(lines) + "\n").encode(), self.ud, "stages/doa2u/manifest.txt")
        return files

    def new_set(self):
        """({stage: (version, fingerprint)}, {file: bytes}) of the finished set, after a look at everything the game will check."""
        folder = os.path.join(self.ud, "stages_work", "doa2u.new")
        manifest = read(folder, "manifest.txt")
        self.assertEqual(read(self.ud, "stages_work/doa2u.ready"), sha1(manifest).encode() + b"\n")
        lines = manifest.decode("ascii").split("\n")
        self.assertEqual((lines[0], lines[-1]), ("version 1", ""))
        rows = [line.split(" ") for line in lines[1:-1]]
        stages = {row[1]: (int(row[2]), row[3]) for row in rows if row[0] == "stage"}
        self.assertEqual(rows[0], ["stages_version", str(min(version for version, _ in stages.values()))])
        self.assertEqual([row[0] for row in rows], ["stages_version"] + ["stage"] * len(stages) + ["file"] * (len(rows) - 1 - len(stages)))
        files = {name: read(folder, name) for name in os.listdir(folder) if name != "manifest.txt"}
        self.assertEqual({row[1]: (int(row[2]), row[3]) for row in rows if row[0] == "file"},
                         {name: (len(data), sha1(data)) for name, data in files.items()})
        return stages, files

    def is_new(self, stage, stages, files):
        """The stage of the set is the one of the converter, by the names the design gives it."""
        right = self.right[stage]
        got = {name.split(".", 1)[1]: data for name, data in files.items() if name.startswith(stage + ".")}
        self.assertEqual(sorted(got), sorted(file + ".pak" * file.startswith("stage") for file in right))
        for file, data in right.items():
            self.assertTrue((pack.unpack(got[file + ".pak"]) if file.startswith("stage") else got[file]) == data, file)
        self.assertEqual(stages[stage], (VERSION, sha256(right["stage_dat.bin"] + right["motion.bin"])))

    def fails_for(self, stage, error):
        def build(name, files, log=None):
            if name == STAGES[stage]:
                raise error
            return built(name, files, log)
        return mock.patch.object(convert, "build_stage", build)


class Finished(Command):
    def test_three_stages(self):
        games = tree(self.doa2u), tree(self.game)
        code, lines = self.command()
        self.assertEqual((code, self.errors.getvalue()), (0, ""))
        stages, files = self.new_set()
        self.assertEqual(sorted(stages), sorted(STAGES))
        for stage in STAGES:
            self.is_new(stage, stages, files)
        self.assertEqual(lines[-1], "@result ok " + os.path.join(self.ud, *REPORT.split("/")))
        self.assertEqual({name for name in tree(self.ud) if name.count("/") < 2},
                         {"stages_work", "stages_work/doa2u.lock", "stages_work/doa2u.new", "stages_work/doa2u.ready", REPORT})
        self.assertEqual((tree(self.doa2u), tree(self.game)), games)            # only read
        self.assertEqual((self.report()["result"], self.report()["failed"]), ("ok", []))

    def test_progress_rises_to_its_total(self):
        lines = self.command()[1]
        self.assertEqual(lines[0], "@phase stages")
        rows = [tuple(map(int, line.split(" ")[1:])) for line in lines if line.startswith("@progress ")]
        self.assertEqual(len({total for _, total in rows}), 1)
        counts = [n for n, _ in rows]
        self.assertTrue(all(a < b for a, b in zip(counts, counts[1:])), counts)
        self.assertEqual((counts[0], counts[-1]), (0, rows[0][1]))
        self.assertGreater(len(counts), 3 * 3)
        self.assertLess(lines.index("@progress %d %d" % rows[-1]), len(lines) - 1)

    def test_progress_also_when_a_stage_fails(self):
        with self.fails_for("frozen_peaks", convert.StageError("game-files", "stage_GL1.xpr")):
            counts = [int(line.split(" ")[1]) for line in self.command()[1] if line.startswith("@progress ")]
        self.assertEqual(counts, sorted(set(counts)))
        self.assertEqual(counts[-1], 310)

    def test_without_the_switch_there_are_no_marked_lines(self):
        arguments = self.arguments()
        arguments.remove("--progress")
        code, lines = self.command(*arguments)
        self.assertEqual(code, 0)
        self.assertTrue(lines)
        self.assertEqual([line for line in lines if line.startswith("@")], [])

    def test_started_by_the_game_it_does_the_same(self):
        self.assertEqual(self.command()[0], 0)
        by_hand = self.new_set()
        shutil.rmtree(os.path.join(self.ud, "stages_work"))
        self.assertEqual(self.command(*self.arguments("--from-game"))[0], 0)
        self.assertEqual(self.new_set(), by_hand)

    def test_folders_in_other_letters_and_the_dvds_own_folder(self):
        """Linux players have the names as the disc or a copy tool wrote them."""
        os.rename(self.doa2u, self.doa2u + "x")
        os.makedirs(self.doa2u)
        os.rename(self.doa2u + "x", os.path.join(self.doa2u, "DOA2"))
        os.rename(os.path.join(self.doa2u, "DOA2", "DOA2.xbe"), os.path.join(self.doa2u, "DOA2.xbe"))
        for folder, name in ((os.path.join(self.doa2u, "DOA2"), "datahdd.afs"), (self.game, "stg.afs")):
            os.rename(os.path.join(folder, name), os.path.join(folder, name.upper()))
        self.assertEqual(self.command()[0], 0)

    def test_an_unfinished_set_is_removed(self):
        old = os.path.join(self.ud, "stages_work", "doa2u.new")
        for marker in (None, b"0" * 40 + b"\n"):
            with self.subTest(marker):
                shutil.rmtree(os.path.join(self.ud, "stages_work"), ignore_errors=True)
                write(b"half", old, "aquarium.stage.tp.pak")
                write(b"version 1\n", old, "manifest.txt")
                write(b"half", self.ud, "stages_work/doa2u.ready.tmp123")
                write(b"mine", self.ud, "stages_work/doa2u.notes")
                if marker:
                    write(marker, self.ud, "stages_work/doa2u.ready")
                self.assertEqual(self.command()[0], 0)
                self.new_set()
                self.assertEqual({name for name in tree(self.ud) if name.count("/") < 2}, {
                    "stages_work", "stages_work/doa2u.lock", "stages_work/doa2u.new", "stages_work/doa2u.ready", REPORT,
                    "stages_work/doa2u.notes"})

    def test_an_unfinished_set_goes_even_if_the_new_run_is_refused(self):
        write(b"half", self.ud, "stages_work/doa2u.new/aquarium.stage.tp.pak")
        os.remove(os.path.join(self.game, "stg.afs"))
        self.assertEqual(self.command()[0], 1)
        self.assertFalse(os.path.exists(os.path.join(self.ud, "stages_work", "doa2u.new")))

    def test_a_marker_alone_goes(self):
        write(b"0" * 40 + b"\n", self.ud, "stages_work/doa2u.ready")
        os.remove(os.path.join(self.game, "stg.afs"))
        self.assertEqual(self.command()[0], 1)
        self.assertFalse(os.path.exists(os.path.join(self.ud, "stages_work", "doa2u.ready")))

    def test_a_finished_set_that_waits_is_kept_until_the_new_one_is_made(self):
        self.assertEqual(self.command()[0], 0)
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        waiting = self.new_set()
        os.rename(os.path.join(self.game, "stg.afs"), os.path.join(self.game, "away"))
        self.refused("missing-file", "stg.afs")
        os.rename(os.path.join(self.game, "away"), os.path.join(self.game, "stg.afs"))
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        self.assertEqual(self.command()[0], 0)
        self.assertEqual(self.new_set(), waiting)
        aside = os.path.join(self.ud, "stages_old", "doa2u.new-20261226-203001")
        self.assertEqual({name: data for name, data in waiting[1].items() if read(aside, name) == data}, waiting[1])

    def test_a_file_where_the_set_belongs(self):
        write(b"something", self.ud, "stages_work/doa2u.new")
        path = os.path.join(self.ud, "stages_work", "doa2u.new")
        self.refused("failed", "%s is not a folder; move it away and run again" % path)


class OneStageWrong(Command):
    def test_the_older_one_stays(self):
        older = self.installed(upscaled=("aquarium",))
        self.expected["stages"]["aquarium"]["stage.tp"][1] = "0" * 64
        before = tree(os.path.join(self.ud, "stages"))
        code, lines = self.command()
        self.assertEqual(code, 0)
        self.assertEqual(lines[-1], "@result partial " + os.path.join(self.ud, *REPORT.split("/")))
        stages, files = self.new_set()
        for stage in ("frozen_peaks", "new_zack_island"):
            self.is_new(stage, stages, files)
        self.assertEqual(stages["aquarium"], (3, sha256(b"aquarium")))
        self.assertEqual({name: data for name, data in files.items() if name.startswith("aquarium.")},
                         {name: data for name, data in older.items() if name.startswith("aquarium.")})
        self.assertEqual(len([name for name in files if name.startswith("aquarium.")]), 5)
        self.assertEqual(tree(os.path.join(self.ud, "stages")), before)
        failed, = self.report()["failed"]
        self.assertEqual((failed["stage"], failed["code"], failed["kept_version"]), ("aquarium", "failed", 3))
        self.assertEqual(failed["reason"], "aquarium came out different: stage.tp")

    def test_every_file_counts(self):
        for change in ("another hash", "another size", "one more", "one less"):
            with self.subTest(change):
                expected = json.loads(json.dumps(self.expected))
                files = expected["stages"]["frozen_peaks"]
                if change == "another hash":
                    files["sfx_gl_snow_step1.wav"][1] = "0" * 64
                elif change == "another size":
                    files["sfx_gl_snow_step1.wav"][0] += 1
                elif change == "one more":
                    del files["sfx_gl_snow_step1.wav"]
                else:
                    files["sfx_gl_snow_step9.wav"] = files["sfx_gl_snow_step1.wav"]
                with mock.patch.object(run, "load_data", lambda name: expected):
                    self.assertIn("@result partial", self.command()[1][-1])
                self.assertEqual(sorted(self.new_set()[0]), ["aquarium", "new_zack_island"])
                shutil.rmtree(os.path.join(self.ud, "stages_work"))

    def left_out(self, stage="aquarium"):
        with self.fails_for(stage, convert.StageError("game-files", "stage_SEA.xpr")):
            code, lines = self.command()
        self.assertEqual(code, 0)
        self.assertIn("@result partial ", lines[-1])
        stages, files = self.new_set()
        self.assertEqual(sorted(stages), sorted(set(STAGES) - {stage}))
        self.assertEqual({name.split(".")[0] for name in files}, set(STAGES) - {stage})
        self.assertEqual({version for version, _ in stages.values()}, {VERSION})
        failed, = self.report()["failed"]
        self.assertEqual((failed["stage"], failed["code"], failed["reason"], failed["kept_version"]),
                         (stage, "game-files", "stage_SEA.xpr", None))

    def test_no_older_set(self):
        self.left_out()

    def test_an_older_set_without_that_stage(self):
        self.installed(("frozen_peaks", "new_zack_island"))
        self.left_out()

    def test_a_damaged_older_one_is_not_taken(self):
        older = self.installed()
        manifest = read(self.ud, "stages/doa2u/manifest.txt")
        motion_line = [line for line in manifest.split(b"\n") if line.startswith(b"file aquarium.motion.bin")][0]
        for what, name, data in (
                ("one letter", "aquarium.sfx_old_one.wav", b"Older aquarium sfx_old_one.wav"), ("a file is gone", "aquarium.motion.bin", None),
                ("the list is gone", "manifest.txt", None), ("no list", "manifest.txt", b"version 2\n"),
                ("no text", "manifest.txt", b"\xff\xfe"), ("another folder", "manifest.txt", manifest.replace(b"aquarium.motion", b"aquarium./../motion")),
                ("not in the list", "manifest.txt", manifest.replace(motion_line + b"\n", b""))):
            with self.subTest(what):
                path = os.path.join(self.ud, "stages", "doa2u", name)
                if data is None:
                    os.remove(path)
                else:
                    self.assertNotEqual(data, read(path))
                    write(data, path)
                self.left_out()
                write(older.get(name, manifest), path)
                shutil.rmtree(os.path.join(self.ud, "stages_work"))

    def test_a_damaged_upscaled_file_is_left_out_alone(self):
        self.installed(upscaled=("aquarium",))
        for data in (b"other", None):
            with self.subTest(data):
                path = os.path.join(self.ud, "stages", "doa2u", "aquarium.stage_hd.tp.pak")
                write(data, path) if data else os.remove(path)
                with self.fails_for("aquarium", ValueError("wrong")):
                    self.assertEqual(self.command()[0], 0)
                stages, files = self.new_set()
                self.assertEqual(stages["aquarium"][0], 3)
                self.assertEqual(len([name for name in files if name.startswith("aquarium.")]), 4)
                shutil.rmtree(os.path.join(self.ud, "stages_work"))

    def test_an_older_file_in_use_is_not_lost(self):
        self.installed()
        real = run._read_file

        def in_use(path):
            if path.endswith("aquarium.motion.bin"):
                raise PermissionError(errno.EACCES, "in use", path)
            return real(path)
        with self.fails_for("aquarium", ValueError("wrong")), mock.patch.object(run, "_read_file", in_use):
            self.refused("locked", "aquarium.motion.bin")

    def test_a_fault_of_ours_costs_one_stage_and_is_in_the_report(self):
        with self.fails_for("new_zack_island", AttributeError("no such thing")):
            self.assertEqual(self.command()[0], 0)
        failed, = self.report()["failed"]
        self.assertEqual((failed["code"], failed["cause"]), ("failed", ["AttributeError: no such thing"]))
        self.assertIn("in build", failed["traceback"])
        self.assertIn("built 03_aquarium_sea", self.report()["log"])        # what the converter says is there too


class Refused(Command):
    def held_by_another_process(self, path):
        holder = subprocess.Popen([sys.executable, "-B", "-c", LOCK_HOLDER, TOOLS, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        self.addCleanup(holder.stdout.close)
        self.addCleanup(holder.wait, 30)
        self.addCleanup(holder.stdin.close)
        self.assertEqual(holder.stdout.readline().strip(), b"held")

    def test_locked_by_another_process(self):
        self.installed()
        write(b"half", self.ud, "stages_work/doa2u.new/aquarium.stage.tp.pak")      # the other process is at work on it
        write(b"half", self.ud, "stages_work/doa2u.ready.tmp5")
        self.held_by_another_process(os.path.join(self.ud, "stages_work", "doa2u.lock"))
        self.refused("locked", "another DOA2U import is running for this user data", report=False)

    def test_the_costume_import_does_not_lock_the_stages(self):
        self.held_by_another_process(os.path.join(self.ud, "costumes_work", "doa2u.lock"))
        self.assertEqual(self.command()[0], 0)

    def test_a_missing_entry_is_named(self):
        self.patch(convert, "build_stage", REAL_BUILD)
        self.installed()
        for name in ("stage_BC.xpr", "env_SEA.wva"):        # one is met in the second stage, one in the third
            with self.subTest(name):
                self.put_games(**{name.replace(".", "__"): None})
                self.refused("missing-file", name)
                os.remove(os.path.join(self.ud, *REPORT.split("/")))

    def test_missing_files_are_named(self):
        for folder, name in ((self.doa2u, "datadvd.afs"), (self.doa2u, "datahdd.afs"), (self.doa2u, "DOA2.xbe"), (self.game, "stg.afs")):
            with self.subTest(name):
                os.rename(os.path.join(folder, name), os.path.join(folder, "away"))
                self.refused("missing-file", name)
                os.rename(os.path.join(folder, "away"), os.path.join(folder, name))
                os.remove(os.path.join(self.ud, *REPORT.split("/")))

    def test_nothing_was_kept(self):
        arguments = ["stages", "--user-data", self.ud, "--game", self.game, "--from-kept", "--progress"]
        self.refused("missing-file", "no DOA2U files were kept", *arguments)

    def test_other_version(self):
        mock.patch.stopall()
        self.addCleanup(mock.patch.stopall)
        self.patch(run.sources, "check_doa2u", REAL_CHECK)
        self.refused("other-version", "DOA2.xbe")

    def test_another_doa4(self):
        """stage_AQU.tp has a part of the stage file in it. Another one gives other stages, which is all the converter can see."""
        def build(name, files, log=None):
            return built(name)[0] + b"other", built(name)[1]
        self.patch(convert, "build_stage", build)
        self.refused("failed", ", ".join("%s came out different: stage.tp" % name for name in STAGES))
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        aqu = made_up.game_files()["stg.afs"]["stage_AQU.tp"]
        self.put_games(stage_AQU__tp=aqu[:-1] + b"\0")
        self.refused("other-version", "stage_AQU.tp")

    def test_another_doa4_that_gives_the_same_stages(self):
        aqu = made_up.game_files()["stg.afs"]["stage_AQU.tp"]
        self.put_games(stage_AQU__tp=aqu + b"\0")
        self.assertIn("@result ok", self.command()[1][-1])

    def test_no_stage_at_all_leaves_the_installed_ones(self):
        self.installed()
        self.patch(convert, "build_stage", mock.Mock(side_effect=convert.StageError("game-files", "datahdd.afs")))
        self.refused("game-files", "datahdd.afs")
        self.assertEqual([failed["stage"] for failed in self.report()["failed"]], list(STAGES))

    def test_different_faults(self):
        self.patch(convert, "build_stage", mock.Mock(side_effect=[convert.StageError("game-files", "stage_GL1.xpr"), KeyError(5), KeyError(5)]))
        self.refused("failed", "stage_GL1.xpr, KeyError: 5")

    def test_a_stage_larger_than_the_game_takes(self):
        self.patch(convert, "build_stage", REAL_BUILD)
        self.patch(convert, "LARGEST_STAGE", len(built(STAGES["aquarium"])[0]) - 1)
        sizes = {stage: len(self.right[stage]["stage.tp"]) for stage in STAGES}
        self.assertEqual([stage for stage in STAGES if sizes[stage] < convert.LARGEST_STAGE], [])
        self.refused("failed", ", ".join("stage.tp of %s has %d bytes, the game takes %d at most"
                                         % (STAGES[stage], sizes[stage], convert.LARGEST_STAGE) for stage in STAGES))

    def test_a_file_of_the_games_in_use(self):
        self.patch(convert, "build_stage", mock.Mock(side_effect=convert.StageError("locked", "stg.afs")))
        self.refused("locked", "stg.afs")
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        path = os.path.join(self.doa2u, "datahdd2.afs")

        def in_use(folder, work_dir):
            try:
                raise PermissionError(errno.EACCES, "in use", path)
            except OSError as e:
                raise ImportRefused(path, "could not be read (%s)" % e, code="read-error")
        self.patch(sources, "check_doa2u", in_use)
        self.refused("locked", "datahdd2.afs")

    def test_no_user_data_folder(self):
        gone = os.path.join(self.root, "gone")
        arguments = self.arguments()
        arguments[2] = gone
        self.refused("failed", "there is no user data folder %s" % gone, *arguments, report=False)
        self.assertFalse(os.path.exists(gone))

    def test_wrong_arguments(self):
        both = self.arguments("--from-kept")
        neither = ["stages", "--user-data", self.ud, "--game", self.game]
        for arguments in (both, neither, self.arguments()[:1]):
            self.assertEqual(self.command(*arguments), (2, []))
        self.assertEqual(tree(self.ud), {})


class WritingFails(Command):
    """Everything that is written goes through run._write_file or, for the marker, importer._write_new."""

    def writes(self):
        """The files of one good run in the order they are written."""
        order = []
        real_file, real_new = run._write_file, importer._write_new
        with mock.patch.object(run, "_write_file", lambda path, data: (order.append(os.path.basename(path)), real_file(path, data))), \
                mock.patch.object(importer, "_write_new", lambda path, data: (order.append(os.path.basename(path)), real_new(path, data))):
            self.assertEqual(self.command()[0], 0)
        shutil.rmtree(os.path.join(self.ud, "stages_work"))
        return order

    def test_the_marker_is_the_last_file_of_the_set(self):
        order = self.writes()
        self.assertEqual(order[-3:], ["manifest.txt", "doa2u.ready", os.path.basename(REPORT)])
        self.assertEqual(len(order), 3 * 3 + 10 + 8 + 3 + 3)

    def test_a_failure_at_any_step_leaves_no_marker(self):
        count = len(self.writes()) - 2          # without the marker itself and the report
        real = run._write_file
        for at in range(count):
            done = []

            def fails(path, data):
                done.append(path)
                if len(done) > at:
                    with open(path, "wb") as f:
                        f.write(data[:5])
                    raise OSError(errno.EIO, "broken disk")
                real(path, data)
            with mock.patch.object(run, "_write_file", fails):
                code, lines = self.command()
            self.assertEqual((code, len(done)), (1, at + 1))
            self.assertEqual(lines[-2:], ["@refused failed OSError: [Errno %d] broken disk" % errno.EIO, "@result failed -"])
            self.assertFalse(os.path.exists(os.path.join(self.ud, "stages_work", "doa2u.ready")))
            self.assertEqual(self.report()["step"], "writing the set")
            os.remove(os.path.join(self.ud, *REPORT.split("/")))
        self.assertEqual(self.command()[0], 0)          # the next run clears it all up
        self.new_set()

    def test_a_failure_before_the_set_leaves_no_marker(self):
        for where, name in ((convert, "build_stage"), (sounds, "build_sounds"), (motion, "write_motion"), (pack, "pack"), (run, "write_manifest")):
            with self.subTest(name), mock.patch.object(where, name, mock.Mock(side_effect=OSError(errno.EIO, "broken"))):
                self.assertEqual(self.command()[0], 1)
                self.assertFalse(os.path.exists(os.path.join(self.ud, "stages_work", "doa2u.ready")))
                os.remove(os.path.join(self.ud, *REPORT.split("/")))

    def test_a_full_disk(self):
        self.installed()
        before = tree(os.path.join(self.ud, "stages"))
        real = run._write_file

        def full(path, data):
            if path.endswith("new_zack_island.motion.bin"):
                with open(path, "wb") as f:
                    f.write(data[:5])
                raise OSError(errno.ENOSPC, "No space left on device")       # a write gives no file name
            real(path, data)
        with mock.patch.object(run, "_write_file", full):
            code, lines = self.command()
        self.assertEqual((code, lines[-2:]), (1, ["@refused no-space the disk is full", "@result failed -"]))
        self.assertTrue(os.path.isdir(os.path.join(self.ud, "stages_work", "doa2u.new")))
        self.assertFalse(os.path.exists(os.path.join(self.ud, "stages_work", "doa2u.ready")))
        self.assertEqual(tree(os.path.join(self.ud, "stages")), before)
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        self.assertEqual(self.command()[0], 0)
        for stage in STAGES:
            self.is_new(stage, *self.new_set())

    def test_a_full_disk_at_the_other_writes(self):
        full = OSError(errno.ENOSPC, "No space left on device")

        def xbe_copy(folder, work_dir):
            try:
                raise full
            except OSError as e:
                raise ImportRefused("DOA2.xbe", "could not write the restored copy (%s)" % e, code="no-write")
        with mock.patch.object(sources, "check_doa2u", xbe_copy):
            self.refused("no-space", "the disk is full")
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        with self.fails_for("aquarium", full):                  # it is about all stages, not this one
            self.refused("no-space", "the disk is full")
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        real = importer._rename

        def marker(source, target):
            if target.endswith("doa2u.ready"):
                raise full
            real(source, target)
        with mock.patch.object(importer, "_rename", marker):
            self.assertEqual(self.command()[1][-2:], ["@refused no-space the disk is full", "@result failed -"])
        self.assertFalse([name for name in tree(self.ud) if "ready" in name])

    def test_a_report_that_cannot_be_written(self):
        real = importer._rename

        def no_report(source, target):
            if target.endswith(".json"):
                raise PermissionError(errno.EACCES, "no")
            real(source, target)
        with mock.patch.object(importer, "_rename", no_report):
            code, lines = self.command()
        self.assertEqual((code, lines[-1]), (0, "@result ok -"))
        self.assertTrue(lines[-2].startswith("warning: "))
        self.new_set()


class ExpectedFiles(Command):
    def test_the_list(self):
        target = os.path.join(self.root, "list.json")
        self.patch(run, "load_data", mock.Mock(side_effect=AssertionError("the list is not read to make it")))
        self.assertEqual(self.command(*self.arguments("--write-expected", target))[0], 0)
        first = read(target)
        self.assertEqual(json.loads(first), {**self.expected, "stages_version": 1})
        self.assertFalse(os.path.exists(os.path.join(self.ud, "stages_work", "doa2u.new")))
        self.assertEqual(self.command(*self.arguments("--write-expected", target))[0], 0)
        self.assertEqual(read(target), first)
        # Another file means another version, so that players are offered the new stages.
        write(first.replace(sha256(self.right["aquarium"]["motion.bin"]).encode(), b"0" * 64), target)
        self.assertNotEqual(read(target), first)
        self.assertEqual(self.command(*self.arguments("--write-expected", target))[0], 0)
        self.assertEqual(json.loads(read(target)), {**self.expected, "stages_version": 2})

    def test_not_from_the_game_and_not_from_a_failed_stage(self):
        target = os.path.join(self.root, "list.json")
        self.refused("failed", "the list of expected files is not made by the game", *self.arguments("--write-expected", target, "--from-game"))
        os.remove(os.path.join(self.ud, *REPORT.split("/")))
        with self.fails_for("aquarium", convert.StageError("game-files", "stage_SEA.xpr")):
            self.refused("game-files", "stage_SEA.xpr", *self.arguments("--write-expected", target))
        self.assertFalse(os.path.exists(target))

    def test_the_list_in_the_package(self):
        """Sizes and hashes, and nothing else, for the files the converter makes."""
        got = json.loads(read(TOOLS, "doa2u_importer", "data", "expected_stages.json"))
        self.assertGreaterEqual(got.pop("stages_version"), 1)
        self.assertEqual({stage: sorted(files) for stage, files in got["stages"].items()},
                         {stage: sorted(files) for stage, files in self.right.items()})
        self.assertEqual((sorted(got), list(got["doa4"])), (["doa4", "stages"], ["stage_AQU.tp"]))
        for files in (got["doa4"], *got["stages"].values()):
            for size, digest in files.values():
                self.assertTrue(isinstance(size, int) and re.fullmatch("[0-9a-f]{64}", digest))


@needs_numpy
class AsTheGameStartsIt(unittest.TestCase):
    def test_a_process_of_its_own(self):
        """Nothing here is patched: the arguments, the exit code and UTF-8 on the other end of a pipe."""
        with tempfile.TemporaryDirectory() as folder:
            ud = os.path.join(folder, "\u00e9 \u30b2\u30fc\u30e0 data")
            os.makedirs(ud)
            got = subprocess.run([sys.executable, "-E", "-s", "-B", "-m", "doa2u_importer", "stages", "--user-data", ud, "--game", folder,
                                  "--doa2u", folder, "--from-game", "--progress"], cwd=TOOLS, capture_output=True, timeout=100,
                                 creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            lines = got.stdout.decode("utf-8").splitlines()
            report, = [name for name in os.listdir(os.path.join(ud, "stages_work")) if name.endswith(".json")]
            self.assertEqual(lines, ["@phase stages", "@progress 0 310", "report: " + os.path.join(ud, "stages_work", report),
                                     "@refused missing-file datadvd.afs", "@result failed -"])
            self.assertEqual((got.returncode, got.stderr.split()), (1, b"stages refused: missing-file: datadvd.afs".split()))

    def test_the_costume_import_does_not_load_numpy(self):
        code = "import sys; sys.path.insert(0, sys.argv[1]); from doa2u_importer import cli; cli.parser(); print('numpy' in sys.modules)"
        got = subprocess.run([sys.executable, "-B", "-c", code, TOOLS], capture_output=True, timeout=100)
        self.assertEqual(got.stdout.split(), [b"False"])


@needs_numpy
class WithTheGames(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.ud = folder.name
        self.games = made_up.folder_of("DOA2U_TEST_FOLDER"), made_up.folder_of("DOA4_TEST_FOLDER")

    def run_stages(self):
        lines = []
        with contextlib.redirect_stdout(io.StringIO()):
            try:
                run.run_stages(self.ud, game_dir=self.games[1], doa2u_dir=self.games[0], from_game=True, progress=lines.append)
            except run.StagesRefused:
                pass
        return lines

    def test_the_set_is_the_converters(self):
        reference = made_up.folder_of("DOA2U_STAGES_REFERENCE")
        self.assertTrue(self.run_stages()[-1].startswith("@result ok "))
        new = os.path.join(self.ud, "stages_work", "doa2u.new")
        want = {"manifest.txt"}
        for stage, folder in STAGES.items():
            for file in ("stage.tp", "stage_dat.bin"):
                want.add("%s.%s.pak" % (stage, file))
                right = read(reference, folder, "original", file)
                got = read(new, "%s.%s.pak" % (stage, file))
                self.assertTrue(got == pack.pack(right), "%s of %s" % (file, stage))
                self.assertTrue(pack.unpack(got) == right)
            for file in os.listdir(os.path.join(reference, folder, "sounds")):
                want.add("%s.%s" % (stage, file))
                self.assertTrue(read(new, "%s.%s" % (stage, file)) == read(reference, folder, "sounds", file), file)
            want.add(stage + ".motion.bin")
            motion.read_motion(read(new, stage + ".motion.bin"))
        self.assertEqual(set(os.listdir(new)), want)

    def test_a_stage_over_the_games_room_is_refused(self):
        self.assertEqual(convert.LARGEST_STAGE, 44564480)
        real = convert.build_doa4_stage_tp

        def too_large(*arguments):
            stage, stats = real(*arguments)
            return stage.ljust(44564481, b"\0"), stats
        with mock.patch.object(convert, "build_doa4_stage_tp", too_large):
            lines = self.run_stages()
        self.assertEqual(lines[-1], "@result failed -")
        self.assertRegex(lines[-2], r"^@refused failed stage\.tp of 01_frozen_peaks has 44564481 bytes, the game takes 44564480 at most, ")
        self.assertFalse(os.path.exists(os.path.join(self.ud, "stages_work", "doa2u.new")))


if made_up.HAS_NUMPY:
    REAL_BUILD, REAL_CHECK = convert.build_stage, sources.check_doa2u

if __name__ == "__main__":
    unittest.main()
