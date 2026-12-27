#!/usr/bin/env python3
"""Stage the native macOS game as a local, ad-hoc-signed .app bundle."""
import argparse
from pathlib import Path
import plistlib
import shutil
import subprocess

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build", type=Path, required=True)
    ap.add_argument("--bundle", type=Path, required=True)
    args = ap.parse_args()
    build = args.build.resolve()
    bundle = args.bundle.resolve()
    if bundle.exists():
        raise SystemExit(f"Bundle already exists: {bundle}")
    if bundle.suffix != ".app":
        raise SystemExit("Bundle destination must end in .app")
    macos = bundle / "Contents" / "MacOS"
    macos.mkdir(parents=True)
    for source in [build / "dead_or_alive_4", *build.glob("*.dylib"),
                   build / "dead_or_alive_4.toml"]:
        if source.is_file():
            shutil.copy2(source, macos / source.name)
    if not (macos / "dead_or_alive_4").is_file():
        raise SystemExit("Build the mac-arm64-metal preset first")
    info = {
        "CFBundleExecutable": "dead_or_alive_4",
        "CFBundleIdentifier": "org.cubicrt.doa4",
        "CFBundleName": "Dead or Alive 4",
        "CFBundleDisplayName": "Dead or Alive 4",
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": "0.4.48",
        "CFBundleVersion": "1",
        "LSApplicationCategoryType": "public.app-category.games",
        "LSSupportsGameMode": True,
        "GCSupportsGameMode": True,
        "NSHighResolutionCapable": True,
    }
    with (bundle / "Contents" / "Info.plist").open("wb") as f:
        plistlib.dump(info, f)
    subprocess.run(["/usr/bin/codesign", "--force", "--deep", "--sign", "-", str(bundle)], check=True)
    subprocess.run(["/usr/bin/codesign", "--verify", "--deep", "--strict", str(bundle)], check=True)

if __name__ == "__main__":
    main()
