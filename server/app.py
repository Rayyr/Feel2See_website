"""
Feel2See server  (no database, no cloud storage)

- Website: upload or draw a picture (served from /static)
- Makes the 21x21 heightmap with image_processor.py
- "Send to machine" creates a job. The ESP32 on the machine picks it up
  over WiFi (every 2 s), sends it to the Arduino Mega and reports progress:
  Connected -> Processing (row x of 21) -> Completed.

Everything is kept in memory: recent pictures, jobs and machine status.
They are cleared when the server restarts, which is fine: a picture is
only needed until the machine has drawn it.
IMPORTANT: run ONE worker process (the memory is not shared between processes).

Run locally:   python app.py                     (http://127.0.0.1:5000)
On Render:     gunicorn app:app --workers 1 --threads 8 --timeout 120
"""

import contextlib
import io
import os
import secrets
import tempfile
import threading
from collections import OrderedDict
from datetime import datetime, timedelta, timezone

import numpy as np
from dotenv import load_dotenv
from flask import Flask, Response, jsonify, request, send_from_directory
from PIL import Image
from werkzeug.utils import secure_filename

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
os.chdir(BASE_DIR)                     # image_processor writes into ./output
load_dotenv(os.path.join(BASE_DIR, ".env"))

import image_processor                 # noqa: E402
from image_processor import process_image   # noqa: E402

# ==================================================
# SETTINGS
# ==================================================

GRID_ROWS = 21
GRID_COLS = 21
MAX_HEIGHT_MM = 60.0
LEVELS = 4                    # photos: 0 / 20 / 40 / 60 mm = machine 0 / 2 / 4 / 6 cm
INVERT_HEIGHTS = True         # darker color -> longer push
FLIP_HORIZONTAL = False
REMOVE_BACKGROUND = False
ENHANCE = True
DRAWING_SHARP_EDGES = True    # drawings: every pin 0 or full push

AGENT_TIMEOUT_S = 10          # machine counts as offline after this
MAX_UPLOAD_MB = 15
MAX_IMAGES = 30               # recent pictures kept in memory
MAX_JOBS = 200


def env(name, default=""):
    return (os.getenv(name) or default).strip().strip('"').strip("'")


AGENT_TOKEN = env("AGENT_TOKEN")
ALLOWED_ORIGINS = [o.strip() for o in env("ALLOWED_ORIGINS", "*").split(",") if o.strip()]
if not AGENT_TOKEN:
    print("WARNING: AGENT_TOKEN is not set. The ESP32 will be refused until you set it.")

# ==================================================
# IN-MEMORY STORAGE
# ==================================================

_lock = threading.RLock()          # protects the three stores below
IMAGES = OrderedDict()             # id -> picture + heightmap
JOBS = OrderedDict()               # id -> "send to machine" request
MACHINE = {}                       # last heartbeat of the ESP32 / agent

_process_lock = threading.Lock()   # image_processor writes to one output folder

app = Flask(__name__, static_folder="static", static_url_path="")
app.config["MAX_CONTENT_LENGTH"] = MAX_UPLOAD_MB * 1024 * 1024


def now():
    return datetime.now(timezone.utc)


def iso(dt):
    return dt.isoformat() if dt else None


def new_id():
    return secrets.token_hex(12)    # 24 characters, like before


def _trim(store, limit):
    while len(store) > limit:
        store.popitem(last=False)   # forget the oldest


@app.after_request
def cors(resp):
    """Lets a copy of the website on another domain use this server."""
    origin = request.headers.get("Origin")
    if origin and ("*" in ALLOWED_ORIGINS or origin in ALLOWED_ORIGINS):
        resp.headers["Access-Control-Allow-Origin"] = origin
        resp.headers["Access-Control-Allow-Headers"] = "Content-Type, X-Agent-Token"
        resp.headers["Access-Control-Allow-Methods"] = "GET, POST, OPTIONS"
    return resp


@app.route("/api/<path:_any>", methods=["OPTIONS"])
def preflight(_any):
    return ("", 204)


@app.route("/healthz")
def healthz():
    return "ok"


# ==================================================
# IMAGE PROCESSING
# ==================================================

def grid_checksum(grid):
    """Same checksum the Arduino computes: sum of all 441 values, 16 bit."""
    return int(np.asarray(grid, dtype=np.uint32).sum()) & 0xFFFF


def make_heightmap(image_bytes, filename, is_drawing):
    sharp = DRAWING_SHARP_EDGES and is_drawing
    levels = 2 if sharp else LEVELS

    folder = tempfile.mkdtemp(prefix="feel2see_")
    path = os.path.join(folder, filename)
    with open(path, "wb") as f:
        f.write(image_bytes)
    try:
        with _process_lock, contextlib.redirect_stdout(io.StringIO()):
            height_map = process_image(
                image_path=path,
                use_background_removal=REMOVE_BACKGROUND,
                grid_rows=GRID_ROWS,
                grid_cols=GRID_COLS,
                max_height_mm=MAX_HEIGHT_MM,
                levels=levels,
                invert_heights=INVERT_HEIGHTS,
                flip_horizontal=FLIP_HORIZONTAL,
                enhance=ENHANCE,
                sharp_edges=sharp,
                is_drawing=is_drawing,
            )
            with open(os.path.join(image_processor.OUTPUT_DIR, "heightmap.h")) as f:
                header = f.read()
    finally:
        try:
            os.remove(path)
            os.rmdir(folder)
        except OSError:
            pass

    grid = np.clip(np.round(height_map / MAX_HEIGHT_MM * 255), 0, 255).astype(np.uint8)
    if FLIP_HORIZONTAL:
        grid = np.fliplr(grid)
    return grid, levels, sharp, header


def image_public(doc, with_grid=False):
    out = {k: doc.get(k) for k in (
        "id", "title", "filename", "source", "rows", "cols", "levels", "max_mm",
        "sharp_edges", "pins_pushed", "pins_full", "checksum")}
    out["created_at"] = iso(doc.get("created_at"))
    if with_grid:
        out["grid"] = doc.get("grid")
    return out


# ==================================================
# WEBSITE API
# ==================================================

@app.route("/")
def index():
    return send_from_directory(app.static_folder, "index.html")


@app.route("/api/images", methods=["POST"])
def upload_image():
    f = request.files.get("image")
    if not f or not f.filename:
        return jsonify(error="No image was sent."), 400
    data = f.read()
    try:
        with Image.open(io.BytesIO(data)) as im:
            im.verify()
    except Exception:
        return jsonify(error="This file is not an image the server can read. Try PNG or JPG."), 400

    source = "draw" if request.form.get("source") == "draw" else "upload"
    title = (request.form.get("title") or "").strip()[:80]
    filename = secure_filename(f.filename) or "image.png"

    try:
        grid, levels, sharp, header = make_heightmap(data, filename, source == "draw")
    except Exception as e:
        return jsonify(error=f"Could not process this image: {e}"), 400

    doc = {
        "id": new_id(),
        "title": title,
        "filename": filename,
        "source": source,
        "created_at": now(),
        "file_bytes": data,
        "content_type": f.mimetype or "image/png",
        "rows": GRID_ROWS,
        "cols": GRID_COLS,
        "levels": levels,
        "max_mm": MAX_HEIGHT_MM,
        "sharp_edges": sharp,
        "grid": grid.tolist(),
        "pins_pushed": int(np.count_nonzero(grid)),
        "pins_full": int(np.count_nonzero(grid == 255)),
        "checksum": grid_checksum(grid),
        "header": header,
    }
    with _lock:
        IMAGES[doc["id"]] = doc
        _trim(IMAGES, MAX_IMAGES)
    return jsonify(image_public(doc, with_grid=True))


@app.route("/api/images")
def list_images():
    limit = min(int(request.args.get("limit", 24)), 100)
    with _lock:
        docs = list(IMAGES.values())[::-1][:limit]
    return jsonify(images=[image_public(d) for d in docs])


@app.route("/api/images/<image_id>")
def get_image(image_id):
    doc = IMAGES.get(image_id)
    if not doc:
        return jsonify(error="Image not found (the server may have restarted)."), 404
    return jsonify(image_public(doc, with_grid=True))


@app.route("/api/images/<image_id>/file")
def get_image_file(image_id):
    doc = IMAGES.get(image_id)
    if not doc:
        return "Not found", 404
    return Response(doc["file_bytes"], mimetype=doc["content_type"],
                    headers={"Cache-Control": "public, max-age=86400"})


@app.route("/api/images/<image_id>/heightmap.h")
def get_header(image_id):
    doc = IMAGES.get(image_id)
    if not doc:
        return "Not found", 404
    return Response(doc.get("header", ""), mimetype="text/plain",
                    headers={"Content-Disposition": "attachment; filename=heightmap.h"})


def machine_status():
    with _lock:
        a = dict(MACHINE)
        queued = sum(1 for j in JOBS.values() if j["status"] == "queued")
    last = a.get("last_seen")
    online = bool(last and now() - last < timedelta(seconds=AGENT_TIMEOUT_S))
    return {
        "agent_online": online,
        "arduino_connected": online and bool(a.get("arduino_connected")),
        "port": a.get("port"),
        "state": a.get("state") if online else "offline",
        "simulated": bool(a.get("simulate")),
        "device": a.get("device", "agent"),
        "last_seen": iso(last),
        "queued": queued,
    }


def job_public(j):
    return {
        "id": j["id"],
        "image_id": j["image_id"],
        "title": j.get("title", ""),
        "status": j.get("status"),
        "row": j.get("row", 0),
        "rows": j.get("rows", GRID_ROWS),
        "message": j.get("message", ""),
        "created_at": iso(j.get("created_at")),
        "started_at": iso(j.get("started_at")),
        "finished_at": iso(j.get("finished_at")),
    }


ACTIVE = ("sent", "loading", "drawing")
FINISHED = ("completed", "failed", "stopped", "cancelled")


@app.route("/api/status")
def status():
    with _lock:
        current = next((j for j in JOBS.values() if j["status"] in ACTIVE), None)
        current = job_public(current) if current else None
    return jsonify(machine=machine_status(), current_job=current)


@app.route("/api/jobs", methods=["POST"])
def create_job():
    data = request.get_json(silent=True) or {}
    image_doc = IMAGES.get(data.get("image_id") or "")
    if not image_doc:
        return jsonify(error="Image not found (the server may have restarted). Create the heightmap again."), 404
    job = {
        "id": new_id(),
        "image_id": image_doc["id"],
        "title": image_doc.get("title") or image_doc.get("filename"),
        "status": "queued",
        "row": 0,
        "rows": image_doc.get("rows", GRID_ROWS),
        "message": "Waiting for the machine",
        "created_at": now(),
        "stop_requested": False,
    }
    with _lock:
        JOBS[job["id"]] = job
        _trim(JOBS, MAX_JOBS)
    return jsonify(job=job_public(job), machine=machine_status())


@app.route("/api/jobs/<job_id>")
def get_job(job_id):
    j = JOBS.get(job_id)
    if not j:
        return jsonify(error="Job not found."), 404
    return jsonify(job=job_public(j), machine=machine_status())


@app.route("/api/jobs/<job_id>/stop", methods=["POST"])
def stop_job(job_id):
    with _lock:
        j = JOBS.get(job_id)
        if not j:
            return jsonify(error="Job not found."), 404
        if j["status"] == "queued":
            j.update(status="cancelled", message="Cancelled", finished_at=now())
        elif j["status"] in ACTIVE:
            j.update(stop_requested=True, message="Stopping…")
        return jsonify(job=job_public(j))


# ==================================================
# MACHINE API  (the ESP32, or agent.py on a laptop)
# ==================================================

@app.route("/api/agent/heartbeat", methods=["POST"])
def agent_heartbeat():
    """
    The ESP32 calls this every ~2 s with its state. The answer can contain
    a new heightmap to draw, or a stop request for the current one.
    """
    if not AGENT_TOKEN or request.headers.get("X-Agent-Token") != AGENT_TOKEN:
        return jsonify(error="Wrong or missing agent token."), 401

    hb = request.get_json(silent=True) or {}
    reply = {"stop": False}

    with _lock:
        MACHINE.update(
            last_seen=now(),
            arduino_connected=bool(hb.get("arduino_connected")),
            port=hb.get("port"),
            state=hb.get("state", "idle"),
            simulate=bool(hb.get("simulate")),
            device=hb.get("device", "agent"),
        )

        # 1. Progress of the job the machine is working on
        rep = hb.get("job") or {}
        job = JOBS.get(rep.get("id") or "")
        if job and job["status"] not in FINISHED:
            status_ = rep.get("status", job["status"])
            job.update(
                status=status_,
                row=int(rep.get("row", job.get("row", 0)) or 0),
                rows=int(rep.get("rows", job.get("rows", GRID_ROWS)) or GRID_ROWS),
                message=rep.get("message", ""),
            )
            if status_ == "drawing" and not job.get("started_at"):
                job["started_at"] = now()
            if status_ in FINISHED:
                job["finished_at"] = now()
            reply["stop"] = bool(job.get("stop_requested"))

        # 2. Jobs the machine lost (for example after it restarted)
        if not rep and not hb.get("busy"):
            for j in JOBS.values():
                if j["status"] in ACTIVE and j.get("sent_at") and now() - j["sent_at"] > timedelta(seconds=30):
                    j.update(status="failed", message="The machine lost this job (it restarted?)",
                             finished_at=now())

        # 3. Give the next picture if the machine is free
        if hb.get("arduino_connected") and not hb.get("busy") and not rep.get("id"):
            nxt = next((j for j in JOBS.values() if j["status"] == "queued"), None)
            if nxt:
                img = IMAGES.get(nxt["image_id"])
                if not img:
                    nxt.update(status="failed", message="Picture no longer on the server",
                               finished_at=now())
                else:
                    nxt.update(status="sent", sent_at=now(), message="Sent to the machine")
                    job_out = {
                        "id": nxt["id"],
                        "title": nxt.get("title", ""),
                        "rows": img["rows"],
                        "cols": img["cols"],
                        "checksum": img["checksum"],
                    }
                    if hb.get("hex"):
                        # ESP32: the map as one hex string (882 characters),
                        # exactly the format of the Arduino's MAP command
                        flat = [v for row in img["grid"] for v in row]
                        job_out["hex"] = bytes(flat).hex().upper()
                    else:
                        job_out["grid"] = img["grid"]     # agent.py
                    reply["job"] = job_out
    return jsonify(reply)


if __name__ == "__main__":
    port = int(env("PORT", "5000"))
    print(f"\nFeel2See server running at http://127.0.0.1:{port}\n")
    app.run(host="0.0.0.0", port=port, debug=False, threaded=True)
