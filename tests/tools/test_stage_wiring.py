"""What the DOA2U stages' game code must keep, where no host test reaches (it needs the running game).

  music    DOA4's own music plays on these stages: the stage code has no music player, and never mutes the game's music
  tables   a stage whose motion.bin is missing or bad is left out before it takes a place in the list, and says why
  folders  a stage file directly in custom_stages is not used, and one log line says what a stage needs
  volume   the stages' sounds follow the game's effects volume
  names    no path is turned into text in the Windows code page, which throws for a name that the code page does not hold
  idle     while no stage is listed, every hook does the game's own work and nothing else

Run: py -3 -I tests/tools/test_stage_wiring.py
"""
import glob
import os
import re
import unittest

SRC = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "src"))


def code(name):
    """The file without its // comments, all blanks as one space."""
    with open(os.path.join(SRC, name), encoding="utf-8") as f:
        return re.sub(r"\s+", " ", re.sub(r"//[^\n]*", "", f.read()))


class StageWiring(unittest.TestCase):
    def test_no_music_player(self):
        files = sorted(os.path.basename(p) for p in glob.glob(os.path.join(SRC, "doa4_doa2u_*")) if not p.endswith("_copies.cpp"))
        self.assertIn("doa4_doa2u_stages.cpp", files)
        self.assertIn("doa4_doa2u_stages.h", files)
        for name in files:
            self.assertNotRegex(code(name).lower(), r"bgm|\badx|doa2u_adx", name)
        self.assertEqual(code("doa4_music_mute_hooks.cpp").count("doa2u_stages::"), 1)

    def test_a_stage_without_tables_takes_no_place(self):
        text = code("doa4_doa2u_stages.cpp")
        loop = text[text.index("for (const auto& dir : slot_folders)"):]
        check = re.search(r"if \(!g_tables\.Load\(dir, StageKindOf\(\*dat_src\), &why\)\) \{ REXLOG_WARN\([^;]*"
                          r"doa4::Utf8\(dir\.filename\(\)\), why\); continue; \}", loop)
        self.assertIsNotNone(check)
        for taken in ("free_pairs[pair_cursor++]", "replacements.push_back", "g_slots.push_back", "LoadCustomSfxFromDir(dir)"):
            self.assertGreater(loop.index(taken), check.end(), taken)
        self.assertEqual(text.count("g_slots.push_back"), 1)

    def test_only_stage_folders_are_read(self):
        text = code("doa4_doa2u_stages.cpp")
        install = text[text.index("void Install("):text.index("void OnStageListInit(")]
        self.assertEqual(install.count("replacements.push_back"), 2)
        slots = install.index("for (const auto& dir : slot_folders)")
        self.assertGreater(install.index("replacements.push_back"), slots)
        loose = install[install.index("directory_iterator(custom_dir, ec)"):install.index('custom_dir / "slots"')]
        self.assertRegex(loose, r"REXLOG_WARN\([^;]*is not used: a stage needs its own folder[^;]*motion\.bin[^;]*; break; \}")
        self.assertNotIn("Open(", loose)

    def test_no_path_goes_through_the_code_page(self):
        files = sorted(os.path.basename(p) for pattern in ("doa4_doa2u_stage*", "doa4_doa2u_sfx_pause*", "doa4_doa2u_vbuf_ring*",
                                                           "doa4_sea_fish_motion*") for p in glob.glob(os.path.join(SRC, pattern)))
        self.assertGreaterEqual(len(files), 10)
        for name in files:
            self.assertNotRegex(code(name), r"[.>](generic_)?string\(\)|\bstring<char>|\bfopen|CreateFileA", name)
        self.assertGreaterEqual(code("doa4_doa2u_stages.cpp").count("doa4::Utf8("), 8)

    def test_no_hook_acts_without_a_stage(self):
        text = code("doa4_doa2u_stages.cpp")
        self.assertEqual(text.count("bool NoStages() { return g_slots.empty(); }"), 1)
        hooks = re.findall(r"REX_HOOK_RAW\((\w+)\) \{ (?=(.{0,200}))", text)
        self.assertEqual(len(hooks), text.count("REX_HOOK_RAW("))
        self.assertGreaterEqual(len(hooks), 24)
        for name, body in hooks:
            self.assertTrue(body.startswith("if (doa4::doa2u_stages::NoStages()) { __imp__%s(ctx, base); return; }" % name), name)
        # what other files' hooks ask first
        self.assertIn("bool IsCustomStageActiveInAqu(const uint8_t* base) { if (NoStages()) return false;", text)
        self.assertRegex(text, r"void ApplyCustomFightCamera\([^)]*\) \{ if \(base == nullptr \|\| NoStages\(\) \|\| ")
        # the list is made and dropped at the start only
        install = slice(text.index("void Install("), text.index("void OnStageListInit("))
        change = r"g_slots\.(?!empty\(\)|size\(\))\w+|g_slots = "
        self.assertEqual(re.findall(change, text), re.findall(change, text[install]))
        self.assertEqual(re.findall(change, text), ["g_slots.push_back", "g_slots.clear"])

    def test_no_stage_is_listed_when_its_files_cannot_be_served(self):
        text = code("doa4_doa2u_stages.cpp")
        install = text[text.index("void Install("):text.index("void OnStageListInit(")]
        end = install[install.index("Overlay::Build("):]
        self.assertRegex(end, r"^Overlay::Build\(orig, std::move\(replacements\), &err\); "
                              r"if \(overlay\) err = doa4::afs::InstallOverlays\([^;]*; "
                              r"if \(!overlay \|\| !err\.empty\(\)\) \{ g_slots\.clear\(\); REXLOG_WARN\([^;]*err\); return; \}")
        self.assertEqual(end.count("REXLOG_WARN"), 1)
        self.assertEqual(end.count("return;"), 1)

    def test_the_active_kind_has_its_tables(self):
        text = code("doa4_doa2u_stages.cpp")
        given = re.findall(r"g_active_stage_kind = ([^;]*);", text)
        self.assertEqual(sorted(set(given)), ["0u", "g_tables.Has(stage_kind) ? static_cast<uint8_t>(stage_kind) : uint8_t(0)"])

    def test_effects_volume(self):
        hook = code("doa4_music_mute_hooks.cpp")
        body = hook[hook.index("REX_HOOK_RAW(sub_82771650)"):]
        body = body[:body.index("__imp__sub_82771650")]
        self.assertIn("EffectsVolume(base)) doa4::doa2u_stages::SetHostSeVolume(*volume);", body)


if __name__ == "__main__":
    unittest.main()
