"""tools/doa2u_upscaler_asset.py over made-up archives, and what ties the upscaler package to the game: the names both sides
use, the pins, the start-up clean-up, the release workflow and the notices. No program and no model is needed.

Run: py -3 -I tests/tools/test_upscaler_asset.py
"""
import contextlib
import copy
import hashlib
import io
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
import zipfile

sys.dont_write_bytecode = True
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(REPO, "tools"))
import doa2u_asset  # noqa: E402
import doa2u_upscaler_asset as upscaler  # noqa: E402
import release_assets_check  # noqa: E402


def sha(data):
    return hashlib.sha256(data).hexdigest()


def read(*parts):
    with open(os.path.join(REPO, *parts), encoding="utf-8") as f:
        return f.read()


TAKEN = {"prog.exe": b"MZ program" * 50, "models/m.param": b"7767517\n", "models/m.bin": bytes(range(256)) * 40}
SAMPLES = {"input.jpg": b"a picture", "readme.md": b"words"}
LICENCES = {"A.txt": b"licence A\n", "b.txt": b"licence b\n"}


class Case(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="upscaler_asset_")
        self.addCleanup(folder.cleanup)
        self.root = folder.name
        self.licence_dir = os.path.join(self.root, "licences")
        os.mkdir(self.licence_dir)
        for name, data in LICENCES.items():
            self.write("licences/" + name, data)
        self.outs = 0

    def write(self, name, data):
        path = os.path.join(self.root, *name.split("/"))
        with open(path, "wb") as f:
            f.write(data)
        return path

    def archive(self, files, *, date=(2022, 4, 24, 0, 0, 0)):
        """An archive of files and what the tool's list says of the usual one, for this archive's bytes."""
        path = os.path.join(self.root, "archive.zip")
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr(zipfile.ZipInfo("models/", date_time=date), b"")
            for name, data in files.items():
                z.writestr(zipfile.ZipInfo(name, date_time=date), data)
        with open(path, "rb") as f:
            whole = f.read()
        return path, {"name": "official.zip", "size": len(whole), "sha256": sha(whole), "program": "prog.exe",
                      "taken": {n: (len(d), sha(d)) for n, d in TAKEN.items()}, "not_taken": tuple(SAMPLES)}

    def make(self, files=None, *, platform="windows", change=None, pin_dir=None):
        """(out folder, printed text) of one run; Refused comes through."""
        path, listed = self.archive({**TAKEN, **SAMPLES} if files is None else files)
        if change:
            listed = copy.deepcopy(listed)
            change(listed)
        self.outs += 1
        out = os.path.join(self.root, f"out{self.outs}")
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            upscaler.make_asset(platform, path, out, archive=listed, licence_dir=self.licence_dir,
                                licences={n: (len(d), sha(d)) for n, d in LICENCES.items()}, pin_dir=pin_dir or self.root)
        return out, text.getvalue()

    def refused(self, needle, *args, **kwargs):
        with self.assertRaises(doa2u_asset.Refused) as caught:
            self.make(*args, **kwargs)
        self.assertIn(needle, str(caught.exception))
        self.assertFalse(os.path.exists(os.path.join(self.root, f"out{self.outs}")))


class Asset(Case):
    def test_what_is_in_the_zip(self):
        for platform, prefix, pin_name in (("windows", "DOA2U-upscaler-", "doa2u_upscaler_pin.txt"),
                                           ("linux", "DOA2U-upscaler-linux-", "doa2u_upscaler_pin_linux.txt")):
            with self.subTest(platform):
                out, _ = self.make(platform=platform)
                want = {"upscaler/" + n: d for n, d in TAKEN.items()} | {"upscaler/licenses/" + n: d for n, d in LICENCES.items()}
                # the content_id, worked out here from its definition
                lines = "".join(f"{n[len('upscaler/'):]}\t{len(d)}\t{sha(d)}\n" for n, d in sorted(want.items()))
                cid = sha(lines.encode())
                marker = b'{"content_id": "' + cid.encode() + b'", "library_version": 1}\n'
                name = prefix + cid[:12] + ".zip"
                self.assertEqual(sorted(os.listdir(out)), sorted([name, pin_name]))
                with open(os.path.join(out, name), "rb") as f:
                    data = f.read()
                with zipfile.ZipFile(io.BytesIO(data)) as z:
                    self.assertEqual(z.namelist(), sorted(want) + ["upscaler/upscaler.json"])
                    self.assertEqual({n: z.read(n) for n in z.namelist()}, want | {"upscaler/upscaler.json": marker})
                    self.assertEqual({i.date_time for i in z.infolist()}, {(1980, 1, 1, 0, 0, 0)})
                    executable = [i.filename for i in z.infolist() if (i.external_attr >> 16) & 0o111]
                self.assertEqual(executable, ["upscaler/prog.exe"] if platform == "linux" else [])
                with open(os.path.join(out, pin_name), "rb") as f:
                    pin = f.read()
                self.assertEqual(pin.decode(), f"name={name}\nsha256={sha(data)}\nzip_bytes={len(data)}\n"
                                 f"unpacked_bytes={sum(map(len, want.values())) + len(marker)}\nfiles={len(want) + 1}\ncontent_id={cid}\nlibrary_version=1\n")
                self.assertIsNone(upscaler.pin_problem(os.path.join(out, pin_name), platform))

    def test_two_runs_give_the_same_bytes(self):
        def whole(out):
            files = {}
            for name in os.listdir(out):
                with open(os.path.join(out, name), "rb") as f:
                    files[name] = f.read()
            return files
        first, _ = self.make()
        # the order and the dates in the archive do not reach the result
        path, listed = self.archive(dict(reversed({**TAKEN, **SAMPLES}.items())), date=(2024, 1, 1, 0, 0, 0))
        out = os.path.join(self.root, "again")
        with contextlib.redirect_stdout(io.StringIO()):
            upscaler.make_asset("windows", path, out, archive=listed, licence_dir=self.licence_dir,
                                licences={n: (len(d), sha(d)) for n, d in LICENCES.items()}, pin_dir=self.root)
        self.assertEqual(len(whole(first)), 2)
        self.assertEqual(whole(first), whole(out))

    def test_refused(self):
        everything = {**TAKEN, **SAMPLES}
        self.refused("vcomp140d.dll: in the archive, but not on the list", {**everything, "vcomp140d.dll": b"debug"})
        self.refused("models/m.bin: not in the archive", {n: d for n, d in everything.items() if n != "models/m.bin"})
        self.refused("models/m.bin: 10240 bytes", {**everything, "models/m.bin": TAKEN["models/m.bin"][::-1]})
        self.refused("not official.zip", change=lambda listed: listed.update(sha256="0" * 64))
        self.refused("not official.zip", change=lambda listed: listed.update(size=listed["size"] + 1))
        self.write("licences/extra.txt", b"x")
        self.refused("extra.txt: in ")
        os.remove(os.path.join(self.licence_dir, "extra.txt"))
        self.write("licences/A.txt", b"licence A\r\n")
        self.refused("A.txt: 11 bytes")
        os.remove(os.path.join(self.licence_dir, "A.txt"))
        self.refused("A.txt: not in ")

    def test_a_name_the_game_would_refuse(self):
        def con(listed):
            listed["taken"]["con.bin"] = (1, sha(b"c"))
        self.refused("upscaler/con.bin: a reserved name", {**TAKEN, **SAMPLES, "con.bin": b"c"}, change=con)

    def test_a_used_folder(self):
        path, listed = self.archive({**TAKEN, **SAMPLES})
        with self.assertRaisesRegex(doa2u_asset.Refused, "not a new or empty folder"):
            upscaler.make_asset("windows", path, self.root, archive=listed)

    def test_the_file_the_pin_names_is_kept(self):
        out, text = self.make()
        with open(os.path.join(out, "doa2u_upscaler_pin.txt"), encoding="ascii") as f:
            pin = f.read()
        self.write("doa2u_upscaler_pin.txt", pin.encode())
        self.make()  # the same bytes
        self.write("doa2u_upscaler_pin.txt", re.sub("sha256=.*", "sha256=" + "1" * 64, pin).encode())
        self.refused("use that file")
        self.write("doa2u_upscaler_pin.txt", re.sub("(sha256|content_id)=.*", r"\1=" + "1" * 64, pin).encode())
        self.make()  # other content: a new package

    def test_check_pin(self):
        cid = "0123456789abcdef" * 4
        good = [f"name=DOA2U-upscaler-{cid[:12]}.zip", "sha256=" + "a" * 64, "zip_bytes=5", "unpacked_bytes=6", "files=7", "content_id=" + cid,
                "library_version=1"]

        def verdict(lines, platform="windows"):
            path = self.write("pin.txt", ("\n".join(lines) + "\n").encode())
            text = io.TextIOWrapper(io.BytesIO(), encoding="utf-8")
            with contextlib.redirect_stdout(text):
                code = upscaler.main(["--platform", platform, "--check-pin", path])
            text.seek(0)
            said = text.read()
            self.assertEqual(code == 0, "pin ok" in said)
            return code, said
        linux = [good[0].replace("upscaler-", "upscaler-linux-")] + good[1:]
        self.assertEqual(verdict(good)[0], 0)
        self.assertEqual(verdict(linux, "linux")[0], 0)
        self.assertIn("the linux file's", verdict(good, "linux")[1])
        self.assertIn("the windows file's", verdict(linux)[1])
        self.assertIn("is not DOA2U-upscaler-", verdict([good[0].replace("upscaler", "importer")] + good[1:])[1])
        self.assertIn("library_version '2' is not 1", verdict(good[:-1] + ["library_version=2"])[1])
        self.assertIn("6 lines, expected 7", verdict(good[:-1])[1])
        self.assertIn("sha256 'A", verdict([good[0], "sha256=" + "A" * 64] + good[2:])[1])


class ReleaseAssets(unittest.TestCase):
    """tools/release_assets_check.py: the files of a draft release against the four pins of this repository."""

    def setUp(self):
        self.assets = [{"name": "SHA256SUMS", "size": 3, "digest": "sha256:" + "0" * 64}]
        for pin in release_assets_check.PINS:
            values = dict(line.split("=", 1) for line in read(pin).split())
            self.assets.append({"name": values["name"], "size": int(values["zip_bytes"]), "digest": "sha256:" + values["sha256"]})

    def run_it(self, assets, returncode=0, text=None):
        asked = []

        def gh(command, **how):
            asked.append(command)
            return subprocess.CompletedProcess(command, returncode, json.dumps({"assets": assets}) if text is None else text, "no such release")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = release_assets_check.main(["alpha-v0.4.49"], run=gh)
        self.assertEqual(asked, [["gh", "release", "view", "alpha-v0.4.49", "--repo", "Dwreckgg/doa4-online", "--json", "assets"]])
        return code, out.getvalue()

    def test_four_pins(self):
        self.assertEqual(sorted(release_assets_check.PINS), sorted(n for n in os.listdir(REPO) if re.fullmatch(r"doa2u_.*_pin.*\.txt", n)))

    def test_all_there(self):
        code, out = self.run_it(self.assets)
        self.assertEqual((code, out.count(": ok")), (0, 4), out)

    def test_each_fault(self):
        for i in range(1, 5):
            name = self.assets[i]["name"]
            for change, said in (({"name": "x.zip"}, "is not in the release"), ({"size": 7}, "7 bytes"), ({"digest": "sha256:" + "1" * 64}, "SHA-256"),
                                 ({"digest": None}, "SHA-256"), ({"digest": ""}, "SHA-256")):
                with self.subTest(name=name, change=change):
                    assets = copy.deepcopy(self.assets)
                    assets[i].update(change)
                    code, out = self.run_it(assets)
                    self.assertEqual((code, out.count(": ok")), (1, 3), out)
                    self.assertIn(name, [line.split(": ")[0] for line in out.splitlines() if said in line])
        self.assertEqual(self.run_it([])[0], 1)

    def test_no_answer(self):
        self.assertEqual(self.run_it(self.assets, returncode=1)[0], 1)
        self.assertEqual(self.run_it(self.assets, text="not json")[0], 1)
        self.assertEqual(self.run_it(self.assets, text="[]")[0], 1)

    def test_checklist_has_the_command(self):
        text = read("docs", "RELEASE_CHECKLIST.md")
        command, publish = text.find("tools/release_assets_check.py alpha-v<x.y.z>"), text.find("--draft=false")
        self.assertTrue(0 < text.rfind("gh release upload") < command < publish)
        self.assertIn("the release's own commit", text[command - 400:command])


class Repository(unittest.TestCase):
    def test_the_lists(self):
        for platform, archive in upscaler.ARCHIVES.items():
            self.assertFalse(set(archive["taken"]) & set(archive["not_taken"]))
            self.assertIn(archive["program"], archive["taken"])
            self.assertNotIn("vcomp140d.dll", archive["taken"])  # Microsoft's debug runtime may not be passed on
            self.assertEqual([n for n in archive["taken"] if n.startswith("models/")], ["models/realesrgan-x4plus.param", "models/realesrgan-x4plus.bin"])

    def test_the_licence_texts(self):
        files = upscaler.licence_files(upscaler.LICENCE_DIR, upscaler.LICENCE_FILES)
        index = files["README.txt"].decode("ascii")
        notices = read("THIRD_PARTY_NOTICES.md")
        for name in files:
            if name != "README.txt":
                self.assertIn(name, index)
                self.assertIn(f"`{name}`", notices)
        self.assertIn("vcomp140.dll", index)
        self.assertIn("vcomp140.dll", notices)

    def test_the_pins(self):
        for platform, name in upscaler.PIN_FILE.items():
            path = os.path.join(REPO, name)
            self.assertIsNone(upscaler.pin_problem(path, platform))
            pin = upscaler.pin_values(path)
            # the pin is of this list and these texts: the content_id worked out from the lists alone, without the files
            listed = {**upscaler.ARCHIVES[platform]["taken"], **{"licenses/" + n: v for n, v in upscaler.LICENCE_FILES.items()}}
            lines = "".join(f"{n}\t{size}\t{digest}\n" for n, (size, digest) in sorted(listed.items()))
            self.assertEqual(pin["content_id"], sha(lines.encode()))
            self.assertEqual(pin["files"], str(len(listed) + 1))
            marker = len('{"content_id": "", "library_version": 1}\n') + 64
            self.assertEqual(pin["unpacked_bytes"], str(sum(size for size, _ in listed.values()) + marker))

    def test_the_game_uses_the_same_names(self):
        header = read("src", "doa4_doa2u_importer_get.h")
        programs = re.findall(r'kUpscalerProgram = "([^"]+)";', header)
        self.assertEqual(programs, [upscaler.ARCHIVES["windows"]["program"], upscaler.ARCHIVES["linux"]["program"]])
        self.assertIn(f'kUpscalerPackage = {{"{upscaler.FOLDER}", "{upscaler.MARKER}", kUpscalerProgram,', header)
        game, cmake = read("src", "doa4_doa2u_importer_game.cpp"), read("CMakeLists.txt")
        self.assertEqual(re.findall(r'#define DOA4_UPSCALER_PIN_STEM "([^"]+)"', game), [upscaler.stem("windows") + "-", upscaler.stem("linux") + "-"])
        self.assertEqual(re.findall(r'set\(DOA4_UPSCALER_PIN_FILE "\$\{CMAKE_CURRENT_SOURCE_DIR\}/([^"]+)"\)', cmake),
                         [upscaler.PIN_FILE["windows"], upscaler.PIN_FILE["linux"]])

    def test_a_self_built_game_never_downloads(self):
        game = read("src", "doa4_doa2u_importer_game.cpp")
        body = game[game.index("std::optional<Pin> UpscalerPin() {"):]
        body = body[:body.index("\n}\n")]
        self.assertLess(body.index("if (np::rules::IsDevBuild(DOA4_RELEASE_TAG)) return std::nullopt;"), body.index("Pin pin;"))

    def test_a_cut_off_download_is_cleaned_up_at_start(self):
        app = re.sub(r"\s+", " ", re.sub(r"//[^\n]*", "", read("src", "dead_or_alive_4_app.h")))
        start = app[app.index("rex::Result<void> OnConfigure("):]
        # on every system (the importer's own line is for Windows), and only by a game that can download
        self.assertIn("#endif if (doa4::doa2u_importer::UpscalerPin()) { for (std::string& note : doa4::doa2u_importer::CleanUpAtStart("
                      "doa4::doa2u_importer::kUpscalerPackage, doa4::updater::ExeDir())) { doa2u_cleanup_notes_.push_back(std::move(note)); } }", start)

    def test_the_release_workflow(self):
        text = read(".github", "workflows", "netplay-release.yml")
        self.assertIn("'doa2u_upscaler_pin.txt'", text[text.index("    paths: ["):text.index("    tags: [")])
        step = text[text.index("- name: Importer pin"):text.index("\n  build:")]
        for platform, name in upscaler.PIN_FILE.items():
            self.assertIn(f"python -I doa4-recomp/tools/doa2u_upscaler_asset.py --platform {platform} --check-pin doa4-recomp/{name}", step)
            self.assertIn(f"doa4-recomp/{name} | ConvertFrom-StringData).name", text[text.index("- name: Publish"):])
        self.assertEqual(step.count("if ($LASTEXITCODE -ne 0) { throw"), step.count("--check-pin"))


if __name__ == "__main__":
    unittest.main()
