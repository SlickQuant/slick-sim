#!/usr/bin/env python3
"""Command client for slick-sim's CLI port (the top-level "cli" config block).

Runs the command on the command line, or with none, reads commands from a prompt.

    tools/slick_sim_cli.py --port 17400 targets
    tools/slick_sim_cli.py --port 17400 feeds
    tools/slick_sim_cli.py --port 17400 version
    tools/slick_sim_cli.py --port 17400 cme reject-logon on FIRM9:BAD
    tools/slick_sim_cli.py --port 17400 ice reject-new-orders off GW1 GW2
    tools/slick_sim_cli.py --port 17400 cme rejects
    tools/slick_sim_cli.py --port 17400 sim log-level debug
    tools/slick_sim_cli.py --port 17400 sim shutdown
    tools/slick_sim_cli.py --port 17400 replay
    tools/slick_sim_cli.py --port 17400 replay 0
    tools/slick_sim_cli.py --port 17400 pcap/cme/CME replay 10
    tools/slick_sim_cli.py --port 17400 pcap/cme status
    tools/slick_sim_cli.py --port 17400 watch
    tools/slick_sim_cli.py --port 17400

A target is `sim`, a venue's config key (`cme` is every segment) or a path under it
(`cme/<segment>`, `ice/<silo>`, `ice/<silo>/bgw0`); `targets` lists them. The pcap
feeds are under `pcap` (`pcap/cme/<feed>`), and a bare `replay`, `status` or `watch` goes
to all of them. `replay` takes a speed, replacing the one configured for the feeds it starts:
`replay 0` is unpaced, `replay 10` is 10 times faster than the capture. Without one, each feed uses
its configured speed. A sim built before this change ignores the speed. `watch` prints the status, then each change, until Ctrl+C. `feeds` lists
the enabled market-data feeds, live and pcap. `version` gives slick-sim's version. Neither
takes a target. IDs are FIRM:SESSION for CME and the gateway ID for ICE, one request each.
Exits 1 if any reply failed. A `watch` ends with Ctrl+C and exits 0. Ctrl+C cutting anything
else short exits 130.

The wire format is in slick-sim's docs/cli.md (common/control_messages.hpp).
"""
import argparse
import shlex
import socket
import struct
import sys

REQUEST = struct.Struct("<HBIBB32s64s")   # length, type, request id, command, flag, target, arg
REPLY = struct.Struct("<HBIB")            # length, type, request id, status; then the text
CLI_REQUEST, CLI_REPLY = 3, 4
(TARGETS, LOG_LEVEL, SHUTDOWN, REJECT_LOGON, REJECT_NEW_ORDERS, REJECTS, REPLAY, STATUS, FEEDS,
 VERSION, WATCH) = range(1, 12)
# Commands with no target.
LISTS = {"targets": TARGETS, "feeds": FEEDS, "version": VERSION}
# name: (command, takes on|off, IDs: "+" one or more, "?" at most one, "" none)
COMMANDS = {
    "reject-logon": (REJECT_LOGON, True, "+"),
    "reject-new-orders": (REJECT_NEW_ORDERS, True, "+"),
    "rejects": (REJECTS, False, ""),
    "log-level": (LOG_LEVEL, False, "?"),
    "shutdown": (SHUTDOWN, False, ""),
    "replay": (REPLAY, False, "?"),
    "status": (STATUS, False, ""),
    "watch": (WATCH, False, ""),
}
# Commands that may leave out the target, and the one they go to then.
DEFAULT_TARGETS = {"replay": "pcap", "status": "pcap", "watch": "pcap"}
USAGE = (f"<target> <command> [on|off] [ID ...], {', '.join(LISTS)}, or {' or '.join(DEFAULT_TARGETS)} without a target "
         f"(replay may take a speed: replay 10). "
         f"Commands: {', '.join(COMMANDS)}")


class Cli:
    def __init__(self, host, port, timeout):
        self.address, self.timeout = (host, port), timeout
        self.next_id = 1
        self.watching = False   # in a watch, which Ctrl+C ends
        self.connect()

    def connect(self):
        self.sock = socket.create_connection(self.address, timeout=self.timeout)
        self.buffer = b""

    def call(self, target, command, flag, arg):
        """Sends one request; returns (ok, text) from its reply. A prompt left idle past
        the port's cli.idle_timeout finds its connection closed, so this reconnects once
        and sends again."""
        try:
            return self.send(target, command, flag, arg)
        except ConnectionError:
            self.reconnect()
            return self.send(target, command, flag, arg)

    def reconnect(self):
        self.sock.close()
        self.connect()

    def send(self, target, command, flag, arg):
        self.request_id, self.next_id = self.next_id, self.next_id + 1
        self.sock.sendall(REQUEST.pack(REQUEST.size, CLI_REQUEST, self.request_id, command, flag,
                                       target.encode(), arg.encode()))
        return self.receive()

    def receive(self):
        """(ok, text) from the next reply to the last request sent, skipping the rest."""
        while True:
            if len(self.buffer) >= REPLY.size:
                length, kind, reply_id, status = REPLY.unpack_from(self.buffer)
                if len(self.buffer) >= length:
                    text, self.buffer = self.buffer[REPLY.size:length], self.buffer[length:]
                    if kind == CLI_REPLY and reply_id == self.request_id:
                        return status == 0, text.decode(errors="replace")
                    continue
            data = self.sock.recv(65536)
            if not data:
                raise ConnectionError("the CLI port closed the connection")
            self.buffer += data

    def watch(self, target, command, flag, arg):
        """Prints the answer, then each one slick-sim sends as it changes, until Ctrl+C. A watch
        lasts as long as its connection, so one the server closes after cli.idle_timeout is
        started again. False when the watch failed."""
        self.watching = True
        while True:
            ok, text = self.call(target, command, flag, arg)
            show(ok, text)
            if not ok:
                self.watching = False
                return False
            self.sock.settimeout(1)   # so Ctrl+C gets through, Windows included
            try:
                while True:
                    try:
                        show(*self.receive())
                    except socket.timeout:
                        pass
            except ConnectionError:
                self.reconnect()


def parse(words):
    """The requests one command line makes, as (target, command, flag, arg)."""
    if len(words) == 1 and words[0] in LISTS:
        return [("", LISTS[words[0]], 0, "")]
    # A command that may leave out its target: `replay` alone, or `replay 10`.
    if words and words[0] in DEFAULT_TARGETS and (len(words) == 1 or words[1] not in COMMANDS):
        words = [DEFAULT_TARGETS[words[0]], *words]
    if len(words) < 2:
        raise ValueError(USAGE)
    target, name, rest = words[0], words[1], words[2:]
    if name in LISTS:
        raise ValueError(f"{name} takes no target. {USAGE}")
    if name not in COMMANDS:
        raise ValueError(f"unknown command '{name}'. {USAGE}")
    command, toggles, ids = COMMANDS[name]
    flag = 0
    if toggles:
        if not rest or rest[0] not in ("on", "off"):
            raise ValueError(f"{name} takes on or off, then one or more IDs")
        flag, rest = int(rest[0] == "on"), rest[1:]
    if (ids == "+" and not rest) or (ids == "?" and len(rest) > 1) or (not ids and rest):
        raise ValueError(f"{name}: wrong number of arguments. {USAGE}")
    if len(target.encode()) > 32 or any(len(arg.encode()) > 64 for arg in rest):
        raise ValueError("a target is at most 32 bytes, an ID 64")
    return [(target, command, flag, arg) for arg in (rest or [""])]


def show(ok, text):
    print(text if ok else f"failed: {text}", file=sys.stdout if ok else sys.stderr, flush=True)


def run(cli, words):
    """Runs one command line and prints the replies. True when all were OK."""
    ok = True
    for request in parse(words):
        if request[1] == WATCH:
            return cli.watch(*request)
        good, text = cli.call(*request)
        ok &= good
        show(good, text)
    return ok


def prompt(cli):
    try:
        import readline  # noqa: F401  line editing and history, where there is one
    except ImportError:
        pass
    print(f"{USAGE}. quit to leave.")
    while True:
        try:
            line = input("slick-sim> ")
        except EOFError:
            print()
            return 0
        words = shlex.split(line)
        if not words:
            continue
        if words[0] in ("quit", "exit"):
            return 0
        try:
            run(cli, words)
        except ValueError as error:
            print(error, file=sys.stderr)
        except KeyboardInterrupt:   # out of a watch, which ends with its connection
            print()
            cli.watching = False
            cli.reconnect()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=17400, help="the sim's cli.port (default 17400)")
    parser.add_argument("--timeout", type=float, default=10, help="seconds to wait for a reply")
    parser.add_argument("command", nargs=argparse.REMAINDER, help="a command; none for a prompt")
    args = parser.parse_args()

    cli = None
    try:
        cli = Cli(args.host, args.port, args.timeout)
        if not args.command:
            return prompt(cli)
        return 0 if run(cli, args.command) else 1
    except (OSError, ValueError) as error:
        print(error, file=sys.stderr)
        return 1
    except KeyboardInterrupt:   # how a watch ends; anything else was cut short
        return 0 if cli is not None and cli.watching else 130


if __name__ == "__main__":
    sys.exit(main())
