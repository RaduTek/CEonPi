#!/usr/bin/env python3
"""Network boot server for the Raspberry Pi test board (docs/automation.md).

Usage: python netboot.py raspi2 Release [--window 4]
       python netboot.py --root PATH [--ip 192.168.1.10]

Serves <RelDir>/<bsp>_<cpu>_<config>/sdcard over TFTP and answers the Pi
boot code's DHCP request as a proxy DHCP server: the normal DHCP server
(router) still hands out the IP address, this one only says "boot from me".
It answers nobody but Raspberry Pis that ask to network boot, so it is safe
next to the router. The Pi needs an SD card with bootcode.bin but without
start.elf.

Standard library only; Windows and Linux (Linux: needs root for ports 67/69).
Defaults for --ip and --window come from [netboot] in bench.conf, if there is one.
Needs inbound UDP 67 and 69 open in the firewall. Ctrl+C stops.
"""

import argparse
import configparser
import os
import re
import socket
import struct
import sys
import threading
import time

sys.dont_write_bytecode = True      # no __pycache__ in the repo
import designs

CONF = os.path.join(os.path.dirname(os.path.abspath(__file__)), "bench.conf")

# MAC prefixes of the Raspberry Pi Foundation / Raspberry Pi Trading.
PI_OUIS = ("b8:27:eb", "dc:a6:32", "e4:5f:01", "28:cd:c1", "d8:3a:dd", "2c:cf:67")

DHCP_MAGIC = b"\x63\x82\x53\x63"
# PXE vendor options, the byte string from the Raspberry Pi documentation:
# discovery control 3, menu prompt "PXE", boot menu entry "Raspberry Pi Boot".
PXE_VENDOR_OPTIONS = (b"\x06\x01\x03" b"\x0a\x04\x00PXE"
                      b"\x09\x14\x00\x00\x11Raspberry Pi Boot" b"\xff")

TFTP_RRQ, TFTP_DATA, TFTP_ACK, TFTP_ERROR, TFTP_OACK = 1, 3, 4, 5, 6
TFTP_RETRY_S = 1.0
TFTP_RETRIES = 8

g_print_lock = threading.Lock()
g_start = time.monotonic()
last_client = None      # address of the last TFTP client (bench.py)


def log(text):
    with g_print_lock:
        print("[%8.2f] %s" % (time.monotonic() - g_start, text), flush=True)


# ---------------------------------------------------------------- DHCP proxy

def parse_dhcp(pkt):
    """Returns (mac, options dict) of a DHCP client request, or None."""
    if len(pkt) < 240 or pkt[0] != 1 or pkt[236:240] != DHCP_MAGIC:
        return None
    options = {}
    i = 240
    while i < len(pkt) and pkt[i] != 255:
        if pkt[i] == 0:
            i += 1
            continue
        if i + 1 >= len(pkt):
            break
        n = pkt[i + 1]
        options[pkt[i]] = pkt[i + 2:i + 2 + n]
        i += 2 + n
    return ":".join("%02x" % b for b in pkt[28:34]), options


def build_offer(request, options, server_ip):
    """Proxy DHCP reply: no IP address for the client, only the boot server."""
    ip = socket.inet_aton(server_ip)

    def opt(code, data):
        return bytes((code, len(data))) + data

    # DISCOVER gets an OFFER, REQUEST gets an ACK.
    reply_type = 2 if options[53] == b"\x01" else 5
    head = struct.pack("!BBBB4sHH4s4s4s4s16s64s128s",
                       2, 1, 6, 0, request[4:8], 0, 0x8000,
                       b"\0" * 4, b"\0" * 4, ip, b"\0" * 4,
                       request[28:44], b"", b"")
    pkt = (head + DHCP_MAGIC + opt(53, bytes((reply_type,))) + opt(54, ip) +
           opt(60, b"PXEClient"))
    if 97 in options:
        pkt += opt(97, options[97])
    pkt += opt(43, PXE_VENDOR_OPTIONS) + b"\xff"
    return pkt.ljust(300, b"\0")


def dhcp_reply_for(pkt, server_ip):
    """Returns the reply to send, or None. Logs what a Pi asked for."""
    parsed = parse_dhcp(pkt)
    if parsed is None:
        return None
    mac, options = parsed
    if not mac.startswith(PI_OUIS):
        return None
    vendor = options.get(60, b"")
    kind = options.get(53, b"")
    if not vendor.startswith(b"PXEClient"):
        # Windows CE itself, or another OS on a Pi: the router's business.
        log("DHCP: %s asks for an address, vendor class %r: not a network "
            "boot, ignored" % (mac, vendor.decode("ascii", "replace")))
        return None
    if kind not in (b"\x01", b"\x03"):
        return None
    if kind == b"\x03" and options.get(54, b"") not in (b"", socket.inet_aton(server_ip)):
        return None         # a REQUEST meant for the router
    log("DHCP: %s wants to network boot, answering" % mac)
    return build_offer(pkt, options, server_ip)


def dhcp_loop(server_ip):
    # Windows delivers broadcasts to a socket bound to one address, Linux only
    # to one bound to any address. Replies must leave through the right
    # interface, which the bound address selects.
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    tx.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    if os.name == "nt":
        tx.bind((server_ip, 67))
        rx = tx
    else:
        tx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        rx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        rx.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        rx.bind(("", 67))
        tx.bind((server_ip, 67))

    def run():
        while True:
            try:
                pkt, _ = rx.recvfrom(2048)
                reply = dhcp_reply_for(pkt, server_ip)
                if reply is not None:
                    tx.sendto(reply, ("255.255.255.255", 68))
            except ConnectionResetError:
                pass        # Windows: ICMP "port unreachable" for a reply
            except Exception as e:
                log("DHCP: error: %r" % e)
    threading.Thread(target=run, daemon=True).start()


# ---------------------------------------------------------------------- TFTP

class FileStore:
    """Files under one folder, held in memory (the folder is on a slow share,
    and an open file would make mksdcard.ps1 fail)."""

    def __init__(self, root):
        self.root = os.path.realpath(root)
        self.cache = {}
        self.extra = {}         # files that are not in the folder: name -> bytes
        self.lock = threading.Lock()

    def resolve(self, name):
        # The boot code first asks for <serial number>/start.elf. The prefix is
        # dropped: every board gets the same folder.
        name = re.sub(r"^[0-9a-fA-F]{8}/", "", name.replace("\\", "/").lstrip("/"))
        if name in self.extra:
            return name
        path = os.path.realpath(os.path.join(self.root, name))
        if not path.startswith(self.root + os.sep) or not os.path.isfile(path):
            return None
        return path

    def read(self, path):
        if path in self.extra:
            return self.extra[path]
        with self.lock:
            st = os.stat(path)
            key = (st.st_mtime_ns, st.st_size)
            hit = self.cache.get(path)
            if hit is None or hit[0] != key:
                with open(path, "rb") as f:
                    data = f.read()
                if len(data) != st.st_size:
                    raise OSError("file changed while reading (build running?)")
                hit = self.cache[path] = (key, data)
            return hit[1]

    def add_config(self, lines):
        """Serves the folder's config.txt with these lines at its end."""
        path = self.resolve("config.txt")
        text = self.read(path) if path else b""
        self.extra["config.txt"] = text.rstrip() + b"".join(
            b"\r\n" + s.encode("ascii") for s in ["", "[all]"] + lines) + b"\r\n"

    def preload(self):
        for name in sorted(os.listdir(self.root)):
            path = os.path.join(self.root, name)
            if os.path.isfile(path):
                self.read(os.path.realpath(path))


def parse_rrq(pkt):
    """Returns (file name, options dict) or None."""
    if len(pkt) < 4 or struct.unpack("!H", pkt[:2])[0] != TFTP_RRQ:
        return None
    parts = pkt[2:].split(b"\0")
    if len(parts) < 3:
        return None
    text = [p.decode("ascii", "replace") for p in parts[:-1]]
    return text[0], dict(zip((k.lower() for k in text[2::2]), text[3::2]))


def tftp_error(code, text):
    return struct.pack("!HH", TFTP_ERROR, code) + text.encode("ascii") + b"\0"


def tftp_exchange(sock, client, pkt, block):
    """Sends pkt until block is acknowledged. Returns None, or why it failed."""
    for _ in range(TFTP_RETRIES):
        sock.sendto(pkt, client)
        deadline = time.monotonic() + TFTP_RETRY_S
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                break
            sock.settimeout(left)
            try:
                answer, sender = sock.recvfrom(2048)
            except socket.timeout:
                break
            except ConnectionResetError:
                return "client closed the port"
            if sender != client or len(answer) < 4:
                continue
            op, value = struct.unpack("!HH", answer[:4])
            if op == TFTP_ERROR:
                return "stopped by the client"
            if op == TFTP_ACK and value == block:
                return None
            # Anything else is an old duplicate ACK: keep waiting.
    return "timeout"


def tftp_send_blocks(sock, client, name, data, blksize, window):
    """Sends the data blocks. Returns None, or why it failed.

    Up to 'window' blocks are sent before the first is acknowledged. Plain TFTP
    is window 1; the Pi's boot code takes 2 ms per block and cannot negotiate a
    window, but more blocks can wait in its Ethernet chip. After a lost block
    the rest of the file goes one block at a time.
    """
    total = len(data) // blksize + 1    # the last block is always short
    base = 1                            # first block not acknowledged
    sent = 0                            # last block sent
    tries = 0
    shown = time.monotonic()
    deadline = shown + TFTP_RETRY_S
    while base <= total:
        while sent < min(base + window - 1, total):
            sent += 1
            sock.sendto(struct.pack("!HH", TFTP_DATA, sent & 0xFFFF) +
                        data[(sent - 1) * blksize:sent * blksize], client)
        now = time.monotonic()
        if now >= deadline:
            tries += 1
            if tries >= TFTP_RETRIES:
                return "timeout at block %d of %d" % (base, total)
            if window > 1:
                log("TFTP: %s: block %d lost, sending one at a time" % (name, base))
            window = 1
            sent = base - 1
            deadline = now + TFTP_RETRY_S
            continue
        if now - shown >= 5:
            shown = now
            log("TFTP: %s: %d%%" % (name, 100 * base // total))
        sock.settimeout(deadline - now)
        try:
            answer, sender = sock.recvfrom(2048)
        except socket.timeout:
            continue
        except ConnectionResetError:
            return "client closed the port at block %d of %d" % (base, total)
        if sender != client or len(answer) < 4:
            continue
        op, value = struct.unpack("!HH", answer[:4])
        if op == TFTP_ERROR:
            if base == 1:
                return "size query (%d bytes)" % len(data)
            return "stopped by the client at block %d of %d" % (base, total)
        ahead = (value - base) & 0xFFFF
        if op == TFTP_ACK and ahead <= sent - base:     # not an old duplicate
            base += ahead + 1
            tries = 0
            deadline = time.monotonic() + TFTP_RETRY_S
    return None


def tftp_send_file(store, server_ip, client, name, options, window=1):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((server_ip, 0))
        path = store.resolve(name)
        if path is None:
            log("TFTP: %s: not found" % name)
            sock.sendto(tftp_error(1, "File not found"), client)
            return
        try:
            data = store.read(path)
        except OSError as e:
            log("TFTP: %s: %s" % (name, e))
            sock.sendto(tftp_error(0, "Read error"), client)
            return

        blksize = 512
        accepted = []
        if options.get("blksize", "").isdigit() and int(options["blksize"]) >= 8:
            blksize = min(int(options["blksize"]), 1468)    # no IP fragments
            accepted += ["blksize", str(blksize)]
        if "tsize" in options:
            accepted += ["tsize", str(len(data))]

        start = time.monotonic()
        if accepted:
            oack = struct.pack("!H", TFTP_OACK) + b"".join(
                s.encode("ascii") + b"\0" for s in accepted)
            why = tftp_exchange(sock, client, oack, 0)
            if why == "stopped by the client":
                log("TFTP: %s: size query (%d bytes)" % (name, len(data)))
                return
            if why:
                log("TFTP: %s: %s at the start" % (name, why))
                return

        why = tftp_send_blocks(sock, client, name, data, blksize, window)
        if why:
            log("TFTP: %s: %s" % (name, why))
            return
        took = max(time.monotonic() - start, 0.001)
        log("TFTP: %s: sent %d bytes in %.1f s (%.2f MB/s)"
            % (name, len(data), took, len(data) / took / 1e6))


def tftp_loop(store, server_ip, port=69, window=1):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((server_ip, port))
    active = set()

    def serve(client, name, options):
        try:
            tftp_send_file(store, server_ip, client, name, options, window)
        except Exception as e:
            log("TFTP: %s: error: %r" % (name, e))
        finally:
            active.discard((client, name))

    def run():
        global last_client
        while True:
            try:
                pkt, client = sock.recvfrom(2048)
            except ConnectionResetError:
                continue
            request = parse_rrq(pkt)
            # A repeated request while its transfer runs is a retransmission.
            if request is None or (client, request[0]) in active:
                continue
            active.add((client, request[0]))
            last_client = client[0]
            threading.Thread(target=serve, args=(client,) + request,
                             daemon=True).start()
    threading.Thread(target=run, daemon=True).start()


# ---------------------------------------------------------------------- main

def default_ip():
    """Address of the interface with the default route (sends nothing)."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect(("192.0.2.1", 9))
        return s.getsockname()[0]


def read_conf():
    """utils/bench.conf (see bench.conf.example); empty if there is no file."""
    conf = configparser.ConfigParser(interpolation=None)
    conf.read(CONF, encoding="utf-8-sig")
    return conf


def main():
    try:
        conf = read_conf()
        conf_ip = conf.get("netboot", "ip", fallback="")
        conf_window = conf.getint("netboot", "window", fallback=1)
    except (configparser.Error, ValueError) as e:
        sys.exit("netboot: %s: %s" % (CONF, e))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("bsp", nargs="?", choices=sorted(designs.CPU), default="raspi2")
    ap.add_argument("config", nargs="?", default="Release",
                    choices=designs.CONFIGS)
    ap.add_argument("--design", default=designs.DEFAULT, help="OS design (default %(default)s)")
    ap.add_argument("--root", help="folder to serve instead of the build's sdcard folder")
    ap.add_argument("--ip", help="address of this PC on the Pi's network")
    ap.add_argument("--window", type=int, default=conf_window, choices=range(1, 17), metavar="N",
                    help="send up to N blocks ahead (1-16, 1 = standard TFTP; default here %(default)s)")
    ap.add_argument("--cmdline", help="text to serve as cmdline.txt")
    ap.add_argument("--config", dest="config_lines", action="append", metavar="LINE",
                    help="one more line for config.txt, such as display_hdmi_rotate=1; repeatable")
    args = ap.parse_args()
    if not 1 <= args.window <= 16:
        sys.exit("netboot: window must be 1 to 16")

    try:
        root = args.root or designs.load(args.design).card(args.bsp, args.config)
    except designs.DesignError as e:
        sys.exit("netboot: %s" % e)
    if not os.path.isfile(os.path.join(root, "start.elf")):
        sys.exit("netboot: no start.elf in %s (was the image made?)" % root)
    ip = args.ip or conf_ip or default_ip()

    store = FileStore(root)
    if args.cmdline:
        store.extra["cmdline.txt"] = args.cmdline.encode("ascii") + b"\n"
    if args.config_lines:
        store.add_config(args.config_lines)
    log("serving %s" % store.root)
    for name in ("kernel.img", "kernel7.img"):
        path = os.path.join(root, name)
        if os.path.isfile(path):
            st = os.stat(path)
            log("%s: %d bytes, built %s" % (name, st.st_size, time.strftime(
                "%Y-%m-%d %H:%M:%S", time.localtime(st.st_mtime))))
    store.preload()
    try:
        tftp_loop(store, ip, window=args.window)
        dhcp_loop(ip)
    except OSError as e:
        sys.exit("netboot: cannot open UDP port 67 or 69 on %s: %s" % (ip, e))
    log("ready on %s, power on the Pi (Ctrl+C stops)" % ip)
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        log("stopped")


if __name__ == "__main__":
    main()
