"""The command `stages`: makes the three stages with DOA2U's own pictures from the player's files.

    python -m doa2u_importer stages --user-data D --game G (--doa2u F | --from-kept) [--from-game] [--progress]

It leaves a finished set for the game's next start, in the way of the costume import (importer.py):
  <ud>/stages_work/doa2u.new/     the set: manifest.txt and the files it names
  <ud>/stages_work/doa2u.ready    the SHA-1 of that manifest and a line feed; the last file of the set to be written
  <ud>/stages/doa2u/              the installed set. It is only read: a stage that comes out wrong is taken over from it
  <ud>/stages_old/                a finished set that was never put in place and is replaced now
  <ud>/stages_work/doa2u.lock, doa2u-xbe/, doa2u-stages-<stamp>.json (the report)
Nothing here is changed before all stages are made, except that what an interrupted run left is removed. The DOA2U and DOA4
folders are only read.

manifest.txt:
  version 1
  stages_version <n>                          the lowest of its stages
  stage <name> <stages_version> <fingerprint> the fingerprint: SHA-256 of stage_dat.bin and motion.bin, one after the other
  file <name> <size> <sha1>                   <stage>.stage.tp.pak, .stage_dat.bin.pak, .motion.bin, .sfx_*.wav

A stage counts only when every file has the size and SHA-256 of data/expected_stages.json. That list is about the files before
they are packed: another zlib may pack them differently. A stage that fails is left out or taken over from the installed set, and
the result is `partial`. When no stage can be made, or a file is missing, in use or of another version, everything stays as it is.

Lines with --progress: `@phase stages`, `@progress <n> <total>`, then `@result ok|partial <report>` with exit 0, or
`@refused <code> <text>` and `@result failed -` with exit 1. The codes are those of stages/__init__.py.

--from-game: the game starts this command. For costumes it means "stop when the set is finished, the next start puts it in place";
that is all this command ever does, so it changes nothing here.
--write-expected F: for us, writes the list of expected files to F and makes no set. Only with the importer's own Python, since
another numpy or Pillow may give other pictures.
"""
import datetime
import hashlib
import json
import os
import re
import time
import traceback

from .. import LOCKED as LOCKED_IMPORT
from .. import READ_ERROR, WRONG_DOA2U, ImportRefused, importer, load_data, reuse, sources
from . import FAILED, GAME_FILES, LOCKED, MISSING_FILE, NO_SPACE, OTHER_VERSION, StagesRefused, convert, motion, pack, sounds

NAMES = {"01_frozen_peaks": "frozen_peaks", "02_new_zack_island_bc": "new_zack_island", "03_aquarium_sea": "aquarium"}
EXPECTED = "expected_stages.json"
MANIFEST = "manifest.txt"
NEEDED = (".stage.tp.pak", ".stage_dat.bin.pak", ".motion.bin")     # what no stage can do without
UPSCALED = ".stage_hd.tp.pak"
ONE_STAGE = (GAME_FILES, FAILED)        # a stage can fail with these alone; any other code is about all of them
BUILT, HEARD, PACKED, WRITTEN = 60, 70, 100, 10     # progress: within a stage, and for writing the set; about its share of the time
STAGE_LINE = re.compile(r"stage ([a-z_]+) ([1-9][0-9]{0,8}) ([0-9a-f]{64})")
FILE_LINE = re.compile(r"file (([a-z_]+)\.[A-Za-z0-9_][A-Za-z0-9_.]*) ([0-9]{1,12}) ([0-9a-f]{40})")


def _digest(data):
    return [len(data), hashlib.sha256(data).hexdigest()]


def _write_file(path, data):
    """Every file of the set but the marker (a test makes it fail)."""
    with open(path, "xb") as f:
        f.write(data)


def _read_file(path):
    with open(path, "rb") as f:
        return f.read()


def _chain(e):
    """The exception and what caused it."""
    found = []
    while e is not None and e not in found:
        found.append(e)
        e = e.__cause__ or e.__context__
    return found


def _cause(e):
    """For the report, so that a fault of ours can be told from a damaged file."""
    return {"cause": ["%s: %s" % (type(x).__name__, x) for x in _chain(e)], "traceback": "".join(traceback.format_exception(e))}


def _as_refusal(e):
    """The StagesRefused that an exception ends the run with."""
    chain = _chain(e)
    if any(importer._disk_full(x) for x in chain):
        return StagesRefused(NO_SPACE, "the disk is full")
    if isinstance(e, StagesRefused):
        return e
    if isinstance(e, ImportRefused):
        if e.code == LOCKED_IMPORT:
            return StagesRefused(LOCKED, e.reason)
        if e.code == WRONG_DOA2U:
            return StagesRefused(OTHER_VERSION, os.path.basename(e.path))
        if e.code == READ_ERROR and any(isinstance(x, PermissionError) for x in chain):
            return StagesRefused(LOCKED, os.path.basename(e.path))
        return StagesRefused(FAILED, str(e))
    return StagesRefused(FAILED, "%s: %s" % (type(e).__name__, e))


def write_manifest(stages, files):
    """The bytes of manifest.txt. stages: {name: (stages_version, fingerprint)}, files: {name: bytes}."""
    lines = ["version 1", "stages_version %d" % min(version for version, _ in stages.values())]
    lines += ["stage %s %d %s" % (name, *stages[name]) for name in sorted(stages)]
    lines += ["file %s %d %s" % (name, len(files[name]), hashlib.sha1(files[name]).hexdigest()) for name in sorted(files)]
    return "".join(line + "\n" for line in lines).encode("ascii")


def read_manifest(data):
    """({stage: (stages_version, fingerprint)}, {stage: {file name: (size, SHA-1)}}). ValueError for anything unknown."""
    lines = data.decode("ascii").split("\n")
    if lines[0] != "version 1":
        raise ValueError("not a manifest of version 1")
    stages, files = {}, {}
    for line in lines[2:]:
        stage, file = STAGE_LINE.fullmatch(line), FILE_LINE.fullmatch(line)
        if stage:
            stages[stage[1]] = int(stage[2]), stage[3]
        elif file:
            files.setdefault(file[2], {})[file[1]] = int(file[3]), file[4]
        elif line:
            raise ValueError("the manifest has a line that is not known")
    return stages, files


class _Run:
    def __init__(self, user_data, game, doa2u, from_kept, from_game, write_expected, progress, clock):
        self.ud, self.game, self.doa2u, self.from_kept = os.path.abspath(user_data), game, doa2u, from_kept
        self.from_game, self.write_expected, self.progress = from_game, write_expected, progress
        self.work, self.old = os.path.join(self.ud, "stages_work"), os.path.join(self.ud, "stages_old")
        self.installed = os.path.join(self.ud, "stages", "doa2u")
        self.new, self.ready = os.path.join(self.work, "doa2u.new"), os.path.join(self.work, "doa2u.ready")
        self.stamp = (clock or datetime.datetime.now)().strftime("%Y%m%d-%H%M%S")
        self.started, self.total = time.monotonic(), len(NAMES) * PACKED + WRITTEN
        self.report = {"format": 1, "stamp": self.stamp, "failed": [], "stages": {}, "log": [],
                       "inputs": {"user_data": self.ud, "game": game, "doa2u": doa2u, "from_kept": from_kept, "from_game": from_game}}

    def at(self, kind, *fields):
        if self.progress is not None:
            self.progress("@%s %s" % (kind, " ".join(importer._one_line(f) for f in fields)))

    def note(self, text):
        self.report["log"].append(text)

    def say(self, text):
        self.note(text)
        importer.emit(importer._one_line(text))

    def run(self):
        report = None
        try:
            if not os.path.isdir(self.ud):
                raise StagesRefused(FAILED, "there is no user data folder %s" % self.ud)
            with importer._Lock(os.path.join(self.work, "doa2u.lock")):
                try:
                    self.steps()
                except Exception as e:
                    refusal = _as_refusal(e)
                    self.report.update(result="refused", refusal={"code": refusal.code, "text": refusal.text, **_cause(e)})
                    raise
                finally:
                    report = self.write_report()
        except Exception as e:
            refusal = _as_refusal(e)
            self.at("refused", refusal.code, refusal.text)
            self.at("result", "failed", "-")
            if refusal is e:
                raise
            raise refusal from e
        self.at("result", self.report["result"], report or "-")
        return self.report

    def steps(self):
        self.at("phase", "stages")
        self.at("progress", 0, self.total)
        if self.write_expected and self.from_game:
            raise StagesRefused(FAILED, "the list of expected files is not made by the game")
        self.clear_leftovers()
        files = self.open_sources()
        if self.write_expected:
            return self.write_list(files)
        expected = load_data(EXPECTED)
        made, failed = {}, {}
        for number, (stage, name) in enumerate(NAMES.items()):
            try:
                made[name] = self.make(stage, files, number * PACKED, expected["stages"][name])
            except Exception as e:
                failed[name] = _as_refusal(e)
                if failed[name].code not in ONE_STAGE:
                    raise
                self.report["failed"].append({"stage": name, "code": failed[name].code, "reason": failed[name].text, **_cause(e)})
                self.say("%s could not be made: %s" % (name, failed[name].text))
            self.at("progress", (number + 1) * PACKED, self.total)
        if not made:
            self.refuse_all(files, expected, failed)
        stages = {name: (expected["stages_version"], fingerprint) for name, (fingerprint, _) in made.items()}
        found = {file: data for _, one in made.values() for file, data in one.items()}
        for entry in self.report["failed"]:
            entry["kept_version"] = self.take_over(entry["stage"], stages, found)
        self.write_set(stages, found)
        self.report.update(result="partial" if failed else "ok", folder=self.new, stages={
            name: {"version": version, "fingerprint": fingerprint, "made": name in made}
            for name, (version, fingerprint) in stages.items()})
        self.at("progress", self.total, self.total)

    # ---- before ----

    def clear_leftovers(self):
        """An unfinished set and a marker without its set go, and so do our temporary files. A finished set stays for now."""
        for path, is_kind, kind in ((self.new, os.path.isdir, "folder"), (self.ready, os.path.isfile, "file")):
            if os.path.lexists(path) and not is_kind(path):
                raise StagesRefused(FAILED, "%s is not a %s; move it away and run again" % (path, kind))
        for name in os.listdir(self.work):
            if re.fullmatch(r"doa2u(\.ready|-stages-.*\.json)\.tmp\d+", name):
                reuse.remove_path(os.path.join(self.work, name))
        manifest = os.path.join(self.new, MANIFEST)
        if os.path.isfile(self.ready) and os.path.isfile(manifest) \
                and _read_file(self.ready) == (importer._sha1_file(manifest) + "\n").encode("ascii"):
            return
        if os.path.isfile(self.ready):
            reuse.remove_path(self.ready)
        if os.path.isdir(self.new):
            reuse.remove_path(self.new)
            self.say("an unfinished set of stages was removed")

    def open_sources(self):
        if self.from_kept:
            raise StagesRefused(MISSING_FILE, "no DOA2U files were kept")
        try:
            folder = sources.resolve_doa2u_folder(self.doa2u)
        except ImportRefused as e:
            raise StagesRefused(MISSING_FILE, os.path.basename(e.path)) from e
        try:
            sources.find_xbe(folder)
        except ImportRefused as e:
            raise StagesRefused(MISSING_FILE, "DOA2.xbe") from e
        xbe = sources.check_doa2u(self.doa2u, os.path.join(self.work, "doa2u-xbe"))
        paths = []
        for where, name in ((folder, "datahdd.afs"), (folder, "datadvd.afs"), (self.game, "stg.afs")):
            path = sources._find_entry_ci(where, name, preferred=(name,))
            if path is None:
                raise StagesRefused(MISSING_FILE, name)
            paths.append(path)
        return convert.StageSources(*paths, xbe)

    # ---- the stages ----

    def build(self, stage, files, before):
        """{file: bytes} of a stage, before anything is packed."""
        self.report["step"] = "making %s" % NAMES[stage]
        stage_tp, stage_dat = convert.build_stage(stage, files, log=self.note)
        self.at("progress", before + BUILT, self.total)
        found = {"stage.tp": stage_tp, "stage_dat.bin": stage_dat, "motion.bin": motion.write_motion(NAMES[stage], files.tables()),
                 **sounds.build_sounds(stage, files)}
        self.at("progress", before + HEARD, self.total)
        return found

    def make(self, stage, files, before, expected):
        """(fingerprint, {file name in the set: bytes}) of a stage that came out as it should."""
        found = self.build(stage, files, before)
        wrong = sorted(file for file in {**found, **expected} if file not in found or _digest(found[file]) != expected.get(file))
        if wrong:
            raise StagesRefused(FAILED, "%s came out different: %s" % (NAMES[stage], ", ".join(wrong)))
        fingerprint = hashlib.sha256(found["stage_dat.bin"] + found["motion.bin"]).hexdigest()
        for file in ("stage.tp", "stage_dat.bin"):
            found[file + ".pak"] = pack.pack(found.pop(file))
        return fingerprint, {"%s.%s" % (NAMES[stage], file): data for file, data in found.items()}

    def refuse_all(self, files, expected, failed):
        """No stage could be made. A changed stg.afs is the one cause that gives no error of its own."""
        if _digest(files.doa4("stage_AQU.tp")) != expected["doa4"]["stage_AQU.tp"]:
            raise StagesRefused(OTHER_VERSION, "stage_AQU.tp")
        codes = {e.code for e in failed.values()}
        raise StagesRefused(codes.pop() if len(codes) == 1 else FAILED, ", ".join(dict.fromkeys(e.text for e in failed.values())))

    def take_over(self, name, stages, found):
        """Puts a stage of the installed set into `stages` and `found`; its version, or None when it has none that is whole."""
        path = os.path.join(self.installed, MANIFEST)
        try:
            versions, listed = read_manifest(_read_file(path))
            if name not in versions:
                raise ValueError("it is not in the installed set")
            if any(name + end not in listed.get(name, {}) for end in NEEDED):
                raise ValueError("the installed set does not list all its files")
            whole = {}
            for file, (size, sha1) in listed[name].items():
                path = os.path.join(self.installed, file)
                data = _read_file(path) if os.path.lexists(path) else None
                if data is not None and (len(data), hashlib.sha1(data).hexdigest()) == (size, sha1):
                    whole[file] = data
                elif file == name + UPSCALED:       # the stage works without it
                    self.say("%s is damaged and left out" % file)
                else:
                    raise ValueError("%s is damaged" % file)
        except (FileNotFoundError, NotADirectoryError, ValueError) as e:
            self.say("%s: no older one is taken over (%s: %s)" % (name, type(e).__name__, e))
            return None
        except PermissionError as e:        # it may be whole: do not lose it
            raise StagesRefused(LOCKED, os.path.basename(path)) from e
        stages[name] = versions[name]
        found.update(whole)
        self.say("%s: the installed one (version %d) stays" % (name, versions[name][0]))
        return versions[name][0]

    # ---- after ----

    def write_set(self, stages, found):
        self.report["step"] = "writing the set"
        if os.path.isdir(self.new):         # finished, but the game has not put it in place yet
            os.makedirs(self.old, exist_ok=True)
            importer._rename(self.new, importer.free_name(self.old, "doa2u.new-" + self.stamp))
            reuse.remove_path(self.ready)
        os.mkdir(self.new)
        for name in sorted(found):
            _write_file(os.path.join(self.new, name), found[name])
        manifest = write_manifest(stages, found)
        _write_file(os.path.join(self.new, MANIFEST), manifest)
        importer._write_new(self.ready, (hashlib.sha1(manifest).hexdigest() + "\n").encode("ascii"))
        self.say("%d stages, %d files, %d bytes: ready for the game's next start"
                 % (len(stages), len(found), sum(map(len, found.values()))))

    def write_list(self, files):
        """The list of expected files. Its stages_version rises when a file changed, so that players are offered the new stages."""
        found = {"doa4": {"stage_AQU.tp": _digest(files.doa4("stage_AQU.tp"))}, "stages": {
            name: {file: _digest(data) for file, data in sorted(self.build(stage, files, number * PACKED).items())}
            for number, (stage, name) in enumerate(NAMES.items())}}
        version = 1
        if os.path.exists(self.write_expected):
            old = json.loads(_read_file(self.write_expected))
            version = old.pop("stages_version")
            version += old != found
        text = json.dumps({"stages_version": version, **found}, indent=1) + "\n"
        temp = self.write_expected + ".tmp"
        with open(temp, "wb") as f:
            f.write(text.encode("ascii"))
        os.replace(temp, self.write_expected)
        self.report.update(result="ok")
        self.say("stages_version %d written to %s" % (version, self.write_expected))
        self.at("progress", self.total, self.total)

    def write_report(self):
        """The path of the report, or None."""
        self.report["seconds"] = round(time.monotonic() - self.started, 1)
        path = importer.free_name(self.work, "doa2u-stages-" + self.stamp, ".json")
        try:
            importer._write_new(path, (json.dumps(self.report, indent=1) + "\n").encode("ascii"))
        except ImportRefused as e:
            importer.emit("warning: %s" % importer._one_line(e))
            return None
        importer.emit("report: %s" % path)
        return path


def run_stages(user_data, *, game_dir, doa2u_dir=None, from_kept=False, from_game=False, write_expected=None, progress=None,
               clock=None):
    """Runs the command and gives its report (also written to <ud>/stages_work/). StagesRefused for every refusal. progress: a
    callable that takes one `@` line; clock: gives the time for the report's name."""
    return _Run(user_data, game_dir, doa2u_dir, from_kept, from_game, write_expected, progress, clock).run()
