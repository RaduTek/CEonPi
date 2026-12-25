#!/usr/bin/env python3
"""Test bench: power cycle the Pi, boot an image and check that CE comes up.

Usage: python bench.py boot raspi2 Release      network boot, log and verdict
       python bench.py boot raspi2 Release --sd the image on the SD card
       python bench.py on | off | cycle | status    the smart plug
       python bench.py info | restart | pair        the test agent on the Pi
       python bench.py run [--timeout S] PROGRAM [ARGUMENTS]     output, exit code
       python bench.py start PROGRAM [ARGUMENTS]
       python bench.py get REMOTE [LOCAL] | put LOCAL REMOTE | screenshot [FILE]
       python bench.py keys ctrl+esc ... | type TEXT | mouse click X Y

"boot" serves the image (netboot.py), captures the UART and writes everything
to temp/runs/<time>-<bsp>-<config>/: uart.log (seconds since power on in front
of each line), run.log, result.json. Exit code 0 = passed, 1 = failed, 2 = the
bench itself did not work. The Pi stays on afterwards.

Switching off is a plain power cut. When a Pi answers ping, boot, off and cycle
first shut CE down through the test agent and wait for the halt in the UART
log; without that they refuse. --force cuts the power anyway (hung system).

Needs pyserial and aioesphomeapi, and the settings file utils/bench.conf (not in
git: it holds private data; copy bench.conf.example).
See docs/automation.md.
"""

import argparse
import asyncio
import configparser
import json
import os
import re
import subprocess
import sys
import threading
import time

sys.dont_write_bytecode = True      # no __pycache__ in the repo
import agent
import netboot

REPO = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                     os.pardir))
PLUG_TIMEOUT_S = 15
HALT_TIMEOUT_S = 60
HALT_LINE = b"OEMPowerOff: halt"     # power.c; the reset cuts the rest off
FORCE_HELP = "cut the power even if a Pi still answers ping"


class BenchError(Exception):
    """The bench does not work (nothing is known about the image)."""


# ---------------------------------------------------------------------- plug

class Plug:
    def __init__(self, config):
        self.host = setting(config, "plug", "host")
        self.switch = setting(config, "plug", "switch")
        self.key = setting(config, "plug", "key")

    async def _run(self, turn_on):
        from aioesphomeapi import APIClient, SwitchInfo
        client = APIClient(self.host, 6053, None, noise_psk=self.key)
        await client.connect(login=True)
        try:
            entities, _ = await client.list_entities_services()
            keys = [e.key for e in entities
                    if isinstance(e, SwitchInfo) and e.object_id == self.switch]
            if len(keys) != 1:
                raise BenchError("the plug has no switch %r" % self.switch)
            states = asyncio.Queue()
            client.subscribe_states(
                lambda s: states.put_nowait(s.state) if s.key == keys[0] else None)
            state = await states.get()
            if turn_on is not None and state != turn_on:
                client.switch_command(keys[0], turn_on)
                while state != turn_on:     # until the plug confirms it
                    state = await states.get()
            return state
        finally:
            await client.disconnect()

    def _call(self, turn_on):
        try:
            return asyncio.run(asyncio.wait_for(self._run(turn_on), PLUG_TIMEOUT_S))
        except BenchError:
            raise
        except Exception as e:
            raise BenchError("smart plug: %s" % (str(e) or type(e).__name__))

    def is_on(self):
        return self._call(None)

    def set(self, on):
        self._call(on)


def pis_up(config):
    """The addresses in pi_addresses that answer ping."""
    addresses = setting(config, "netboot", "pi_addresses").replace(",", " ").split()
    # Twice: one reply can get lost
    return [a for a in addresses if ping(a) or ping(a)]


def the_pi(config):
    up = pis_up(config)
    if len(up) != 1:
        raise BenchError("%s of the Pis in pi_addresses answer ping" %
                         ("none" if not up else "several"))
    return up[0]


def open_port(config):
    import serial
    try:
        return serial.Serial(setting(config, "serial", "port"),
                             number(config, "serial", "baud"), timeout=0.1)
    except serial.SerialException as e:
        raise BenchError("serial port (is serlog.py or a terminal open?): %s" % e)


def shut_down(config, plug, port, force, log):
    """Returns when the power may be cut; raises BenchError if it may not."""
    if force or not plug.is_on():
        return
    up = pis_up(config)
    if not up:
        return          # halted, or a CE without network: cannot tell
    if len(up) > 1:
        raise BenchError("several Pis answer ping (%s): which one is on the plug?"
                         % ", ".join(up))
    try:
        port.reset_input_buffer()
        agent.command(up[0], setting(config, "agent", "key"), "shutdown")
    except agent.AgentError as e:
        raise BenchError("CE is running and cannot be shut down from here (%s). Shut it "
                         "down first, or use --force to cut the power anyway" % e)
    log("shutting CE down on %s" % up[0])
    received = b""
    end = time.monotonic() + HALT_TIMEOUT_S
    while HALT_LINE not in received:
        if time.monotonic() > end:
            raise BenchError("no \"%s\" on the UART after %d s, the power stays on"
                             % (HALT_LINE.decode(), HALT_TIMEOUT_S))
        received = received[-200:] + port.read(4096)
    # Nothing may answer now: a second Pi or a CE that is still running would
    time.sleep(3)
    if ping(up[0]):
        raise BenchError("%s answers ping after the halt, the power stays on" % up[0])
    log("CE has halted")


# ------------------------------------------------------------------ verdict

class BootCheck:
    """Follows the UART log of one boot. feed() every line, then verdict()."""

    CRASH = re.compile(r"Data Abort|Prefetch Abort|Undefined Instruction|"
                       r"Unhandled exception|Exception 0x[0-9a-f]+", re.I)
    ERROR = re.compile(r"\*\*\*(ERROR|FAILED)\*\*\*", re.I)
    USB = re.compile(r"DWCHCI: root port enabled, HPRT0=0x([0-9a-f]{8})", re.I)
    STAGES = (("kernel", re.compile(r"OEMInit\+\+")),
              ("display", re.compile(r"vc4disp: mode ")))

    def __init__(self, want_ping):
        self.times = {}         # stage -> seconds since power on
        self.want = ["kernel", "display", "usb"] + (["ping"] if want_ping else [])
        self.crash = None
        self.errors = []
        self.usb_speed = None
        self.last_line = ""
        self.restarts = 0

    def feed(self, t, line):
        if line.strip():
            self.last_line = line.strip()
        for stage, pattern in self.STAGES:
            if pattern.search(line):
                if stage == "kernel" and stage in self.times:
                    self.restarts += 1
                self.times.setdefault(stage, t)
        m = self.USB.search(line)
        if m:
            # Bits 17-18: 0 high, 1 full, 2 low speed. The on-board hub is high.
            self.usb_speed = ("high", "full", "low", "?")[(int(m.group(1), 16) >> 17) & 3]
            if self.usb_speed == "high":
                self.times.setdefault("usb", t)
        if self.crash is None and self.CRASH.search(line):
            self.crash = line.strip()
        if self.ERROR.search(line):
            self.errors.append(line.strip())

    def missing(self):
        out = [s for s in self.want if s not in self.times]
        # The Ethernet chip is a USB device, so an answer to ping proves USB
        # too. Images from before 2026-12-25 do not log the root port in Release.
        if "usb" in out and self.usb_speed is None and "ping" in self.times:
            out.remove("usb")
        return out

    def problems(self):
        out = []
        if self.crash:
            out.append("crash: " + self.crash)
        if self.restarts:
            out.append("the kernel started %d times" % (self.restarts + 1))
        for stage in self.missing():
            text = "no " + stage
            if stage == "usb" and self.usb_speed:
                text += " (hub came up at %s speed)" % self.usb_speed
            out.append(text)
        return out


# --------------------------------------------------------------------- boot

def ping(address):
    if os.name == "nt":
        cmd = ["ping", "-n", "1", "-w", "1000", address]
    else:
        cmd = ["ping", "-c", "1", "-W", "1", address]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    # Windows also returns 0 for "destination host unreachable"
    return r.returncode == 0 and b"ttl=" in r.stdout.lower()


class Run:
    def __init__(self, folder):
        self.folder = folder
        os.makedirs(folder)
        self.uart = open(os.path.join(folder, "uart.log"), "w", encoding="ascii")
        self.runlog = open(os.path.join(folder, "run.log"), "w", encoding="ascii",
                           errors="backslashreplace")
        self.lock = threading.Lock()
        self.zero = time.monotonic()

    def now(self):
        return time.monotonic() - self.zero

    def log(self, text):
        with self.lock:
            line = "[%8.2f] %s" % (self.now(), text)
            print(line, flush=True)
            self.runlog.write(line + "\n")
            self.runlog.flush()

    def uart_line(self, t, line):
        self.uart.write("[%8.2f] %s\n" % (t, line))
        self.uart.flush()


def boot(args, config):
    root = os.path.join(netboot.RELDIR, "%s_%s_%s" % (
        args.bsp, netboot.CPU[args.bsp], args.config), "sdcard")
    if not args.sd and not os.path.isfile(os.path.join(root, "start.elf")):
        raise BenchError("no start.elf in %s (was the image made?)" % root)
    options = args.cmdline or ""
    if args.reset_registry:
        options = (options + " ce.resetreg=" + args.reset_registry).strip()
    if options and args.sd:
        raise BenchError("with --sd the options come from cmdline.txt on the card")
    plug = Plug(config)
    off_seconds = number(config, "plug", "off_seconds")
    window = args.window or number(config, "netboot", "window")

    # Everything that can fail on the PC comes before the power is touched.
    with open_port(config) as port:
        run = Run(os.path.join(REPO, "temp", "runs", "%s-%s-%s%s" % (
            time.strftime("%Y%m%d-%H%M%S"), args.bsp, args.config,
            "-sd" if args.sd else "")))
        if not args.sd:
            netboot.log = run.log
            ip = config.get("netboot", "ip", fallback="") or netboot.default_ip()
            store = netboot.FileStore(root)
            if options:
                store.extra["cmdline.txt"] = options.encode("ascii") + b"\n"
                run.log("cmdline.txt: " + options)
            store.preload()
            try:
                netboot.tftp_loop(store, ip, window=window)
                netboot.dhcp_loop(ip)
            except OSError as e:
                raise BenchError("UDP port 67 or 69 (is netboot.py running?): %s" % e)
            run.log("serving %s" % store.root)

        shut_down(config, plug, port, args.force, run.log)
        if plug.is_on():
            run.log("power off")
            plug.set(False)
        run.log("waiting %d s" % off_seconds)
        time.sleep(off_seconds)
        port.reset_input_buffer()
        run.zero = time.monotonic()
        plug.set(True)
        run.log("power on")

        check = BootCheck(want_ping=not args.sd)
        follow(run, port, check, args)

    problems = check.problems()
    result = {
        "passed": not problems,
        "problems": problems,
        "errors_in_log": check.errors,
        "stage_seconds": {k: round(v, 2) for k, v in check.times.items()},
        "last_uart_line": check.last_line,
        "bsp": args.bsp, "config": args.config,
        "boot": "sd" if args.sd else "network",
    }
    with open(os.path.join(run.folder, "result.json"), "w", encoding="ascii") as f:
        json.dump(result, f, indent=2)
    for line in check.errors:
        run.log("error line in the log: " + line)
    for p in problems:
        run.log("PROBLEM: " + p)
    if problems:
        run.log("last UART line: " + (check.last_line or "(nothing received)"))
    run.log("%s, stages %s" % ("FAILED" if problems else "PASSED",
                               result["stage_seconds"]))
    run.log("files in %s" % run.folder)
    return 1 if problems else 0


def follow(run, port, check, args):
    """Reads the UART until all stages are there (plus --settle), a crash, or
    the timeout."""
    pending = b""
    last_rx = time.monotonic()
    end = None                  # when to stop, once that is known
    pinger = None

    def ping_loop():
        while end is None and "ping" not in check.times:
            client = netboot.last_client
            # CE is up to answering only after the display driver has loaded
            if client and "display" in check.times and ping(client):
                check.times["ping"] = run.now()
                run.log("%s answers ping" % client)
            else:
                time.sleep(1)

    if "ping" in check.want:
        pinger = threading.Thread(target=ping_loop, daemon=True)
        pinger.start()

    def line_done(raw):
        line = raw.rstrip(b"\r").decode("ascii", errors="backslashreplace")
        t = run.now()
        run.uart_line(t, line)
        before = set(check.times)
        check.feed(t, line)
        for stage in sorted(set(check.times) - before - {"ping"}):
            run.log("stage: " + stage)

    while True:
        data = port.read(4096)
        now = time.monotonic()
        if data:
            pending += data
            last_rx = now
            while b"\n" in pending:
                raw, pending = pending.split(b"\n", 1)
                line_done(raw)
        elif pending and now - last_rx > 1.0:
            line_done(pending)
            pending = b""

        if end is None:
            if check.crash:
                run.log("crash seen, capturing 5 s more")
                end = now + 5
            elif not check.missing():
                run.log("all stages reached, watching %d s more" % args.settle)
                end = now + args.settle
            elif run.now() > args.timeout:
                run.log("timeout after %d s" % args.timeout)
                end = now
        if end is not None and now >= end:
            if pending:
                line_done(pending)
            return


# --------------------------------------------------------------------- main

def setting(config, section, name):
    value = config.get(section, name, fallback="").strip()
    if not value:
        raise BenchError("%s: [%s] %s is missing" % (netboot.CONF, section, name))
    return value


def number(config, section, name):
    value = setting(config, section, name)
    if not value.isdigit():
        raise BenchError("%s: [%s] %s must be a number" % (netboot.CONF, section, name))
    return int(value)


def load_config():
    if not os.path.isfile(netboot.CONF):
        raise BenchError("no %s (copy bench.conf.example)" % netboot.CONF)
    try:
        return netboot.read_conf()
    except (configparser.Error, ValueError) as e:
        raise BenchError("%s: %s" % (netboot.CONF, e))


def agent_command(args, config):
    """The commands that need only the test agent. Returns the exit code."""
    pi = the_pi(config), setting(config, "agent", "key")
    if args.command == "pair":
        print(agent.pair(*pi))
    elif args.command == "run":
        r = agent.run(*pi, program_line(args.program), args.timeout)
        sys.stdout.write(r.out)
        sys.stdout.flush()
        sys.stderr.write(r.err)
        print("[%s after %.1f s]" % ("TIMEOUT, ended" if r.timeout else "exit code %d" % r.exit,
                                     r.ms / 1000), file=sys.stderr)
        return 1 if r.timeout or r.exit else 0
    elif args.command == "start":
        print(agent.start(*pi, program_line(args.program)))
    elif args.command == "get":
        local = args.local or args.remote.replace("/", "\\").rsplit("\\", 1)[-1]
        data = agent.get(*pi, args.remote)
        agent.save(local, data)
        print("%s: %d bytes" % (local, len(data)))
    elif args.command == "put":
        with open(args.local, "rb") as f:
            data = f.read()
        print("%d bytes written" % agent.put(*pi, data, args.remote))
    elif args.command == "screenshot":
        path = args.file
        if not path:
            folder = os.path.join(REPO, "temp", "screenshots")
            os.makedirs(folder, exist_ok=True)
            path = os.path.join(folder, time.strftime("%Y%m%d-%H%M%S.png"))
        agent.save(path, agent.screenshot(*pi))
        print(path)
    elif args.command == "keys":
        agent.keys(*pi, [agent.parse_chord(chord) for chord in args.chords])
    elif args.command == "type":
        agent.keys(*pi, agent.text_chords(args.text))
    elif args.command == "mouse":
        agent.mouse(*pi, args.action, args.x, args.y)
    else:
        print(agent.command(*pi, args.command))
    return 0


def program_line(words):
    if not words:
        raise BenchError("no program given")
    return subprocess.list2cmdline(words)


def add_agent_parsers(sub):
    for name in ("info", "restart", "pair"):
        sub.add_parser(name)
    p = sub.add_parser("run", help="run a program on the Pi and show its output")
    p.add_argument("--timeout", type=int, default=60,
                   help="seconds until the program is ended (default 60)")
    p.add_argument("program", nargs=argparse.REMAINDER)
    p = sub.add_parser("start", help="start a program on the Pi, do not wait")
    p.add_argument("program", nargs=argparse.REMAINDER)
    p = sub.add_parser("get", help="copy a file from the Pi")
    p.add_argument("remote")
    p.add_argument("local", nargs="?")
    p = sub.add_parser("put", help="copy a file to the Pi")
    p.add_argument("local")
    p.add_argument("remote", help="full path with the file name")
    p = sub.add_parser("screenshot", help="save the desktop as a PNG (default: temp/screenshots)")
    p.add_argument("file", nargs="?")
    p = sub.add_parser("keys", help="press keys, such as: ctrl+esc r enter")
    p.add_argument("chords", nargs="+")
    p = sub.add_parser("type", help="type a text (US keyboard layout)")
    p.add_argument("text")
    p = sub.add_parser("mouse")
    p.add_argument("action", choices=("move", "click", "double", "right", "down", "up"))
    p.add_argument("x", type=int)
    p.add_argument("y", type=int)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="command", required=True)
    add_agent_parsers(sub)
    agent_commands = set(sub.choices)
    for name in ("on", "off", "cycle", "status"):
        p = sub.add_parser(name)
        if name in ("off", "cycle"):
            p.add_argument("--force", action="store_true", help=FORCE_HELP)
    b = sub.add_parser("boot")
    b.add_argument("bsp", choices=("raspi1", "raspi2"))
    b.add_argument("config", choices=("Release", "Checked", "Debug"))
    b.add_argument("--force", action="store_true", help=FORCE_HELP)
    b.add_argument("--sd", action="store_true",
                   help="do not serve the image, the Pi boots from its SD card")
    b.add_argument("--reset-registry", nargs="?", const="system", choices=("system", "all"),
                   help="start with the image's registry: the system part, or all, which also "
                        "deletes the user profile folders")
    b.add_argument("--cmdline", help="options for cmdline.txt at this boot")
    b.add_argument("--window", type=int, choices=range(1, 17), metavar="N",
                   help="TFTP blocks sent ahead (default: bench.conf)")
    b.add_argument("--timeout", type=int, default=180,
                   help="seconds from power on until CE must be up (default 180)")
    b.add_argument("--settle", type=int, default=10,
                   help="seconds to keep watching after that (default 10)")
    args = ap.parse_args()

    try:
        config = load_config()
        if args.command == "boot":
            return boot(args, config)
        if args.command in agent_commands:
            return agent_command(args, config)
        plug = Plug(config)
        if args.command == "status":
            print("on" if plug.is_on() else "off")
        elif args.command in ("off", "cycle"):
            off_seconds = number(config, "plug", "off_seconds")
            with open_port(config) as port:
                shut_down(config, plug, port, args.force, print)
                plug.set(False)
            if args.command == "cycle":
                time.sleep(off_seconds)
                plug.set(True)
        else:
            plug.set(True)
        return 0
    except (BenchError, agent.AgentError, OSError) as e:
        print("bench: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
