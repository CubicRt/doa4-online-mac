"""Compares the files of a release (a draft too) with the four pins of this repository: the importer's and the upscaler's, for Windows
and Linux. The game asks its own release for exactly these files, so none may be missing when it is published.

    py -3 -I tools/release_assets_check.py alpha-v<x.y.z>

It only asks GitHub, through `gh release view`, and changes nothing. One line for each pin; exit 0 when all four are there with the
size and the SHA-256 of their pin.
"""
import argparse
import json
import os
import subprocess
import sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
GITHUB = "Dwreckgg/doa4-online"
PINS = ("doa2u_importer_pin.txt", "doa2u_importer_pin_linux.txt", "doa2u_upscaler_pin.txt", "doa2u_upscaler_pin_linux.txt")


def pin_values(name):
    with open(os.path.join(REPO, name), encoding="utf-8") as f:
        return dict(line.split("=", 1) for line in f.read().split())


def problem(pin, assets):
    """None, or what is wrong with this pin's file. assets: {name: an entry of gh's list}."""
    asset = assets.get(pin["name"])
    if asset is None:
        return "is not in the release"
    if asset.get("size") != int(pin["zip_bytes"]):
        return f"has {asset.get('size')} bytes, not {pin['zip_bytes']}"
    if asset.get("digest") != "sha256:" + pin["sha256"]:
        return f"SHA-256 is {asset.get('digest') or 'not given by gh'}, not sha256:{pin['sha256']}"
    return None


def main(argv=None, run=subprocess.run):
    ap = argparse.ArgumentParser(description="Compares a release's files with the four importer and upscaler pins.")
    ap.add_argument("tag", help="alpha-v<x.y.z>")
    tag = ap.parse_args(argv).tag
    command = ["gh", "release", "view", tag, "--repo", GITHUB, "--json", "assets"]
    try:
        answer = run(command, capture_output=True, text=True, encoding="utf-8")
    except OSError as e:
        print(f"release_assets_check: gh could not be started: {e}")
        return 1
    if answer.returncode:
        print(f"release_assets_check: gh gave no answer: {answer.stderr.strip()}")
        return 1
    try:
        assets = {asset["name"]: asset for asset in json.loads(answer.stdout)["assets"]}
    except (ValueError, KeyError, TypeError) as e:
        print(f"release_assets_check: gh's answer cannot be read: {e!r}")
        return 1
    bad = 0
    for name in PINS:
        pin = pin_values(name)
        why = problem(pin, assets)
        bad += why is not None
        print(f"{pin['name']}: {why or 'ok'} ({name})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
