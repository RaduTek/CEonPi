#!/usr/bin/env python3
"""Build RaspiCE for distribution: SD card archives and an SDK for every BSP.

Usage: python release.py              build everything, then fill the release folder
       python release.py --clean      the same, rebuilding everything
       python release.py --no-build   pack what was built last

Needs vmbuild.bat running in the VM (not with --no-build). The files go to
release/ of the repository, only after everything has passed. Exit code 0 =
done, 1 = failed, 2 = no answer from the VM. Standard library only. See
docs/automation.md, "Make a release".
"""

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
import zipfile
from concurrent.futures import ThreadPoolExecutor

sys.dont_write_bytecode = True      # no __pycache__ in the repo
import designs
import vmbuild

OUT = os.path.join(designs.REPO, "release")
STAGE = os.path.join(designs.REPO, "temp", "release")
FIRMWARE = "platform/raspi/files/sdboot"
KERNEL = {"raspi1": "kernel.img", "raspi2": "kernel7.img"}
# Release first: the SDKs are made from these builds
BUILDS = [(bsp, config) for config in ("Release", "Checked") for bsp in ("raspi1", "raspi2")]


# One for each CPU: Pi 1, Pi 2/3 (see vmbuild.sdk_target)
SDKS = ["SDK1", "SDK2"]


class ReleaseError(Exception):
    pass


def committed_firmware():
    """{name: git's hash} of the firmware files in the last commit"""
    text = subprocess.run(("git", "-C", designs.REPO, "ls-tree", "HEAD", FIRMWARE + "/"), check=True,
                          stdout=subprocess.PIPE, universal_newlines=True).stdout
    files = {}
    for line in text.splitlines():
        info, path = line.split("\t")
        files[os.path.basename(path)] = info.split()[2]
    del files["config.txt"]             # the build adds gpu_mem
    return files


def git_hash(path):
    with open(path, "rb") as f:
        data = f.read()
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def check_card(card, bsp, firmware):
    """Nothing private or half made may leave the house."""
    for name in (KERNEL[bsp], "config.txt", "bootcode.bin", "start.elf", "fixup.dat",
                 "LICENCE.broadcom"):
        if not os.path.isfile(os.path.join(card, name)):
            raise ReleaseError("no %s in %s" % (name, card))
    # A start.elf patched for local use must not be distributed (LICENCE.broadcom)
    for name in os.listdir(card):
        copy = os.path.join(card, name)
        if (name in firmware or name.lower().endswith((".bin", ".elf", ".dat"))) \
                and git_hash(copy) != firmware.get(name):
            raise ReleaseError("%s is not the committed firmware file" % copy)
    if has_test_agent(card):
        raise ReleaseError("the test agent is in the image of %s" % card)
    with open(os.path.join(card, "config.txt"), encoding="cp1252") as f:
        if re.search(r"^\s*decode_\w+\s*=", f.read(), re.M):
            raise ReleaseError("codec licence key in %s" % os.path.join(card, "config.txt"))


def has_test_agent(card):
    """The agent is remote control over the network. ce.bib lists the content of the image."""
    try:
        with open(os.path.join(os.path.dirname(card), "ce.bib"), encoding="cp1252",
                  errors="replace") as f:
            return any(line.split()[:1] == ["testagent.exe"] for line in f)
    except OSError:
        return False


def drop_old_lists(card):
    """makeimg does not notice a catalog item that was switched off: it would keep the old lists."""
    for name in ("ce.bib", "reginit.ini"):
        path = os.path.join(os.path.dirname(card), name)
        if os.path.isfile(path):
            os.remove(path)


def content(card):
    """{relative path: hash, "" for a folder} of everything but the kernel"""
    found = {}
    for folder, dirs, files in os.walk(card):
        for name in dirs + files:
            full = os.path.join(folder, name)
            rel = os.path.relpath(full, card)
            if rel not in KERNEL.values():
                found[rel.lower()] = git_hash(full) if name in files else ""
    return found


def check_same(card1, card2):
    """The card for every Pi has one copy of the files: only the kernels may differ."""
    a, b = content(card1), content(card2)
    differ = sorted(name for name in set(a) | set(b) if a.get(name) != b.get(name))
    if differ:
        raise ReleaseError("not the same in %s and %s: %s" % (card1, card2, ", ".join(differ)))


def pack(card, path, extra=()):
    """Zips the content of the folder, with its empty folders, and the extra files."""
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        for full in extra:
            z.write(full, os.path.basename(full))
        for folder, dirs, files in os.walk(card):
            dirs.sort()
            for name in sorted(files) + ([] if files or dirs or folder == card else [""]):
                full = os.path.join(folder, name)
                z.write(full, os.path.relpath(full, card) + ("" if name else "/"))


def sdk_msi(design, name):
    """The .msi that the SDK configuration names"""
    path = os.path.join(design.folder, "SDKs", name, name + ".sdkcfg")
    try:
        for prop in ET.parse(path).getroot().findall("Property"):
            if prop.get("NAME") == "MSI file" and prop.text:
                msi = re.sub("%pbworkspaceroot%", lambda m: design.folder, prop.text.strip(),
                             flags=re.I)
                return os.path.normpath(msi.replace("\\", os.sep))
    except (OSError, ET.ParseError) as e:
        raise ReleaseError("SDK %s: %s" % (name, e))
    raise ReleaseError("no MSI file in %s" % path)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--clean", action="store_true", help="rebuild everything")
    ap.add_argument("--no-build", action="store_true", help="pack what was built last")
    ap.add_argument("--sdk", nargs="+", default=SDKS, metavar="NAME",
                    help="folders in SDKs of the OS design (default %s)" % " ".join(SDKS))
    args = ap.parse_args()
    if args.clean and args.no_build:
        ap.error("--clean and --no-build exclude each other")

    start = time.monotonic()
    try:
        design = designs.load(designs.DEFAULT)
        msis = [sdk_msi(design, sdk) for sdk in args.sdk]
        for sdk in args.sdk:
            vmbuild.sdk_target(sdk)     # fails for an SDK that cannot work
        firmware = committed_firmware()
        if not args.no_build:
            # Ask before 25 minutes of builds, not after
            if vmbuild.worker_state() is None:
                raise vmbuild.VmError("no build worker: start utils\\vmbuild.bat in the VM")
            worker = vmbuild.read_values(os.path.join(vmbuild.JOBROOT, "worker.txt"))
            if "sdk" not in worker.get("actions", "").split(","):
                raise vmbuild.VmError("the build worker is old: restart utils\\vmbuild.bat in the VM")

            for bsp, config in BUILDS:
                print("== %s %s" % (bsp, config), flush=True)
                card = design.card(bsp, config)
                if has_test_agent(card):
                    drop_old_lists(card)
                if not vmbuild.build("full", bsp, config, clean=args.clean):
                    return 1
                check_card(card, bsp, firmware)
            for sdk in args.sdk:
                print("== SDK (%s)" % sdk, flush=True)
                if not vmbuild.build_sdk(sdk):
                    return 1

        print("== Packing", flush=True)
        os.makedirs(STAGE, exist_ok=True)
        os.makedirs(OUT, exist_ok=True)
        for msi in msis:
            if not os.path.isfile(msi):
                raise ReleaseError("no %s" % msi)
        names, cards, extras = [], [], []
        for bsp, config in BUILDS:
            card = design.card(bsp, config)
            check_card(card, bsp, firmware)
            build = os.path.basename(os.path.dirname(card))
            names.append(build + ".zip")
            cards.append(card)
            extras.append(())
        # One card for every Pi: both kernels, the firmware takes the right one
        for config in ("Release", "Checked"):
            card1, card2 = design.card("raspi1", config), design.card("raspi2", config)
            check_same(card1, card2)
            names.append("universal_%s.zip" % config)
            cards.append(card1)
            extras.append((os.path.join(card2, KERNEL["raspi2"]),))
        with ThreadPoolExecutor(len(cards)) as pool:
            list(pool.map(pack, cards, [os.path.join(STAGE, name) for name in names], extras))
        for msi in msis:
            names.append(os.path.basename(msi))
            shutil.copy2(msi, os.path.join(STAGE, names[-1]))

        for name in names:
            os.replace(os.path.join(STAGE, name), os.path.join(OUT, name))
            print("%8.1f MB  %s" % (os.path.getsize(os.path.join(OUT, name)) / 1e6, name))
        print("release: done, %d s: %s" % (time.monotonic() - start, OUT))
        return 0
    except vmbuild.VmError as e:
        print("release: %s" % e, file=sys.stderr)
        return 2
    except (ReleaseError, designs.DesignError, OSError, subprocess.CalledProcessError) as e:
        print("release: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
