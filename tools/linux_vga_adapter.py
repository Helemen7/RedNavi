#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

"""Record how Linux drives an HDMI to VGA adapter on an RX 7800 XT (1002:747e). Run it with the amdgpu driver loaded, the adapter in
an HDMI port of the card and the VGA monitor on:

    sudo python3 tools/linux_vga_adapter.py

It asks a few questions, walks through six cable moves (about three minutes) and writes rednavi_vga_<date>.tar.gz in the current
directory. Send that file.

What it records at the start and after each move:
  - the connectors, their mode lists and the EDID, as amdgpu has it and as read again over the DDC lines of the HDMI ports (an adapter
    can answer with an EDID of its own, the monitor's, or none). Serial numbers are blanked and the checksum is corrected for it
  - amdgpu's display state (amdgpu_dm_dtn_log and the DRM state)
and all the time: connector changes, the amdgpu and drm lines of the kernel log, the display register writes (tracepoint amdgpu_dc_wreg)
and the commands to the display microcontroller (a kprobe on amdgpu's queue function).
At the very end, with the rest already saved, it reads the clock registers and those of the encoders that are lit.

It writes no GPU register itself. It changes tracing settings and drm.debug while it runs and puts them back, also after Ctrl+C. With
Secure Boot some of this can be blocked; the script then says so and records the rest.

Tested so far against a simulated sysfs tree and an earlier trace of the card, not yet on Linux with a real adapter.
"""
import ctypes
import datetime
import errno
import fcntl
import glob
import hashlib
import importlib.util
import os
import re
import select
import signal
import subprocess
import sys
import tarfile
import termios
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PCI_ID = ("0x1002", "0x747e")
DRM = "/sys/class/drm"
DRM_DEBUG = "/sys/module/drm/parameters/debug"
DEBUGFS = "/sys/kernel/debug"
WREG_EVENT = "amdgpu_dc_wreg"
DMUB_FUNCTIONS = ("dmub_srv_cmd_queue", "dmub_srv_fb_cmd_queue")     # the name depends on the kernel; argument 2 is the 64-byte command
SETTLE = 5                                                           # seconds between Enter and the snapshot
STEP_LIMIT = 120                                                     # a step goes on by itself after this many seconds

STEPS = [
    "unplug the VGA cable from the adapter (the adapter stays in the card)",
    "plug the VGA cable back into the adapter",
    "unplug the adapter from the card (the VGA cable stays on the adapter)",
    "plug the adapter back into the SAME HDMI port",
    "move the adapter to the OTHER HDMI port of the card",
    "move the adapter back to the first HDMI port",
]


def read(path, default=""):
    try:
        with open(path, errors="replace") as f:
            return f.read()
    except OSError:
        return default


def write(path, text):
    with open(path, "w") as f:
        f.write(text)


def poke(path, text):
    """Writes a kernel setting; returns the error, or None."""
    try:
        with open(path, "w") as f:
            f.write(text)
        return None
    except OSError as e:
        return e


# EDID

def describe_edid(raw):
    """Text lines about an EDID, with the serial numbers blanked in the hex."""
    if not raw:
        return ["no EDID"]
    lines = ["%d bytes" % len(raw)]
    if len(raw) < 128 or raw[:8] != b"\x00\xff\xff\xff\xff\xff\xff\x00":
        # Shifted or damaged data: the place of the serial number is not known, so the content is left out.
        return lines + ["bad header, starts with %s" % raw[:8].hex(" ")]
    lines.append("input: %s (byte 20 = 0x%02x), extension blocks: %d" % ("digital" if raw[20] & 0x80 else "ANALOG", raw[20], raw[126]))
    for n in range(len(raw) // 128):
        b = bytearray(raw[n * 128:(n + 1) * 128])
        good = sum(b) & 0xFF == 0
        start = 128
        if n == 0:
            b[12:16] = bytes(4)
            start = 54
        elif b[0] == 0x02:
            hdmi = False
            off = 4
            while off < b[2] <= 127:
                size = b[off] & 0x1F
                hdmi = hdmi or (b[off] >> 5 == 3 and bytes(b[off + 1:off + 4]) == b"\x03\x0c\x00")
                off += 1 + size
            lines.append("block %d: CTA-861 revision %d, HDMI vendor block: %s" % (n, b[1], "yes" if hdmi else "no"))
            start = b[2] if b[2] >= 4 else 128
        else:
            lines.append("block %d: tag 0x%02x, content left out" % (n, b[0]))
            b[1:127] = bytes(126)
        for d in range(start, 126 - 17 + (n > 0), 18):
            if b[d:d + 3] == b"\0\0\0" and b[d + 3] == 0xFF:         # monitor serial number descriptor
                b[d + 5:d + 18] = b" " * 13
        b[127] = -sum(b[:127]) & 0xFF
        lines.append("block %d: checksum as received %s" % (n, "good" if good else "BAD"))
        lines += ["  " + bytes(b[i:i + 16]).hex(" ") for i in range(0, 128, 16)]
    return lines


class I2cMsg(ctypes.Structure):
    _fields_ = [("addr", ctypes.c_uint16), ("flags", ctypes.c_uint16), ("len", ctypes.c_uint16), ("buf", ctypes.c_void_p)]


class I2cRdwr(ctypes.Structure):
    _fields_ = [("msgs", ctypes.POINTER(I2cMsg)), ("nmsgs", ctypes.c_uint32)]


def read_ddc(bus):
    """The EDID (up to two blocks) at I2C address 0x50, read the way the kernel does: write the offset, then read 128 bytes."""
    fd = os.open("/dev/" + bus, os.O_RDWR)
    try:
        data = b""
        while len(data) < 256:
            offset = ctypes.create_string_buffer(bytes([len(data)]), 1)
            block = ctypes.create_string_buffer(128)
            msgs = (I2cMsg * 2)(I2cMsg(0x50, 0, 1, ctypes.addressof(offset)), I2cMsg(0x50, 1, 128, ctypes.addressof(block)))
            fcntl.ioctl(fd, 0x0707, I2cRdwr(msgs, 2))                # I2C_RDWR
            data += block.raw
            if not data[126] or data[:2] != b"\x00\xff":
                break
        return data
    finally:
        os.close(fd)


# What must not leave the tester's machine

def clean_log(line):
    """A kernel log line fit to send, or None: only amdgpu and drm lines, without serial numbers and EDID bytes."""
    if not re.search(r"amdgpu|drm", line, re.I) or re.search(r"command line", line, re.I):
        return None
    line = re.sub(r"(serial[ _]?(?:number|no)?\s*[=:]\s*)[^\s,]+", r"\1<removed>", line, flags=re.I)
    return re.sub(r"(?:\b[0-9a-f]{2}\s+){7,}[0-9a-f]{2}\b", "<bytes removed>", line, flags=re.I)


def clean_trace(line):
    """The DMUB command EDID_CEA (type 0x4f) carries EDID bytes: keep its first word only."""
    return re.sub(r"(q0=0x[0-9a-f]*4f)\b.*", r"\1 <EDID bytes removed>", line) if " q0=" in line else line


class Recorder:
    def __init__(self, card, bdf, out):
        self.card, self.bdf, self.out = card, bdf, out
        self.stop = threading.Event()
        self.threads = []
        self.log_file = open(out + "/steps.txt", "w")
        self.lock = threading.Lock()
        self.trace = self.cat = self.old_debug = None
        self.probes = []
        self.tracefs = next((t for t in ("/sys/kernel/tracing", DEBUGFS + "/tracing") if os.path.isdir(t + "/events")), None)
        self.debug_dir = next((d for d in sorted(glob.glob(DEBUGFS + "/dri/*")) if bdf in read(d + "/name")), None)

    def log(self, text):
        with self.lock:
            self.log_file.write("%.3f %s\n" % (time.monotonic(), text))
            self.log_file.flush()
        if self.trace:
            poke(self.trace + "/trace_marker", "RN: " + text)

    def warn(self, text):
        print("note: " + text)
        self.log("note: " + text)

    def connectors(self):
        return sorted(c for c in glob.glob("%s/%s-*" % (DRM, self.card)) if "Writeback" not in c)

    def edid(self, connector):
        try:
            with open(connector + "/edid", "rb") as f:
                return f.read()
        except OSError:
            return b""

    # Recording

    def start(self):
        self.start_trace()
        self.old_debug = read(DRM_DEBUG).strip() or None
        if self.old_debug is None or poke(DRM_DEBUG, "0x6"):
            self.old_debug = None
            self.warn("drm.debug cannot be set: the kernel log will be short")
        for target in (self.watch, self.follow_kmsg):
            t = threading.Thread(target=target, daemon=True)
            t.start()
            self.threads.append(t)

    def start_trace(self):
        if not self.tracefs:
            return self.warn("no tracefs (Secure Boot lockdown?): register writes are not recorded")
        trace = self.tracefs + "/instances/rednavi"                  # a buffer of our own: the global tracing settings stay as they are
        try:
            os.makedirs(trace, exist_ok=True)
        except OSError as e:
            return self.warn("no trace instance (%s): register writes are not recorded" % e)
        self.trace = trace
        poke(trace + "/buffer_size_kb", "16384")
        poke(trace + "/trace_clock", "mono")
        symbols = set(re.findall(r" (dmub_srv_\w+|%s)\b" % "|".join(DMUB_FUNCTIONS), read("/proc/kallsyms")))
        for f in DMUB_FUNCTIONS:
            if f not in symbols:
                continue
            args = " ".join("q%d=+%d($arg2):x64" % (i, i * 8) for i in range(8))
            err = self.kprobe("p:rednavi/rn_%s %s %s" % (f, f, args))
            if err:
                self.warn("no probe on %s: %s" % (f, err))
            else:
                self.probes.append("rn_" + f)
        if not self.probes:
            self.warn("the commands to the display microcontroller are not recorded")
            self.log("dmub symbols: " + " ".join(sorted(symbols)))
        self.cat = subprocess.Popen(["cat", trace + "/trace_pipe"], stdout=open(self.out + "/trace.raw", "wb"), stderr=subprocess.DEVNULL,
                                    start_new_session=True)          # Ctrl+C must not kill it before the last lines are out
        events = glob.glob("%s/events/*/%s/enable" % (trace, WREG_EVENT))
        if not events or poke(events[0], "1"):
            self.warn("no %s tracepoint: register writes are not recorded" % WREG_EVENT)
        for p in self.probes:
            poke("%s/events/rednavi/%s/enable" % (trace, p), "1")

    def kprobe(self, text):
        try:
            with open(self.tracefs + "/kprobe_events", "a") as f:    # append: other people's probes stay
                f.write(text + "\n")
            return None
        except OSError as e:
            return e

    def watch(self):
        """Logs every change of a connector's status or EDID."""
        last = {}
        while not self.stop.wait(0.2):
            for c in self.connectors():
                edid = self.edid(c)
                now = "%s, EDID %s" % (read(c + "/status").strip(), "%d bytes %s" % (len(edid), hashlib.sha256(edid).hexdigest()[:8]) if edid else "none")
                if last.get(c) != now:
                    self.log("%s: %s" % (os.path.basename(c), now))
                    last[c] = now

    def follow_kmsg(self):
        try:
            fd = os.open("/dev/kmsg", os.O_RDONLY | os.O_NONBLOCK)
        except OSError as e:
            return self.warn("no kernel log: %s" % e)
        os.lseek(fd, 0, os.SEEK_END)
        with open(self.out + "/dmesg_during.txt", "w") as out:
            while not self.stop.is_set():
                if not select.select([fd], [], [], 0.3)[0]:
                    continue
                try:
                    head, _, text = os.read(fd, 8192).decode(errors="replace").partition(";")
                except OSError as e:
                    if e.errno in (errno.EPIPE, errno.EAGAIN):       # EPIPE: messages were overwritten before we read them
                        continue
                    break
                line = clean_log(text.split("\n")[0])
                if line:
                    out.write("[%.6f] %s\n" % (int(head.split(",")[2]) / 1e6, line))
        os.close(fd)

    def finish(self):
        """Stops recording and puts the settings back."""
        if self.trace:
            for e in glob.glob("%s/events/*/%s/enable" % (self.trace, WREG_EVENT)) + glob.glob(self.trace + "/events/rednavi/*/enable"):
                poke(e, "0")
        time.sleep(1)
        self.stop.set()
        for t in self.threads:
            t.join(3)
        if self.cat:
            self.cat.terminate()
            self.cat.wait()
        if self.trace:
            trace, self.trace = self.trace, None
            try:
                os.rmdir(trace)
            except OSError as e:
                self.warn("could not remove %s: %s" % (trace, e))
            for p in self.probes:
                self.kprobe("-:rednavi/" + p)
        if self.old_debug is not None:
            poke(DRM_DEBUG, self.old_debug)
        raw = self.out + "/trace.raw"
        if os.path.exists(raw):
            with open(raw, errors="replace") as src, open(self.out + "/trace.txt", "w") as dst:
                count = 0
                for line in src:
                    count += WREG_EVENT in line
                    dst.write(clean_trace(line))
            os.unlink(raw)
            self.log("register writes recorded: %d" % count)
            print("register writes recorded: %d" % count)

    # Snapshots

    def snapshot(self, n, title):
        self.log("snapshot %d" % n)
        lines = ["# %d: %s" % (n, title)]
        for c in self.connectors():
            name = os.path.basename(c)
            lines += ["", "## %s: %s, %s" % (name, read(c + "/status").strip(), read(c + "/enabled").strip()),
                      "modes: " + " ".join(read(c + "/modes").split())]
            lines += ["EDID in amdgpu: " + "\n".join(describe_edid(self.edid(c)))]
            if "HDMI" not in name:
                continue
            bus = os.path.basename(os.path.realpath(c + "/ddc")) if os.path.exists(c + "/ddc") else None
            if not bus:
                lines.append("EDID over DDC: no I2C bus listed")
                continue
            self.log("DDC read on %s (%s)" % (name, bus))
            try:
                lines.append("EDID over DDC (%s): " % bus + "\n".join(describe_edid(read_ddc(bus))))
            except OSError as e:
                lines.append("EDID over DDC (%s): no answer (%s)" % (bus, e))
            self.log("DDC read done")
        if self.debug_dir:
            for f in ("amdgpu_dm_dtn_log", "state"):
                lines += ["", "## " + f, read(self.debug_dir + "/" + f, "not readable")]
        write("%s/state_%d.txt" % (self.out, n), "\n".join(lines) + "\n")
        os.sync()


def ask(question):
    try:
        return input(question + " ").strip()
    except EOFError:
        return ""


def wait_enter(limit):
    """True when Enter was pressed, False after `limit` seconds."""
    try:
        termios.tcflush(sys.stdin, termios.TCIFLUSH)                 # keys pressed before the step do not count
    except (termios.error, OSError, ValueError):
        pass
    if select.select([sys.stdin], [], [], limit)[0]:
        if sys.stdin.readline():
            return True
        time.sleep(limit)                                            # no terminal: keep the pace
    return False


def find_card():
    for d in sorted(glob.glob(DRM + "/card*")):
        if re.fullmatch(r"card\d+", os.path.basename(d)) and (read(d + "/device/vendor").strip(), read(d + "/device/device").strip()) == PCI_ID:
            if os.path.basename(os.path.realpath(d + "/device/driver")) != "amdgpu":
                sys.exit("the card is there, but the amdgpu driver is not driving it")
            return os.path.basename(d), os.path.basename(os.path.realpath(d + "/device"))
    sys.exit("no RX 7800 XT (1002:747e) with a display driver found")


def system_info(card, bdf):
    release = [l for l in read("/etc/os-release").splitlines() if l.startswith(("NAME=", "VERSION="))]
    return "\n".join(["kernel: " + os.uname().release] + release + [
        "card: %s at %s, subsystem %s:%s, revision %s" % ((card, bdf) + tuple(
            read("%s/%s/device/%s" % (DRM, card, f)).strip() for f in ("subsystem_vendor", "subsystem_device", "revision"))),
        "lockdown: " + read("/sys/kernel/security/lockdown", "unknown").strip()]) + "\n"


def boot_log():
    for cmd in (["dmesg"], ["journalctl", "-k", "-b", "--no-pager", "--no-hostname", "-o", "short-monotonic"]):
        try:
            text = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=30).stdout
        except (OSError, subprocess.SubprocessError):
            continue
        lines = [l for l in map(clean_log, text.splitlines()) if l]
        if any("amdgpu" in l for l in lines):
            return "\n".join(lines) + "\n"
    return "no amdgpu lines found\n"


def dump_registers(rec):
    """The clock group and the encoders that are lit, with the reader and the register list of linux_dcn_pipe_dump.py. No AUX registers and
    no other encoder: reading a block without a clock can hang the machine."""
    if not rec.debug_dir or not os.path.exists(rec.debug_dir + "/amdgpu_regs"):
        return "not read: no amdgpu_regs in debugfs"
    spec = importlib.util.spec_from_file_location("linux_dcn_pipe_dump", HERE + "/linux_dcn_pipe_dump.py")
    pipe = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pipe)
    reglist, path = HERE + "/dcn32_pipe_reglist.txt", rec.out + "/dcn_encoders.txt"
    bases = pipe.dmu_bases(rec.bdf) or pipe.NAVI32_BASES
    try:
        values = pipe.dump(rec.debug_dir, PCI_ID[1], reglist, path, ["clocks"], bases)
        lit = sorted({(v >> 8) & 7 for v in (values.get("SYMCLK%s_CLOCK_ENABLE" % x, 0) for x in "ABCDE") if v & 1 and v != 0xFFFFFFFF})
        groups = ["dig%d_%s%d" % (n, "dp", n) if n != 1 else "dig1_hdmi" for n in lit if n <= 4]
        if groups:
            pipe.dump(rec.debug_dir, PCI_ID[1], reglist, path, groups, bases)
        return "read: clocks " + " ".join(groups)
    except (OSError, SystemExit) as e:
        return "stopped: %s" % e


def pack(out):
    path = out + ".tar.gz"
    with tarfile.open(path + ".part", "w:gz") as t:
        t.add(out, arcname=os.path.basename(out))
    os.replace(path + ".part", path)
    if os.environ.get("SUDO_UID"):
        owner = int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"])
        for p in [path, out] + glob.glob(out + "/*"):
            os.chown(p, *owner)
    os.sync()
    return path


def main():
    if len(sys.argv) != 1:
        sys.exit(__doc__)
    if os.geteuid() != 0:
        sys.exit("run it with sudo: sudo python3 tools/linux_vga_adapter.py")
    card, bdf = find_card()
    if not os.path.isdir(DEBUGFS + "/dri"):
        subprocess.run(["mount", "-t", "debugfs", "nodev", DEBUGFS], stderr=subprocess.DEVNULL)
    if not os.path.isdir("/sys/kernel/tracing/events"):
        subprocess.run(["mount", "-t", "tracefs", "nodev", "/sys/kernel/tracing"], stderr=subprocess.DEVNULL)
    subprocess.run(["modprobe", "i2c-dev"], stderr=subprocess.DEVNULL)

    out = os.path.abspath("rednavi_vga_" + datetime.datetime.now().strftime("%Y%m%d-%H%M%S"))
    os.makedirs(out)
    answers = ["adapter: " + ask("Brand and model of the adapter, and does it have its own USB power cable?"),
               "monitor: " + ask("Model of the VGA monitor?")]
    write(out + "/system.txt", system_info(card, bdf))
    write(out + "/dmesg_before.txt", boot_log())
    for s in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(s, lambda *_: sys.exit("stopped"))

    rec = Recorder(card, bdf, out)
    completed = False
    try:
        rec.start()
        if not any("HDMI" in c and read(c + "/status").strip() == "connected" for c in rec.connectors()):
            rec.warn("Linux sees nothing on the card's HDMI ports. If the adapter is plugged in, go on: that is a result too.\n"
                     "      If it is in a port of the motherboard, press Ctrl+C, move it to the card and start again.")
        print("\nThe screen goes black in some steps, so take a photo of this list now. For each step: do it, wait 10 seconds (also when\n"
              "the screen stays black), press Enter. The computer beeps (if it can) when the next step starts, %d seconds after Enter.\n"
              "Without Enter a step ends by itself after %d seconds.\n" % (SETTLE, STEP_LIMIT))
        for n, step in enumerate(STEPS, 1):
            print("  %d. %s" % (n, step))
        print("\nKeep this window in front. Press Enter to start.")
        rec.snapshot(0, "start")
        while not wait_enter(3600):
            pass
        for n, step in enumerate(STEPS, 1):
            print("\a\n=== STEP %d of %d: %s, wait 10 seconds, press Enter" % (n, len(STEPS), step), flush=True)
            rec.log("STEP %d: %s" % (n, step))
            rec.log("step %d ended by %s" % (n, "Enter" if wait_enter(STEP_LIMIT) else "the time limit"))
            time.sleep(SETTLE)
            rec.snapshot(n, step)
        completed = True
        print("\a\n=== Cable moves done.")
    except KeyboardInterrupt:
        print("\nstopped; saving what there is")
    finally:
        rec.log("end, completed: %s" % completed)
        rec.finish()
        write(out + "/answers.txt", "\n".join(answers) + "\n")
        path = pack(out)
    if completed:
        answers.append("picture: " + ask("Did the picture come back after steps 2, 4, 5 and 6? (yes, or which ones not)"))
        write(out + "/answers.txt", "\n".join(answers) + "\n")
        pack(out)
        rec.log("registers " + dump_registers(rec))
        path = pack(out)
    print("\nDone. Send this file: %s" % path)


if __name__ == "__main__":
    main()
