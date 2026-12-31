#!/usr/bin/env python3
"""Host-side client + bring-up tool for the PDN fault-injection rig controller.

Speaks the rig firmware's newline protocol (see specs/rig-firmware.allium and
pdn-hardware/rig/): every command gets one `ok ...`/`err <reason>` line back;
guard releases, skipped presses and smear timeouts arrive as unsolicited
`evt ...` lines. The controller announces itself with `evt boot rig ...` after
reset, which is also how this tool auto-detects which ACM port is the rig.

Usage:
  scripts/rig/rigctl.py id                 # identify + verify the map hash
  scripts/rig/rigctl.py preflight          # auto-walk every channel, no human
  scripts/rig/rigctl.py walk               # walk channels, prompt to confirm clicks
  scripts/rig/rigctl.py repl               # interactive command line
  scripts/rig/rigctl.py cmd "edge 1 close" # one command

  --port /dev/ttyACMx   pin the port (else auto-probe ACM ports for the rig)

This is the bring-up foundation. The scenario layer (make_chain/close_ring/
partial_unplug + PDN log assertions) builds on RigController once the matrix
is wired and verified.
"""

import argparse
import glob
import queue
import sys
import threading
import time

import serial

BAUD = 115200

# Edge topology — must match pdn-hardware/rig/lib/rig/channel_map.hpp.
# Each edge: (src device.OUTPUT) -> (dst device.INPUT).
EDGES = {
    1: (1, 2), 2: (2, 3), 3: (3, 4), 4: (4, 1),   # ring/chain edges
    5: (2, 1), 6: (4, 3), 7: (3, 1), 8: (2, 4),   # 2/3-ring edges
}
CONDUCTORS = ("tip", "ring1", "sleeve")

# The subset of EDGES whose relays are physically populated. EDGES mirrors the
# firmware channel map and always has all eight, so commanding an unwired edge
# gets `err verify-failed` from the readback — which made open_all() and
# preflight unusable on a one-board rig. Narrow this (or pass --edges) to match
# the boards actually built.
WIRED_EDGES = (1, 2, 3, 4)
# Same story for the smear (contact-bounce) relays: the firmware map declares
# two, neither is populated on board #1 — both directions fail the readback.
WIRED_SMEARS = ()
# Devices whose two button solenoids are installed. The presses ACK with `ok`
# and then fail verification asynchronously (`evt verify-failed channel=24..31`),
# so an empty set here is the difference between preflight reporting what it
# checked and preflight reporting a rig it never touched.
WIRED_BUTTON_DEVICES = ()


def _jack(device, kind_output):
    return (device - 1) * 2 + (0 if kind_output else 1)


def expected_map_hash():
    """Replicates channelMapHash() (FNV-1a) so the tool can detect a
    firmware/host map mismatch before any scenario runs."""
    h = 2166136261
    def mix(v):
        nonlocal h
        for i in range(4):
            h ^= (v >> (i * 8)) & 0xFF
            h = (h * 16777619) & 0xFFFFFFFF
    for v in (8, 8, 2, 34):            # edges, solenoids, smear, channels
        mix(v)
    for e in range(1, 9):
        src, dst = EDGES[e]
        mix(_jack(src, True))
        mix(_jack(dst, False))
    return h


class RigError(RuntimeError):
    pass


class RigController:
    """Thread-safe serial client. A reader thread classifies each line into
    command responses (ok/err) and async events (evt); send() returns the
    next response, events accumulate and fire an optional callback."""

    def __init__(self, port, on_event=None, timeout=2.0):
        self.port = port
        self.timeout = timeout
        self.on_event = on_event
        self._ser = serial.Serial(port, BAUD, timeout=0.1)
        self._responses = queue.Queue()
        self._events = []
        self._events_lock = threading.Lock()
        self._stop = threading.Event()
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def _read_loop(self):
        buf = b""
        while not self._stop.is_set():
            try:
                chunk = self._ser.readline()
            except Exception:
                break  # port closed / unplugged; exit quietly
            if not chunk:
                continue
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode("utf-8", "replace").strip()
                if not line:
                    continue
                if line.startswith("evt "):
                    with self._events_lock:
                        self._events.append(line)
                    if self.on_event:
                        self.on_event(line)
                elif line.startswith("ok") or line.startswith("err"):
                    self._responses.put(line)
                # else: boot/core log noise — ignore, never a command response

    def send(self, command):
        # Drain any stale response so we pair the right reply to this command.
        while not self._responses.empty():
            self._responses.get_nowait()
        self._ser.write((command.strip() + "\n").encode())
        try:
            return self._responses.get(timeout=self.timeout)
        except queue.Empty:
            raise RigError(f"no response to {command!r} (wedged controller?)")

    def expect_ok(self, command):
        resp = self.send(command)
        if not resp.startswith("ok"):
            raise RigError(f"{command!r} -> {resp}")
        return resp

    def drain_events(self):
        with self._events_lock:
            evts, self._events = self._events, []
        return evts

    # -- protocol commands --------------------------------------------------
    def id(self):
        return self.send("id")

    def state(self):
        return self.send("state")

    def edge(self, n, action, *conductors):
        return self.expect_ok(f"edge {n} {action} {' '.join(conductors)}".strip())

    def smear(self, n, on):
        return self.expect_ok(f"smear {n} {'on' if on else 'off'}")

    def press(self, device, name, hold_ms, start_ms=0):
        suffix = f" in {start_ms}" if start_ms else ""
        return self.expect_ok(f"btn {device} {name} press {hold_ms}{suffix}")

    # -- topology helpers ---------------------------------------------------
    def open_all(self):
        for n in WIRED_EDGES:
            self.edge(n, "open")

    def close_ring(self, edges):
        """Close a set of edge ids as a ring/chain. Caller picks edges whose
        jacks don't collide (the firmware interlock rejects collisions)."""
        for n in edges:
            self.edge(n, "close")

    def close(self):
        self._stop.set()
        try:
            self._ser.close()
        except Exception:
            pass
        self._reader.join(timeout=0.5)  # don't leave a daemon thread at exit


# -- port discovery ---------------------------------------------------------

def find_rig(explicit=None):
    # The rig controller is the UART-bridge board (ttyUSB*); PDN devices are
    # native-USB (ttyACM*). Probe ttyUSB first so a bench full of devices
    # doesn't make us scan (and stall on) every ACM port before the rig.
    candidates = ([explicit] if explicit else
                  sorted(glob.glob("/dev/ttyUSB*")) +
                  sorted(glob.glob("/dev/ttyACM*")))
    if not candidates:
        raise RigError("no /dev/ttyACM* or /dev/ttyUSB* ports found; "
                       "is the rig plugged in?")
    for port in candidates:
        try:
            rig = RigController(port, timeout=0.8)
        except serial.SerialException:
            continue
        try:
            time.sleep(0.5)  # opening the port may reset the board; let it boot
            resp = rig.send("id")
            if resp.startswith("ok rig"):
                return rig, port, resp
        except RigError:
            pass
        rig.close()
    raise RigError(
        f"no rig controller responded on {candidates} "
        "(reset the board; it should print 'evt boot rig')")


def check_map(id_line):
    want = f"{expected_map_hash():08x}"
    for tok in id_line.split():
        if tok.startswith("map="):
            got = tok.split("=", 1)[1]
            if got != want:
                raise RigError(
                    f"channel-map mismatch: controller {got} != host {want}. "
                    "Firmware and rigctl.py disagree on the channel map.")
            return got
    raise RigError(f"no map= in id line: {id_line!r}")


# -- bring-up routines ------------------------------------------------------

def do_preflight(rig):
    """Electrical walk, no human: close/open every conductor, fire every
    solenoid and smear, asserting ok + state readback. Verifies the command
    and verify-by-readback path end to end. Physical actuation (relay click,
    plunger travel) is what `walk` confirms with a human."""
    fails = []
    for n in sorted(WIRED_EDGES):
        for ci, c in enumerate(CONDUCTORS):
            rig.edge(n, "close", c)
            st = rig.state()
            bit = _edge_bit(st, n, ci)
            if bit != "1":
                fails.append(f"E{n} {c} did not read closed: {st}")
            rig.edge(n, "open", c)
    for dev in WIRED_BUTTON_DEVICES:
        for name in ("primary", "secondary"):
            rig.press(dev, name, 120)        # under the 500ms guard
            time.sleep(0.35)                 # let it fire + release
    for n in WIRED_SMEARS:
        rig.smear(n, True)
        if _smear_bit(rig.state(), n) != "1":
            fails.append(f"M{n} did not read on")
        rig.smear(n, False)
    rig.open_all()
    evts = rig.drain_events()
    skipped = [e for e in evts if "press-skipped" in e or "verify-failed" in e]
    if skipped:
        fails.append(f"unexpected events: {skipped}")
    return fails


def do_walk(rig):
    """Human-in-the-loop: actuate each channel one at a time and ask the
    operator to confirm the physical relay click / solenoid press."""
    bad = []

    def confirm(label):
        ans = input(f"  {label}: confirm actuation? [Y/n/q] ").strip().lower()
        if ans == "q":
            raise KeyboardInterrupt
        if ans == "n":
            bad.append(label)

    for n in sorted(WIRED_EDGES):
        src, dst = EDGES[n]
        print(f"Edge E{n}  (d{src}.OUT -> d{dst}.IN)")
        for c in CONDUCTORS:
            rig.edge(n, "close", c)
            confirm(f"E{n} {c} relay")
            rig.edge(n, "open", c)
    for dev in WIRED_BUTTON_DEVICES:
        for name in ("primary", "secondary"):
            print(f"Solenoid d{dev} {name}")
            rig.press(dev, name, 150)
            confirm(f"d{dev} {name} solenoid")
            time.sleep(0.3)
    for n in WIRED_SMEARS:
        rig.smear(n, True)
        confirm(f"smear M{n} relay")
        rig.smear(n, False)
    rig.open_all()
    return bad


def _edge_bit(state_line, n, conductor_index):
    for tok in state_line.split():
        if tok.startswith(f"E{n}:"):
            bits = tok.split(":", 1)[1]
            return bits[conductor_index] if conductor_index < len(bits) else "?"
    return "?"


def _smear_bit(state_line, n):
    for tok in state_line.split():
        if tok == f"M{n}=1":
            return "1"
        if tok == f"M{n}=0":
            return "0"
    return "?"


def do_repl(rig):
    print("rig repl — type commands (id, state, edge 1 close, btn 1 primary "
          "press 150, smear 1 on, ...); Ctrl-D to quit")
    rig.on_event = lambda e: print(f"  << {e}")
    try:
        while True:
            line = input("rig> ").strip()
            if not line:
                continue
            print(rig.send(line))
    except (EOFError, KeyboardInterrupt):
        print()


def main():
    global WIRED_EDGES
    ap = argparse.ArgumentParser(description="PDN rig controller bring-up tool")
    ap.add_argument("action",
                    choices=["id", "preflight", "walk", "repl", "cmd"])
    ap.add_argument("argument", nargs="?", help="command string for `cmd`")
    ap.add_argument("--port", help="serial port (default: auto-probe ACM)")
    ap.add_argument("--edges", help="comma-separated wired edge ids "
                                    f"(default {','.join(map(str, WIRED_EDGES))})")
    args = ap.parse_args()
    if args.edges:
        WIRED_EDGES = tuple(int(e) for e in args.edges.split(","))

    rig, port, id_line = find_rig(args.port)
    print(f"rig on {port}: {id_line}")
    try:
        check_map(id_line)
        print(f"channel map verified (hash {expected_map_hash():08x})")
    except RigError as e:
        print(f"WARNING: {e}", file=sys.stderr)

    try:
        if args.action == "id":
            pass  # already printed
        elif args.action == "cmd":
            if not args.argument:
                ap.error("cmd needs a command string")
            print(rig.send(args.argument))
        elif args.action == "preflight":
            fails = do_preflight(rig)
            if fails:
                print("PREFLIGHT FAILURES:")
                for f in fails:
                    print(f"  - {f}")
                sys.exit(1)
            print(f"preflight OK: edges {list(WIRED_EDGES)}, "
                  f"smears {list(WIRED_SMEARS)}, "
                  f"button devices {list(WIRED_BUTTON_DEVICES)} "
                  "— command + readback verified")
        elif args.action == "walk":
            bad = do_walk(rig)
            print(f"\nwalk done. unconfirmed channels: {bad or 'none'}")
            if bad:
                sys.exit(1)
        elif args.action == "repl":
            do_repl(rig)
    finally:
        rig.close()


if __name__ == "__main__":
    main()
