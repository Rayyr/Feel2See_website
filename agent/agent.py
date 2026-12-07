"""
Feel2See local agent  (runs on the laptop connected to the Arduino)

Every 2 seconds it:
  1. tells the server it is online, and whether the Arduino is connected
  2. receives a new heightmap job when the machine is free
  3. checks the data (21 x 21 values, 0-255, checksum)
  4. sends it to the Arduino over USB with pyserial, then START
  5. reports progress back: Connected -> Processing (row x of 21) -> Completed

Run:
    python agent.py
Stop with Ctrl + C.

SIMULATE=1 in .env runs without an Arduino (a fake machine that "draws"
one row per second) so you can test the whole website flow.
"""

import os
import sys
import threading
import time
from datetime import datetime

import requests
from dotenv import load_dotenv

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
load_dotenv(os.path.join(BASE_DIR, ".env"))


def env(name, default=""):
    return (os.getenv(name) or default).strip().strip('"').strip("'")


SERVER_URL = env("SERVER_URL", "http://127.0.0.1:5000").rstrip("/")
AGENT_TOKEN = env("AGENT_TOKEN")
ARDUINO_PORT = env("ARDUINO_PORT")          # empty = find it automatically
BAUD = int(env("BAUD", "115200"))
SIMULATE = env("SIMULATE", "0") == "1"
HEARTBEAT_S = 2.0
GRID_ROWS, GRID_COLS = 21, 21


def log(msg):
    print(f"[{datetime.now().strftime('%H:%M:%S')}] {msg}", flush=True)


# ==================================================
# ARDUINO CONNECTION
# ==================================================

class Arduino:
    """Talks to megaB.ino over USB. Lines in: READY / MAPOK / ROW / DONE ..."""

    def __init__(self):
        self.ser = None
        self.port = None
        self.lock = threading.Lock()
        self.lines = []              # replies waiting to be read
        self.cond = threading.Condition()
        self.on_line = None          # callback for progress lines

    @property
    def connected(self):
        return self.ser is not None and self.ser.is_open

    def find_port(self):
        from serial.tools import list_ports
        ports = list(list_ports.comports())
        for p in ports:
            text = f"{p.description} {p.manufacturer or ''}".lower()
            if any(k in text for k in ("arduino", "ch340", "ch341", "usb serial", "mega")):
                return p.device
        return ports[0].device if len(ports) == 1 else None

    def connect(self):
        import serial
        port = ARDUINO_PORT or self.find_port()
        if not port:
            return False
        try:
            self.ser = serial.Serial(port, BAUD, timeout=0.2)
        except Exception as e:
            log(f"Can't open {port}: {e}  (close the Arduino IDE Serial Monitor)")
            self.ser = None
            return False
        self.port = port
        threading.Thread(target=self._reader, daemon=True).start()
        # Opening the port resets the board; wait for READY
        if self.wait_for(("READY",), 6.0) is None:
            self.send("PING")
            if self.wait_for(("READY",), 3.0) is None:
                log(f"{port} opened, but no answer from megaB.ino. Is the right sketch uploaded?")
                self.close()
                return False
        log(f"Arduino connected on {port}")
        return True

    def close(self):
        try:
            if self.ser:
                self.ser.close()
        except Exception:
            pass
        self.ser = None

    def send(self, line):
        with self.lock:
            data = (line + "\n").encode()
            # small chunks so the Arduino's 64-byte buffer never overflows
            for i in range(0, len(data), 48):
                self.ser.write(data[i:i + 48])
                self.ser.flush()
                time.sleep(0.004)

    def _reader(self):
        ser, buf = self.ser, b""
        while ser is self.ser and ser is not None:
            try:
                chunk = ser.read(64)
            except Exception:
                log("Arduino disconnected")
                self.close()
                return
            if not chunk:
                continue
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode(errors="replace").strip()
                if not line:
                    continue
                with self.cond:
                    self.lines.append(line)
                    self.cond.notify_all()
                if self.on_line:
                    self.on_line(line)

    def wait_for(self, prefixes, timeout):
        """Wait for a line starting with one of prefixes. Returns the line or None."""
        end = time.time() + timeout
        with self.cond:
            while True:
                for i, line in enumerate(self.lines):
                    if line.split()[0] in prefixes:
                        del self.lines[:i + 1]
                        return line
                left = end - time.time()
                if left <= 0:
                    return None
                self.cond.wait(left)

    def clear(self):
        with self.cond:
            self.lines.clear()


class FakeArduino(Arduino):
    """SIMULATE=1: behaves like megaB.ino, one row per second."""

    def __init__(self):
        super().__init__()
        self.port = "SIMULATED"
        self._on = False
        self._stop = False
        self._drawing = False
        self._map = None

    @property
    def connected(self):
        return self._on

    def connect(self):
        self._on = True
        log("Simulated Arduino connected (SIMULATE=1)")
        return True

    def _emit(self, line):
        with self.cond:
            self.lines.append(line)
            self.cond.notify_all()
        if self.on_line:
            self.on_line(line)

    def send(self, line):
        parts = line.split()
        cmd = parts[0]
        if cmd == "MAP":
            data = bytes.fromhex(parts[3])
            ok = int(parts[4], 16) == (sum(data) & 0xFFFF)
            self._map = data if ok else self._map
            self._emit(f"MAPOK {parts[4]}" if ok else "MAPERR checksum")
        elif cmd == "START":
            if self._drawing:
                self._emit("BUSY")
                return
            self._stop = False
            threading.Thread(target=self._draw, daemon=True).start()
        elif cmd == "STOP":
            self._stop = True
        elif cmd == "PING":
            self._emit("READY SIM")

    def _draw(self):
        self._drawing = True
        self._emit("STARTED")
        for k in range(1, GRID_ROWS + 1):
            time.sleep(1.0)
            self._emit(f"ROW {k} {GRID_ROWS}")
            if self._stop:
                break
        time.sleep(0.5)
        self._drawing = False
        self._emit("STOPPED" if self._stop else "DONE")


# ==================================================
# AGENT
# ==================================================

class Agent:
    def __init__(self):
        self.arduino = FakeArduino() if SIMULATE else Arduino()
        self.arduino.on_line = self.on_arduino_line
        self.job = None          # {"id", "status", "row", "rows", "message"}
        self.busy = False
        self.session = requests.Session()
        self.session.headers["X-Agent-Token"] = AGENT_TOKEN
        self.wake = threading.Event()

    # ---------- progress from the Arduino ----------
    def on_arduino_line(self, line):
        parts = line.split()
        cmd = parts[0]
        if cmd == "STARTED":
            self.busy = True
            if self.job:
                self.job.update(status="drawing", message="Drawing")
            log("Drawing started")
        elif cmd == "ROW" and len(parts) >= 3:
            if self.job:
                self.job.update(row=int(parts[1]), rows=int(parts[2]),
                                message=f"Row {parts[1]} of {parts[2]}")
            log(f"  row {parts[1]} / {parts[2]}")
        elif cmd in ("DONE", "STOPPED"):
            self.busy = False
            if self.job:
                done = cmd == "DONE"
                self.job.update(status="completed" if done else "stopped",
                                message="Completed" if done else "Stopped")
            log("Drawing finished" if cmd == "DONE" else "Drawing stopped")
            self.wake.set()          # report right away
        elif cmd not in ("READY", "MAPOK", "MAPERR", "BUSY", "NOMAP"):
            pass                     # the sketch's own messages ("Image row 12" ...)

    # ---------- a new job from the server ----------
    def validate(self, job):
        grid = job.get("grid")
        if job.get("rows") != GRID_ROWS or job.get("cols") != GRID_COLS:
            return None, f"Wrong size {job.get('rows')}x{job.get('cols')} (machine is {GRID_ROWS}x{GRID_COLS})"
        if not isinstance(grid, list) or len(grid) != GRID_ROWS or any(
                not isinstance(r, list) or len(r) != GRID_COLS for r in grid):
            return None, "Heightmap has the wrong shape"
        flat = [v for r in grid for v in r]
        if any(not isinstance(v, int) or v < 0 or v > 255 for v in flat):
            return None, "Heightmap values must be 0-255"
        if (sum(flat) & 0xFFFF) != job.get("checksum"):
            return None, "Checksum does not match (data damaged on the way)"
        return bytes(flat), None

    def run_job(self, job):
        self.job = {"id": job["id"], "status": "loading", "row": 0,
                    "rows": GRID_ROWS, "message": "Loading heightmap into the Arduino"}
        log(f"New job: {job.get('title') or job['id']}")
        data, err = self.validate(job)
        if err:
            self.fail(err)
            return
        checksum = sum(data) & 0xFFFF
        self.arduino.clear()
        self.arduino.send(f"MAP {GRID_ROWS} {GRID_COLS} {data.hex().upper()} {checksum:04X}")
        reply = self.arduino.wait_for(("MAPOK", "MAPERR", "BUSY"), 5.0)
        if not reply or not reply.startswith("MAPOK"):
            self.fail(f"Arduino did not accept the heightmap ({reply or 'no answer'})")
            return
        log(f"  heightmap loaded (checksum {checksum:04X})")
        self.arduino.send("START")
        reply = self.arduino.wait_for(("STARTED", "BUSY", "NOMAP"), 5.0)
        if not reply or not reply.startswith("STARTED"):
            self.fail(f"Arduino did not start ({reply or 'no answer'})")
            return
        self.busy = True
        if self.job["status"] == "loading":
            self.job.update(status="drawing", message="Drawing")

    def fail(self, message):
        log(f"  job failed: {message}")
        self.job.update(status="failed", message=message)
        self.busy = False

    # ---------- talk to the server ----------
    def heartbeat(self):
        state = "offline_arduino"
        if self.arduino.connected:
            state = "drawing" if self.busy else ("loading" if self.job and self.job["status"] == "loading" else "idle")
        body = {
            "arduino_connected": self.arduino.connected,
            "port": self.arduino.port,
            "state": state,
            "busy": self.busy,
            "simulate": SIMULATE,
            "job": dict(self.job) if self.job else None,
        }
        r = self.session.post(f"{SERVER_URL}/api/agent/heartbeat", json=body, timeout=15)
        if r.status_code == 401:
            sys.exit("The server refused the AGENT_TOKEN. Use the same token in agent/.env and on the server.")
        r.raise_for_status()
        reply = r.json()

        # finished jobs have been reported now
        if self.job and self.job["status"] in ("completed", "failed", "stopped"):
            self.job = None

        if reply.get("stop") and self.busy:
            log("Stop requested from the website")
            self.arduino.send("STOP")

        if reply.get("job") and not self.busy and not self.job:
            self.run_job(reply["job"])
            self.wake.set()

    def loop(self):
        print("\n=== Feel2See local agent ===\n")
        if not AGENT_TOKEN:
            sys.exit("AGENT_TOKEN is missing in agent/.env")
        log(f"Server: {SERVER_URL}")
        was_online = None
        while True:
            if not self.arduino.connected:
                self.busy = False
                if self.job:
                    self.fail("Arduino disconnected")
                self.arduino.connect()
            try:
                self.heartbeat()
                if was_online is not True:
                    log("Connected to the server. Waiting for pictures from the website…")
                was_online = True
            except requests.RequestException as e:
                if was_online is not False:
                    log(f"Can't reach the server ({e.__class__.__name__}). Retrying…")
                was_online = False
            self.wake.wait(HEARTBEAT_S)
            self.wake.clear()


if __name__ == "__main__":
    try:
        Agent().loop()
    except KeyboardInterrupt:
        print("\nAgent stopped.")
