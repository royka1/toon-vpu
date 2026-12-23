#!/usr/bin/env python3
"""Show a Ring doorbell or camera on a Toon 1 when somebody rings or moves.

The video goes to the Toon as it is, without transcoding, so this can run on
almost anything: a Raspberry Pi, a NAS, an old laptop. Only a camera whose
fisheye picture you want straightened, or whose video the Toon can't play, is
converted on this computer.

You need:
  - ring-mqtt, logged in to your Ring account, and its MQTT broker
    https://github.com/tsightler/ring-mqtt
  - a Toon 1 with freetoon and vpu_stream v1.6 or later
  - on this computer: sudo apt install python3-paho-mqtt ffmpeg

Start with:
  python3 ring-to-toon.py setup      asks a few questions and finds your cameras
  python3 ring-to-toon.py test       shows a camera on the Toon right now
  python3 ring-to-toon.py            waits for the doorbell or motion
  python3 ring-to-toon.py service    starts it automatically with the computer

Your settings are kept in a file of their own, not in this script. "setup" says
where, and you can change them there or by running "setup" again.
"""

import argparse
import configparser
import getpass
import json
import logging
import math
import os
import queue
import re
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import quote

DEFAULT_CONFIG = os.path.join(os.path.expanduser("~"), ".config", "ring-to-toon.ini")

# Converted video: what the Toon's video chip plays without help from its CPU.
# The Toon stretches it to its 800x480 screen.
OUT_W, OUT_H = 720, 480
SCREEN_ASPECT = 800 / 480

# Used for a camera with "fisheye = yes". They fit a Ring doorbell with a
# 1280x720 picture; other models can need other values.
FISHEYE_LENS = 216
FISHEYE_VIEW = 124

# A camera that sends nothing for this long is started again (seconds).
NO_VIDEO = 20

# The first of these that ffmpeg has is used for converting.
ENCODERS = {
    "libx264": ["-preset", "veryfast", "-tune", "zerolatency", "-profile:v", "baseline",
                "-threads:v", "1", "-pix_fmt", "yuv420p"],
    "h264_rkmpp": ["-profile:v", "baseline", "-coder", "cavlc", "-8x8dct", "0", "-pix_fmt", "nv12"],
    "libopenh264": ["-profile:v", "constrained_baseline", "-pix_fmt", "yuv420p"],
}

TOON_SETTINGS = """On the Toon, go to Settings > Smart Home & Integrations > VPU Video. Set
    Enable on, Mode to TCP and Codec to H.264. Then save."""

log = logging.getLogger("ring-to-toon")


class Problem(Exception):
    """Something the user can fix; the text says what to do."""


# --------------------------------------------------------------------------
# Settings
# --------------------------------------------------------------------------

CONFIG_HEADER = """\
# Settings of ring-to-toon.py, made by "ring-to-toon.py setup".
# After a change here, restart ring-to-toon.py.
#
# This file can hold passwords: don't share it.
#
# Per camera:
#   on_doorbell    yes: show it when somebody presses its button
#   on_motion      yes: show it when it sees motion
#   show           show this other camera instead (its name; empty: itself)
#   convert        yes: convert the video on this computer, for a camera whose
#                  video the Toon can't play
#   fisheye        yes: straighten the picture. This converts the video too
#   fisheye_lens   how strongly to straighten: more if straight lines still
#                  bulge outwards, less if they bend inwards
#   fisheye_view   how much of the scene to show, in degrees: less zooms in
#   size           size of the camera's own picture

"""


class Camera:
    def __init__(self, name, section):
        self.name = name
        self.id = section.get("id", "").strip()
        self.on_doorbell = section.getboolean("on_doorbell", False)
        self.on_motion = section.getboolean("on_motion", False)
        self.show = section.get("show", "").strip()
        self.convert = section.getboolean("convert", False)
        self.fisheye = section.getboolean("fisheye", False)
        self.lens = section.getfloat("fisheye_lens", FISHEYE_LENS)
        self.view = section.getfloat("fisheye_view", FISHEYE_VIEW)
        size = section.get("size", "1280x720")
        m = re.fullmatch(r"\s*(\d+)\s*x\s*(\d+)\s*", size)
        if not m or not int(m[1]) or not int(m[2]):
            raise ValueError(f"size = {size}: this should look like 1280x720")
        self.width, self.height = int(m[1]), int(m[2])
        if not self.id:
            raise ValueError("id is missing")
        if not 10 <= self.view <= 170:
            raise ValueError("fisheye_view must be between 10 and 170")
        if not 10 <= self.lens <= 360:
            raise ValueError("fisheye_lens must be between 10 and 360")


class Settings:
    """The settings file. Everything has a default except the Toon's address."""

    def __init__(self, path):
        self.path = path
        self.ini = configparser.ConfigParser(interpolation=None)
        self.ini.read_dict({
            "toon": {"address": "", "video_port": "5000", "control_port": "8765", "token": ""},
            "ring-mqtt": {"address": "127.0.0.1", "video_port": "8554",
                          "video_user": "", "video_password": ""},
            "mqtt": {"address": "127.0.0.1", "port": "1883", "user": "", "password": "",
                     "topic": "ring"},
            "general": {"seconds": "40"},
        })

    def load(self):
        try:
            with open(self.path, encoding="utf-8") as f:
                self.ini.read_file(f)
        except FileNotFoundError:
            raise Problem(f"There are no settings yet ({self.path}).\n"
                          f"Run this first: {self.command('setup')}") from None
        except (OSError, configparser.Error) as e:
            raise Problem(f"Can't read the settings: {e}") from None
        return self

    def save(self):
        folder = os.path.dirname(os.path.abspath(self.path))
        os.makedirs(folder, exist_ok=True)
        tmp = self.path + ".new"
        # Only readable for this user: it can hold passwords.
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(CONFIG_HEADER)
            self.ini.write(f)
        os.replace(tmp, self.path)

    def command(self, name=""):
        """What to type to run this script with these settings."""
        words = ["python3", sys.argv[0]]
        if self.path != DEFAULT_CONFIG:
            words += ["--config", self.path]
        return " ".join(words + [name]).strip()

    def text(self, section, key):
        return self.ini.get(section, key).strip()

    def number(self, section, key):
        try:
            return self.ini.getint(section, key)
        except ValueError:
            raise Problem(f"In {self.path}, [{section}] {key} should be a number.") from None

    def cameras(self):
        cams = {}
        for s in self.ini.sections():
            if s.startswith("camera "):
                name = s[len("camera "):].strip()
                try:
                    cams[name] = Camera(name, self.ini[s])
                except ValueError as e:
                    raise Problem(f"In {self.path}, [{s}]: {e}") from None
        for c in cams.values():
            if c.show and c.show not in cams:
                raise Problem(f'In {self.path}, [camera {c.name}] shows "{c.show}", '
                              f"but there is no camera with that name.\n"
                              f"Your cameras: {', '.join(cams)}")
        return cams

    def video_url(self, cam_id):
        user = self.text("ring-mqtt", "video_user")
        login = ""
        if user:
            login = f'{quote(user, safe="")}:{quote(self.text("ring-mqtt", "video_password"), safe="")}@'
        return (f'rtsp://{login}{self.text("ring-mqtt", "address")}:'
                f'{self.number("ring-mqtt", "video_port")}/{cam_id}_live')


# --------------------------------------------------------------------------
# The Toon
# --------------------------------------------------------------------------

def toon_request(settings, action, timeout=5):
    """Ask the Toon to show or hide the video. Returns the HTTP status."""
    url = f'http://{settings.text("toon", "address")}:{settings.number("toon", "control_port")}/{action}'
    req = urllib.request.Request(url)
    if settings.text("toon", "token"):
        req.add_header("X-Doorbell-Token", settings.text("toon", "token"))
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status
    except urllib.error.HTTPError as e:
        return e.code


def toon_show(settings, show):
    """Like toon_request, but only complains in the log."""
    action = "show" if show else "hide"
    try:
        status = toon_request(settings, action)
    except OSError as e:
        log.warning("The Toon didn't answer to '%s': %s", action, e)
        return
    if status == 401:
        log.warning("The Toon wants a token. Put the text of /mnt/data/doorbell.token on the "
                    "Toon in the settings, as [toon] token")
    elif status != 200:
        log.warning("The Toon answered '%s' with error %s", action, status)


def find_toons(port):
    """Look for Toons in this computer's own network. Returns addresses."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))     # sends nothing, only picks the network
        mine = s.getsockname()[0]
    except OSError:
        return []
    finally:
        s.close()

    def ask(ip):
        try:
            socket.create_connection((ip, port), 1).close()
            with urllib.request.urlopen(f"http://{ip}:{port}/status", timeout=3) as r:
                return ip if b'"ok"' in r.read(200) else None
        except urllib.error.HTTPError as e:
            return ip if e.code == 401 else None
        except (OSError, ValueError):
            return None

    net = mine.rsplit(".", 1)[0]
    with ThreadPoolExecutor(64) as pool:
        return [ip for ip in pool.map(ask, (f"{net}.{i}" for i in range(1, 255))) if ip]


# --------------------------------------------------------------------------
# Video
# --------------------------------------------------------------------------

def hide_login(text):
    """Leave passwords in addresses out of the log."""
    return re.sub(r"://[^/@\s]+@", "://", text)


def find_encoder():
    """The first H.264 encoder that ffmpeg has, or None."""
    try:
        out = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True,
                             text=True, timeout=20).stdout
    except (OSError, subprocess.TimeoutExpired):
        return None
    have = {line.split()[1] for line in out.splitlines() if len(line.split()) > 1}
    return next((e for e in ENCODERS if e in have), None)


def probe(url):
    """Ask what kind of video a camera sends."""
    cmd = ["ffprobe", "-v", "error", "-rtsp_transport", "tcp", "-allowed_media_types", "video",
           "-select_streams", "v:0", "-show_entries",
           "stream=codec_name,profile,width,height,avg_frame_rate", "-of", "json", url]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=45)
    except subprocess.TimeoutExpired:
        raise Problem("no video within 45 seconds") from None
    try:
        s = json.loads(r.stdout)["streams"][0]
        s["width"], s["height"] = int(s["width"]), int(s["height"])
        if not s["width"] or not s["height"]:
            raise ValueError
        return s
    except (ValueError, KeyError, IndexError):
        lines = hide_login(r.stderr).strip().splitlines()
        raise Problem(lines[-1] if lines else "no video") from None


def why_not_direct(s):
    """Why the Toon can't play this video as it is; an empty text if it can."""
    w, h = s["width"], s["height"]
    profile = s.get("profile", "")
    if s.get("codec_name") != "h264":
        return f'it is {s.get("codec_name", "unknown").upper()} video, not H.264'
    small = w <= 720 and math.ceil(w / 16) * math.ceil(h / 16) <= 1620
    if "Baseline" in profile:
        return "" if small else "Baseline video wider than 720 pixels is too large for it"
    if profile == "Main":
        return "" if small or (w <= 1280 and h <= 720) else "it is larger than 1280x720"
    return f"it is H.264 {profile} profile, and it only plays Main and Baseline"


def picture_filter(cam):
    """The ffmpeg filter that makes a camera's picture fit the Toon."""
    if cam.fisheye:
        v_lens = min(cam.lens * cam.height / cam.width, 360)
        v_view = 2 * math.degrees(math.atan(math.tan(math.radians(cam.view / 2)) / SCREEN_ASPECT))
        return (f"v360=input=fisheye:ih_fov={cam.lens:.1f}:iv_fov={v_lens:.1f}:output=flat:"
                f"h_fov={cam.view:.1f}:v_fov={v_view:.1f}:w={OUT_W}:h={OUT_H}:interp=linear,setsar=1")
    aspect = cam.width / cam.height
    if SCREEN_ASPECT <= aspect <= 1.8:
        # Widescreen: cut a little off the sides, and it fills the screen.
        return f"crop=w='min(iw,ih*{SCREEN_ASPECT:.4f})':h=ih,scale={OUT_W}:{OUT_H},setsar=1"
    # Another shape: show all of it, with black bars.
    w = min(OUT_W, 2 * round(OUT_W * aspect / SCREEN_ASPECT / 2))
    h = min(OUT_H, 2 * round(OUT_H * SCREEN_ASPECT / aspect / 2))
    return f"scale={w}:{h},pad={OUT_W}:{OUT_H}:(ow-iw)/2:(oh-ih)/2,setsar=1"


def ffmpeg_command(settings, cam, encoder):
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin",
           "-rtsp_transport", "tcp", "-allowed_media_types", "video",
           "-fflags", "nobuffer", "-flags", "low_delay", "-i", settings.video_url(cam.id),
           "-map", "0:v:0"]
    if cam.convert or cam.fisheye:
        cmd += ["-vf", picture_filter(cam), "-c:v", encoder, *ENCODERS[encoder],
                "-b:v", "1500k", "-maxrate", "1500k", "-bufsize", "1000k", "-g", "30", "-bf", "0"]
    else:
        cmd += ["-c:v", "copy"]
    # The Toon can only start at a picture with these headers in front of it.
    return cmd + ["-bsf:v", "dump_extra=freq=keyframe", "-flush_packets", "1", "-f", "h264", "pipe:1"]


class Sender(threading.Thread):
    """Gets the video of one camera with ffmpeg and sends it to the Toon."""

    def __init__(self, settings, cam, encoder):
        super().__init__(daemon=True)
        self.settings, self.cam, self.encoder = settings, cam, encoder
        self.error = ""             # why it stopped
        self.sent = 0               # bytes
        self.shown = False          # whether we asked the Toon to show it
        self.last_data = time.monotonic()
        self.stopping = threading.Event()
        self.sock = None
        self.proc = None

    def run(self):
        try:
            self._send()
        except Problem as e:
            self.error = str(e)
        except Exception as e:      # noqa: BLE001  keep waiting for the next event
            self.error = f"unexpected problem: {e!r}"
        finally:
            self._close()

    def _send(self):
        try:
            self.proc = subprocess.Popen(ffmpeg_command(self.settings, self.cam, self.encoder),
                                         stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        except OSError as e:
            raise Problem(f"Can't start ffmpeg: {e}") from None
        errors = []
        reader = threading.Thread(target=self._read_errors, args=(self.proc.stderr, errors), daemon=True)
        reader.start()

        while not self.stopping.is_set():
            data = os.read(self.proc.stdout.fileno(), 65536)
            if not data or self.stopping.is_set():
                break
            self.last_data = time.monotonic()
            if not self.sock:
                # Only now there is something to see. Ask before sending, so
                # that the Toon doesn't miss the first complete picture.
                self._connect()
                self.shown = True
                toon_show(self.settings, True)
            try:
                self.sock.sendall(data)
            except socket.timeout:
                raise Problem("The Toon stopped taking video. Is something else sending "
                              "video to it?") from None
            except OSError as e:
                raise Problem(f"The Toon closed the connection ({e})") from None
            self.sent += len(data)
        if not self.stopping.is_set():
            reader.join(2)
            raise Problem("The video from ring-mqtt " + ("stopped" if self.sent else "didn't start")
                          + (f": {errors[-1]}" if errors else ""))

    def _connect(self):
        addr = self.settings.text("toon", "address"), self.settings.number("toon", "video_port")
        try:
            self.sock = socket.create_connection(addr, 5)
        except OSError as e:
            raise Problem(f"The Toon doesn't accept video ({addr[0]}, port {addr[1]}: {e}). Is it "
                          "on, and is video enabled in its settings, with Mode on TCP?") from None
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        # Hold no more than about a second of video if the Toon can't keep up.
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 65536)
        self.sock.settimeout(10)

    @staticmethod
    def _read_errors(pipe, errors):
        for line in pipe:
            line = hide_login(line.decode("utf-8", "replace")).strip()
            if line:
                errors.append(line)
                del errors[:-20]
                log.debug("ffmpeg: %s", line)

    def _close(self):
        p = self.proc
        if p:
            p.terminate()
            p.stdout.close()        # or it can't write the rest, and hangs
            try:
                p.wait(3)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
        if self.sock:
            self.sock.close()

    def _end_ffmpeg(self):
        p = self.proc
        if p and p.poll() is None:
            p.terminate()           # also ends the read in _send()

    def check(self):
        if self.is_alive() and time.monotonic() - self.last_data > NO_VIDEO:
            log.debug("no data for %s seconds, ending ffmpeg", NO_VIDEO)
            self._end_ffmpeg()

    def stop(self):
        self.stopping.set()
        if self.sock:
            try:
                self.sock.shutdown(socket.SHUT_RDWR)    # ends a send that hangs
            except OSError:
                pass
        for _ in range(40):
            self._end_ffmpeg()
            self.join(0.2)
            if not self.is_alive():
                break


class Viewer:
    """Shows one camera at a time on the Toon, for a limited time."""

    def __init__(self, settings, encoder):
        self.settings, self.encoder = settings, encoder
        self.seconds = settings.number("general", "seconds")
        self.cam = self.sender = None
        self.until = self.retry_at = 0
        self.visible = False
        self.last_error = ""

    def show(self, cam, again=False):
        """again: also bring it back if somebody closed it on the Toon."""
        self.until = time.monotonic() + self.seconds
        if self.cam is cam:
            log.info("Already showing %s: %s seconds more", cam.name, self.seconds)
            if again and self.sender and self.sender.sent:
                toon_show(self.settings, True)
            return
        self._end_sender()
        self.cam = cam
        self.last_error = ""
        self.visible = False
        self._start()

    def _end_sender(self):
        if self.sender:
            self.sender.stop()
            if self.sender.shown:
                toon_show(self.settings, False)     # back to its own screen
            self.sender = None

    def _start(self):
        how = "straightened" if self.cam.fisheye else "converted" if self.cam.convert else "as it is"
        log.info("Showing %s for %s seconds, %s", self.cam.name, self.seconds, how)
        self.sender = Sender(self.settings, self.cam, self.encoder)
        self.sender.start()

    def check(self):
        """Call this about every second: stops in time, and retries."""
        if not self.cam:
            return
        now = time.monotonic()
        if self.sender and self.sender.sent and not self.visible:
            # The time counts from the first picture.
            self.visible = True
            self.until = max(self.until, now + self.seconds)
        if now >= self.until:
            self.stop()
        elif self.sender and not self.sender.is_alive():
            self.last_error = self.sender.error
            log.warning("%s Trying again.", re.sub(r"([^.?!])$", r"\1.", self.last_error))
            self._end_sender()
            self.retry_at = now + 3
        elif self.sender:
            self.sender.check()
        elif now >= self.retry_at:
            self._start()

    def stop(self):
        if self.cam:
            self._end_sender()
            log.info("Stopped showing %s", self.cam.name)
        self.cam = None


# --------------------------------------------------------------------------
# MQTT
# --------------------------------------------------------------------------

def mqtt_client(settings, on_connect, on_message):
    try:
        import paho.mqtt.client as mqtt
    except ImportError:
        raise Problem("The Python module paho-mqtt is missing. Install it with:\n"
                      "  sudo apt install python3-paho-mqtt\n"
                      "or, on another system:  python3 -m pip install paho-mqtt") from None
    if hasattr(mqtt, "CallbackAPIVersion"):         # paho-mqtt 2
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    else:
        client = mqtt.Client()
    if settings.text("mqtt", "user"):
        client.username_pw_set(settings.text("mqtt", "user"), settings.text("mqtt", "password") or None)

    def connected(c, _userdata, _flags, code, _properties=None):
        on_connect(c, "" if code == 0 else mqtt.connack_string(code) if isinstance(code, int) else str(code))

    client.on_connect = connected
    client.on_message = lambda _c, _userdata, msg: on_message(msg)
    return client


def find_cameras(settings, wait=45):
    """Ask ring-mqtt which cameras there are.

    Returns {id: {"name", "doorbell", "topic"}}. ring-mqtt only tells the names
    after it starts or when Home Assistant does, so this says that it did.
    """
    found, result, lock = {}, queue.Queue(), threading.Lock()
    news = [time.monotonic()]

    def on_connect(client, error):
        result.put(error)
        if not error:
            client.subscribe([("homeassistant/binary_sensor/+/+/config", 0), ("+/+/camera/+/+/state", 0)])

    def on_message(msg):
        parts = msg.topic.split("/")
        name = topic = None
        if parts[0] == "homeassistant":
            try:
                d = json.loads(msg.payload)
                topic = d["state_topic"].split("/")
                name = d["device"]["name"]
            except (ValueError, KeyError, TypeError, AttributeError):
                return
        else:
            topic = parts
        if len(topic) != 6 or topic[2] != "camera" or topic[4] not in ("motion", "ding"):
            return
        with lock:
            cam = found.setdefault(topic[3], {"name": "", "doorbell": False, "topic": topic[0]})
            if (name and not cam["name"]) or (topic[4] == "ding" and not cam["doorbell"]):
                news[0] = time.monotonic()
            cam["name"] = cam["name"] or name or ""
            cam["doorbell"] = cam["doorbell"] or topic[4] == "ding"

    client = mqtt_client(settings, on_connect, on_message)
    host, port = settings.text("mqtt", "address"), settings.number("mqtt", "port")
    try:
        client.connect(host, port, 30)
    except OSError as e:
        raise Problem(f"can't connect to {host}, port {port}: {e}") from None
    client.loop_start()
    try:
        try:
            error = result.get(timeout=10)
        except queue.Empty:
            error = "no answer"
        if error:
            raise Problem(f"the MQTT broker says: {error}")
        client.publish("homeassistant/status", "online")
        end = time.monotonic() + wait
        while time.monotonic() < end:
            time.sleep(0.5)
            with lock:
                named = any(c["name"] for c in found.values())
                if named and time.monotonic() - news[0] > 6:
                    break
    finally:
        client.disconnect()
        client.loop_stop()
    for cam_id, cam in found.items():
        cam["name"] = " ".join(re.sub(r"[\[\]]", " ", cam["name"]).split()) or f"Camera {cam_id}"
    return found


# --------------------------------------------------------------------------
# Commands
# --------------------------------------------------------------------------

def need_ffmpeg():
    if not shutil.which("ffmpeg") or not shutil.which("ffprobe"):
        raise Problem("ffmpeg is missing. Install it with:  sudo apt install ffmpeg")


def need_encoder(cams):
    """Which encoder to use, if one of these cameras has to be converted."""
    names = [c.name for c in cams if c.convert or c.fisheye]
    encoder = find_encoder() if names else None
    if names and not encoder:
        raise Problem(f"{', '.join(names)} has to be converted, but this ffmpeg can't make H.264 "
                      f"video. It needs one of: {', '.join(ENCODERS)}")
    return encoder


def cmd_run(settings):
    need_ffmpeg()
    if not settings.text("toon", "address"):
        raise Problem(f"The Toon's address is missing. Run: {settings.command('setup')}")
    cams = settings.cameras()
    if not any(c.on_doorbell or c.on_motion for c in cams.values()):
        raise Problem("No camera is set to be shown on the doorbell or on motion. "
                      f"Run: {settings.command('setup')}")
    by_id = {c.id: c for c in cams.values()}
    shown = {cams[c.show] if c.show else c for c in cams.values() if c.on_doorbell or c.on_motion}
    viewer = Viewer(settings, need_encoder(shown))
    events = queue.Queue()
    base = settings.text("mqtt", "topic")

    def on_connect(client, error):
        if error:
            log.error("The MQTT broker refuses the connection: %s", error)
            return
        client.subscribe([(f"{base}/+/camera/+/motion/state", 0), (f"{base}/+/camera/+/ding/state", 0)])
        log.info("Connected. Waiting for the doorbell or motion.")

    def on_message(msg):
        parts = msg.topic.split("/")
        # A retained message is about something that happened earlier.
        if not msg.retain and len(parts) == 6 and msg.payload.strip().upper() == b"ON":
            events.put((parts[3], parts[4]))

    for c in cams.values():
        when = [w for w, on in (("doorbell", c.on_doorbell), ("motion", c.on_motion)) if on]
        if when:
            log.info("%s: on %s, show %s", c.name, " and ".join(when), c.show or "it")

    client = mqtt_client(settings, on_connect, on_message)
    # Don't give up if the broker or the network isn't there yet, for example
    # because this computer has just started.
    host, port = settings.text("mqtt", "address"), settings.number("mqtt", "port")
    while True:
        try:
            client.connect(host, port, 60)
            break
        except OSError as e:
            log.warning("Can't connect to the MQTT broker (%s, port %s): %s. Trying again.", host, port, e)
            time.sleep(10)
    client.loop_start()
    try:
        while True:
            try:
                cam_id, kind = events.get(timeout=1 if viewer.cam else 3600)
            except queue.Empty:
                viewer.check()
                continue
            cam = by_id.get(cam_id)
            what = "Doorbell" if kind == "ding" else "Motion"
            if not cam:
                log.info("%s: camera %s isn't in the settings", what, cam_id)
            elif cam.on_doorbell if kind == "ding" else cam.on_motion:
                log.info("%s: %s", what, cam.name)
                viewer.show(cams[cam.show] if cam.show else cam, again=kind == "ding")
            viewer.check()
    finally:
        viewer.stop()
        client.disconnect()
        client.loop_stop()


def cmd_test(settings, name):
    need_ffmpeg()
    cams = settings.cameras()
    if not cams:
        raise Problem(f"There are no cameras in the settings. Run: {settings.command('setup')}")
    if name:
        cam = next((c for c in cams.values() if name.lower() in (c.name.lower(), c.id.lower())), None)
        if not cam:
            raise Problem(f'There is no camera "{name}". Your cameras: {", ".join(cams)}')
    elif len(cams) == 1:
        cam = next(iter(cams.values()))
    else:
        cam = choose("Which camera?", list(cams.values()), lambda c: c.name)
    viewer = Viewer(settings, need_encoder([cam]))
    print("Look at the Toon. A Ring camera needs a few seconds to start. Ctrl+C stops the test.")
    viewer.show(cam)
    sent, error = 0, ""
    try:
        while viewer.cam:
            time.sleep(0.5)
            if viewer.sender:
                sent = max(sent, viewer.sender.sent)
            viewer.check()
    except KeyboardInterrupt:
        print()
    finally:
        error = viewer.last_error
        viewer.stop()
    if not sent:
        raise Problem("No video was sent to the Toon." + (f"\n{error}" if error else ""))
    print(f"""
{sent // 1024} kB of video was sent. If the Toon didn't show it:
  - {TOON_SETTINGS}
  - The Toon needs vpu_stream v1.6 or later.""")


def cmd_service(settings):
    """Prints a systemd service; the explanation goes to the terminal."""
    settings.cameras()
    script, config = os.path.abspath(__file__), os.path.abspath(settings.path)
    for path in (script, config, sys.executable):
        if re.search(r'[\s"\'\\%$]', path):
            raise Problem(f"Please move it to a folder without spaces or special characters: {path}")
    print(f"""[Unit]
Description=Show Ring cameras on the Toon
Wants=network-online.target
After=network-online.target

[Service]
User={getpass.getuser()}
ExecStart={sys.executable} {script} --config {config}
Restart=always
RestartSec=10

[Install]
WantedBy=multi-user.target""")
    if sys.stdout.isatty():
        me = f"python3 {script} --config {config}"
        print(f"""
That is the service. To install and start it, run these two commands:

  {me} service | sudo tee /etc/systemd/system/ring-to-toon.service
  sudo systemctl enable --now ring-to-toon

To see what it does:         journalctl -fu ring-to-toon
After changing settings:     sudo systemctl restart ring-to-toon
To remove it:                sudo systemctl disable --now ring-to-toon""", file=sys.stderr)


# --------------------------------------------------------------------------
# Setup
# --------------------------------------------------------------------------

def ask(question, default=""):
    answer = input(f"{question} [{default}]: " if default else f"{question}: ").strip()
    return answer or default


def ask_number(question, default):
    while True:
        answer = ask(question, str(default))
        if answer.isdigit() and int(answer):
            return answer
        print("  Please type a number.")


def yes_no(question, default):
    while True:
        answer = input(f"{question} [{'Y/n' if default else 'y/N'}]: ").strip().lower()
        if not answer:
            return default
        if answer in ("y", "yes", "j", "ja"):
            return True
        if answer in ("n", "no", "nee"):
            return False
        print("  Please type y or n.")


def choose(question, options, label):
    for i, o in enumerate(options, 1):
        print(f"  {i}. {label(o)}")
    while True:
        answer = input(f"{question} [1-{len(options)}]: ").strip()
        if answer.isdigit() and 1 <= int(answer) <= len(options):
            return options[int(answer) - 1]


def setup_toon(settings):
    ini = settings.ini["toon"]
    while True:
        address = ask("Address of the Toon, such as 192.168.1.20 (Enter: search for it)", ini["address"])
        if not address:
            print("  Searching your network...")
            found = find_toons(settings.number("toon", "control_port"))
            if not found:
                print("  No Toon with freetoon found. You can see the address in the Toon's "
                      "network settings.")
                continue
            address = found[0] if len(found) == 1 else choose("Which one?", found, str)
        ini["address"] = address
        try:
            status = toon_request(settings, "status")
            if status == 401:
                print("  This Toon wants a token: the text in /mnt/data/doorbell.token on the Toon.")
                ini["token"] = ask("Token")
                status = toon_request(settings, "status")
            if status == 200:
                print(f"  OK, the Toon at {address} answers.")
                return
            print(f"  The Toon at {address} answers with error {status}.")
        except (OSError, ValueError) as e:
            print(f"  No answer from {address}: {e}")
        if yes_no("Use this address anyway?", False):
            return
        ini["address"] = ""


def setup_mqtt(settings):
    ring, mqtt = settings.ini["ring-mqtt"], settings.ini["mqtt"]
    while True:
        old = ring["address"]
        ring["address"] = ask("Address of the computer with ring-mqtt (127.0.0.1 is this one)", old)
        same = mqtt["address"] == old
        mqtt["address"] = ask("Address of the MQTT broker", ring["address"] if same else mqtt["address"])
        mqtt["port"] = ask_number("Port of the MQTT broker", mqtt["port"])
        user = ask("MQTT user name (- for none)", mqtt["user"] or "-")
        mqtt["user"] = "" if user == "-" else user
        if mqtt["user"]:
            keep = " (Enter: keep the current one)" if mqtt["password"] else ""
            mqtt["password"] = getpass.getpass(f"MQTT password{keep}: ") or mqtt["password"]
        else:
            mqtt["password"] = ""
        print("  Asking ring-mqtt for your cameras. This can take 45 seconds...")
        try:
            found = find_cameras(settings)
        except Problem as e:
            print(f"  That didn't work: {e}")
            continue
        if found:
            return found
        print("  The broker works, but ring-mqtt didn't name any cameras.\n"
              "  Is ring-mqtt running, logged in, and using this same broker?")
        if not yes_no("Try again?", True):
            raise Problem("Setup stopped; nothing was saved.")


def setup_video(settings, cam_id, name, section):
    """Look at the camera's video and decide whether it has to be converted."""
    ring = settings.ini["ring-mqtt"]
    print(f"  Looking at the video of {name}...")
    tries = 0
    while True:
        try:
            info = probe(settings.video_url(cam_id))
            break
        except Problem as e:
            tries += 1
            if "404" in str(e) and tries % 4:
                time.sleep(3)       # it was stopped a moment ago, for example
                continue
            print(f"  No video from {name}: {e}")
            if "401" in str(e) or "nauthorized" in str(e):
                print("  ring-mqtt has a user name and password for its video "
                      "(livestream_user and livestream_pass).")
                ring["video_user"] = ask("Video user name", ring["video_user"])
                ring["video_password"] = getpass.getpass("Video password: ")
                continue
            if "404" in str(e):
                print("  ring-mqtt answers, but it has no video of this camera. Does live view work "
                      "in the Ring app?")
            else:
                print(f'  Is port {ring["video_port"]} of ring-mqtt reachable from here? In Docker or '
                      "Home Assistant\n  it has to be opened in the settings of ring-mqtt.")
            if not yes_no("Try again?", True):
                print("  Skipped: the video goes to the Toon as it is.")
                return
    section["size"] = f'{info["width"]}x{info["height"]}'
    reason = why_not_direct(info)
    codec = info["codec_name"].upper().replace("H264", "H.264")
    print(f'  {section["size"]}, {codec} {info.get("profile", "")}: '
          + (f"the Toon can't play this directly, because {reason}." if reason
             else "the Toon can play this as it is."))
    can_convert = find_encoder() is not None
    section["convert"] = "no"
    if reason:
        if not can_convert:
            print(f"  This ffmpeg can't convert it either: it needs one of {', '.join(ENCODERS)}.")
        elif yes_no("Convert it on this computer? Without this, it won't work", True):
            section["convert"] = "yes"
    if can_convert:
        straight = yes_no("Straighten its fisheye picture? This converts the video on this computer",
                          section.get("fisheye", "no") == "yes")
        section["fisheye"] = "yes" if straight else "no"
        if straight:
            section.setdefault("fisheye_lens", str(FISHEYE_LENS))
            section.setdefault("fisheye_view", str(FISHEYE_VIEW))


def setup_cameras(settings, found):
    ini = settings.ini
    cams = sorted(found.items(), key=lambda c: (not c[1]["doorbell"], c[1]["name"].lower()))
    print(f"  Found {len(cams)}: " + ", ".join(c["name"] for _, c in cams))
    ini["mqtt"]["topic"] = cams[0][1]["topic"]

    # Keep what was set before, also if a camera got another name in the Ring app.
    before = {}
    for s in [s for s in ini.sections() if s.startswith("camera ")]:
        old = dict(ini[s])
        before[old.get("id", "").strip()] = (s[len("camera "):].strip(), old)
        ini.remove_section(s)
    names, used = {}, {n for i, (n, _) in before.items() if i not in found}
    for cam_id, cam in cams:
        name = cam["name"]
        if name in used:
            name = f"{name} {cam_id}"
        used.add(name)
        names[cam_id] = name
    renamed = {old: names.get(i, old) for i, (old, _) in before.items()}

    sections = {}
    for cam_id, (name, s) in before.items():
        if cam_id not in found:
            print(f"  {name} wasn't found this time. Its settings are kept.")
            s["show"] = renamed.get(s.get("show", ""), "")
            sections[name] = s
    for cam_id, cam in cams:
        name = names[cam_id]
        s = {"id": cam_id, "on_doorbell": "no", "on_motion": "no", "show": "", "convert": "no",
             "fisheye": "no"}
        s.update(before.get(cam_id, ("", {}))[1])
        s["show"] = renamed.get(s["show"], "")
        print(f"\n{name}")
        first = cam_id not in before
        bell = cam["doorbell"] and yes_no("Show the video when somebody presses the button?",
                                          first or s["on_doorbell"] == "yes")
        motion = yes_no("Show the video when it sees motion?", s["on_motion"] == "yes")
        s["on_doorbell"], s["on_motion"] = "yes" if bell else "no", "yes" if motion else "no"
        if (bell or motion) and len(cams) > 1:
            if s["show"] or yes_no("Show another camera then, instead of this one?", False):
                pick = choose("Which camera should it show?", list(names.values()),
                              lambda n: n + (" (itself)" if n == name else ""))
                s["show"] = "" if pick == name else pick
        sections[name] = s
    if not any("yes" in (s.get("on_doorbell"), s.get("on_motion")) for s in sections.values()):
        print("\nNote: no camera will be shown, because every answer was no.")

    asked = [dict(sections[n], name=n) for n in names.values()]
    needed = {s["show"] or s["name"] for s in asked if "yes" in (s["on_doorbell"], s["on_motion"])}
    if needed:
        print("\nNow the video itself. This turns each camera on for a moment.")
    for name, s in sections.items():
        if name in needed:
            setup_video(settings, s["id"], name, s)
        ini[f"camera {name}"] = s


def cmd_setup(settings):
    if os.path.exists(settings.path):
        settings.load()
        print(f"Changing the settings in {settings.path}. Enter keeps what is between [ ].")
    print("\n1. This computer")
    need_ffmpeg()
    mqtt_client(settings, None, None)       # says so if paho-mqtt is missing
    print("  OK, everything that is needed is installed.")
    print("\n2. The Toon")
    setup_toon(settings)
    print(f"  {TOON_SETTINGS}")
    print("\n3. ring-mqtt")
    found = setup_mqtt(settings)
    print("\n4. Your cameras")
    setup_cameras(settings, found)
    settings.ini["general"]["seconds"] = ask_number(
        "\nHow many seconds should the video stay on the Toon?",
        settings.number("general", "seconds"))
    settings.save()
    me = settings.command()
    print(f"""
Saved in {settings.path}

  {me} test       shows a camera on the Toon right now
  {me}            waits for the doorbell or motion
  {me} service    starts it automatically with this computer""")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("command", nargs="?", default="run", choices=["run", "setup", "test", "service"])
    p.add_argument("camera", nargs="?", help="with test: the name of the camera to show")
    p.add_argument("--config", default=DEFAULT_CONFIG, metavar="FILE", help="settings file to use")
    p.add_argument("--debug", action="store_true", help="log more")
    args = p.parse_args()
    logging.basicConfig(level=logging.DEBUG if args.debug else logging.INFO, stream=sys.stderr,
                        format="%(asctime)s %(message)s", datefmt="%Y-%m-%d %H:%M:%S")

    def terminated(_sig, _frame):
        raise SystemExit(0)         # runs the cleanup, so the Toon hides the video
    signal.signal(signal.SIGTERM, terminated)

    settings = Settings(args.config)
    try:
        if args.command == "setup":
            cmd_setup(settings)
        elif args.command == "test":
            cmd_test(settings.load(), args.camera)
        elif args.command == "service":
            cmd_service(settings.load())
        else:
            cmd_run(settings.load())
    except Problem as e:
        print(f"\n{e}" if args.command == "setup" else str(e), file=sys.stderr)
        return 1
    except (KeyboardInterrupt, EOFError):
        print("\nStopped." + (" Nothing was saved." if args.command == "setup" else ""), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
