#!/usr/bin/env python3
"""Client for testagent.exe on the Pi (platform/raspi/src/apps/testagent).

One command per TCP connection: info, shutdown, restart, and once per SD card
pair. Used by bench.py; see docs/automation.md. Standard library only.
"""

import socket

PORT = 5710


class AgentError(Exception):
    """No agent, or it refused."""


def _exchange(address, make_line, timeout):
    try:
        with socket.create_connection((address, PORT), timeout=timeout) as s:
            s.settimeout(timeout)
            f = s.makefile("rb")
            hello = f.readline(200).decode("ascii", errors="replace").split()
            if len(hello) != 3 or hello[:2] != ["CEonPi-agent", "1"]:
                raise AgentError("%s: not a test agent (or another version)" % address)
            s.sendall(make_line(hello[2] == "paired").encode("ascii") + b"\r\n")
            reply = f.readline(200).decode("ascii", errors="replace").strip()
    except OSError as e:
        raise AgentError("%s: no test agent (%s)" % (address, e))
    if reply != "OK" and not reply.startswith("OK "):
        raise AgentError("%s: %s" % (address, reply or "no answer"))
    return reply[3:]


def command(address, key, name, timeout=5):
    """Runs info, shutdown or restart; returns the agent's text."""
    def line(paired):
        if not paired:
            raise AgentError("%s: the agent has no key yet: bench.py pair" % address)
        return "%s %s" % (key, name)
    return _exchange(address, line, timeout)


def pair(address, key, timeout=5):
    """Gives a new agent its key."""
    def line(paired):
        if paired:
            raise AgentError("%s: the agent already has a key" % address)
        return "PAIR %s" % key
    return _exchange(address, line, timeout)


def info(address, key, timeout=5):
    """uptime_ms, desktop (0/1) and build of the agent, as strings."""
    text = command(address, key, "info", timeout)
    head, _, build = text.partition(" build=")
    values = dict(item.split("=", 1) for item in head.split() if "=" in item)
    values["build"] = build
    return values
