"""The OS designs that the bench tools know: RaspiCE of this repository, and those
in utils/designs.conf. See docs/automation.md, "Other OS designs".
"""

import configparser
import os

REPO = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir))
CONF = os.path.join(REPO, "utils", "designs.conf")
DEFAULT = "RaspiCE"
CPU = {"raspi1": "ARMV6", "raspi2": "ARMV7"}
# The _Test ones (Test in other designs) have the test agent, which bench.py needs
CONFIGS = ("Release", "Checked", "Release_Test", "Checked_Test", "Test")


class DesignError(Exception):
    pass


class Design:
    """folder: where the .pbxml is. up_file, up_text: a file on the Pi that has
    this text once the image is up; without them the taskbar tells."""

    def __init__(self, name, pbxml):
        self.name, self.pbxml, self.folder = name, pbxml, os.path.dirname(pbxml)
        conf = configparser.ConfigParser(interpolation=None)
        conf.read(os.path.join(self.folder, "design.conf"), encoding="ascii")
        self.up_file = conf.get("up", "file", fallback="")
        self.up_text = conf.get("up", "text", fallback="")

    def card(self, bsp, config):
        """The folder with the files of the SD card"""
        return os.path.join(self.folder, "RelDir", "%s_%s_%s" % (bsp, CPU[bsp], config), "sdcard")


def load(name):
    paths = {DEFAULT: os.path.join("projects", "RaspiCE", "RaspiCE", "RaspiCE.pbxml")}
    if os.path.isfile(CONF):
        with open(CONF, encoding="ascii") as f:
            for line in f:
                key, sep, value = line.partition("=")
                if sep and not line.startswith("#"):
                    paths.setdefault(key.strip(), value.strip())
    if name not in paths:
        raise DesignError("unknown OS design %s (known: %s; others go in %s)" % (
            name, ", ".join(sorted(paths)), CONF))
    pbxml = os.path.normpath(os.path.join(REPO, paths[name].replace("\\", os.sep)))
    if not os.path.isfile(pbxml):
        raise DesignError("OS design %s: no %s" % (name, pbxml))
    return Design(name, pbxml)
