#!/usr/bin/env python3
"""Create a clean Apple Silicon release archive from an existing Metal build.

Only the executable, runtime libraries, launcher, and notices are staged.
Never include a player's game files, settings, saves, generated sources or logs.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TAG = re.compile(r"(?:macos-)?alpha-v[0-9]+\.[0-9]+\.[0-9]+(?:-mac[0-9]+)?")
COMMIT = re.compile(r"[0-9a-f]{40}")
REQUIRED = {
    "libSDL3.0.dylib", "libdxilconv.dylib", "libmetalirconverter.dylib",
    "librexapp.dylib", "librexbase.dylib", "librexgpu.dylib",
    "librexgpu-xenos-metal.dylib", "librexui-sdl3.dylib",
    "librexhid-sdl3.dylib", "librexapu-sdl3.dylib",
}
VULKAN = ("libvulkan.1.dylib", "libMoltenVK.dylib")


def run(*args):
    return subprocess.check_output(args, text=True).strip()


def copy_file(source, destination):
    if not source.is_file():
        raise ValueError(f"Required release file missing: {source}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, destination)


def sha(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def stage(build, out, tag, port_commit, sdk_commit):
    if not TAG.fullmatch(tag) or not all(COMMIT.fullmatch(v) for v in (port_commit, sdk_commit)):
        raise ValueError("Invalid release tag or commit")
    if out.exists() and (not out.is_dir() or any(out.iterdir())):
        raise ValueError(f"Output must be an empty directory: {out}")
    sdk = ROOT / "out/sdk-source/rexglue-sdk"
    dxc = ROOT / "out/sdk-source/DirectXShaderCompiler"
    converter = ROOT / "out/sdk-source/metal-shader-converter"
    libs = {p.name: p for p in build.glob("*.dylib")
            if p.is_file() and (p.name.startswith("librex") or p.name in REQUIRED or p.name == "libTracyClient.dylib")}
    if REQUIRED - libs.keys():
        raise ValueError("Missing runtime libraries: " + ", ".join(sorted(REQUIRED - libs.keys())))
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp) / f"DOA4-{tag}-macOS-arm64"
        runtime = base / "out/build/mac-arm64-metal"
        copy_file(build / "dead_or_alive_4", runtime / "dead_or_alive_4")
        for name, src in sorted(libs.items()):
            copy_file(src, runtime / name)
        for name in VULKAN:
            src = build / "vulkan/lib" / name
            # Older local CMake builds may have copied the loader inside a
            # directory of the same name. Normalize that known layout.
            if src.is_dir():
                src = src / name
            copy_file(src, runtime / "vulkan/lib" / name)
        icd = Path("vulkan/share/vulkan/icd.d/MoltenVK_icd.json")
        copy_file(build / icd, runtime / icd)
        copy_file(ROOT / "tools/run_macos.sh", base / "tools/run_macos.sh")
        copy_file(ROOT / "Play DOA4 macOS.command", base / "Play DOA4 macOS.command")
        copy_file(ROOT / "LICENSE", base / "LICENSE")
        copy_file(ROOT / "THIRD_PARTY_NOTICES.md", base / "THIRD_PARTY_NOTICES.md")
        notices = base / "licenses"
        copy_file(sdk / "LICENSE", notices / "ReXGlue/LICENSE")
        # Keep SDK and converter attributions alongside distributed libraries.
        shutil.copytree(sdk / "docs/licenses", notices / "ReXGlue/third-party", dirs_exist_ok=True)
        for src in sorted((sdk / "thirdparty").iterdir()):
            if src.is_dir():
                for p in sorted(src.iterdir()):
                    if p.is_file() and p.name.upper().startswith(("LICENSE", "COPYING", "NOTICE")):
                        copy_file(p, notices / "ReXGlue" / src.name / p.name)
        for name in ("LICENSE.TXT", "ThirdPartyNotices.txt"):
            copy_file(dxc / name, notices / "DirectXShaderCompiler" / name)
        for name in ("LICENSE.txt", "Acknowledgements.rtf"):
            copy_file(converter / "include" / name, notices / "MetalShaderConverter" / name)
        # Verify architecture and dependencies before archiving. Use the
        # existing loader paths, never distribute a dependency from the host.
        binaries = [runtime / "dead_or_alive_4", *sorted(runtime.rglob("*.dylib"))]
        names = {p.name for p in binaries}
        for binary in binaries:
            if "arm64" not in run("lipo", "-archs", str(binary)).split():
                raise ValueError(f"Not an Apple Silicon binary: {binary.name}")
            for line in run("otool", "-arch", "arm64", "-L", str(binary)).splitlines()[1:]:
                dep = line.strip().split(" (compatibility", 1)[0]
                if dep.startswith(("/usr/lib/", "/System/Library/")):
                    continue
                if dep.startswith(("@rpath/", "@loader_path/", "@executable_path/")) and Path(dep).name in names:
                    continue
                raise ValueError(f"Unbundled dependency in {binary.name}: {dep}")
        (base / "README.txt").write_text(
            f"DOA4 Online {tag} (Apple Silicon / native Metal)\n"
            f"Port commit: {port_commit}\nSDK commit: {sdk_commit}\n\n"
            "Extract the archive and open Play DOA4 macOS.command, or run ./tools/run_macos.sh.\n"
            "On first launch provide your own matching extracted DOA4 (Rev 1) game files.\n"
            "No game data, personal saves, keys, or generated source files are included.\n"
            "This is an experimental Mac port, not an upstream official build.\n"
            "Online cross-play has not been certified. Manual release updates only.\n"
            "The Metal Shader Converter is distributed solely for shader conversion on Apple hardware.\n"
            "This archive is not notarized; macOS may ask you to approve opening it.\n",
            encoding="utf-8")
        for script in (base / "Play DOA4 macOS.command", base / "tools/run_macos.sh"):
            os.chmod(script, 0o755)
        out.mkdir(parents=True, exist_ok=True)
        archive = out / (base.name + ".tar.gz")
        with tarfile.open(archive, "w:gz") as tf:
            tf.add(base, arcname=base.name)
        (out / "SHA256SUMS-macos.txt").write_text(f"{sha(archive)}  {archive.name}\n")
        print(archive)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--build", type=Path, default=ROOT / "out/build/mac-arm64-metal")
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--tag", required=True)
    p.add_argument("--port-commit", required=True)
    p.add_argument("--sdk-commit", required=True)
    a = p.parse_args()
    stage(a.build, a.out, a.tag, a.port_commit, a.sdk_commit)
