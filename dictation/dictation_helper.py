"""Dictation capture and recognition over a private socket.

Opens no listeners. Only model installation writes files. Audio and text live only in memory,
nothing is printed, and the keyboard learns only fixed status codes.
"""
import argparse
import array
import collections
import contextlib
import ctypes
import hashlib
import http.client
import io
import json
import math
import os
import queue
import re
import resource
import secrets
import select
import signal
import socket
import ssl
import stat
import subprocess
import threading
import time
import unicodedata
import wave
from urllib.parse import urlsplit

RATE = 16000
FRAME_SAMPLES = 320  # 20 ms
FRAME_BYTES = FRAME_SAMPLES * 2
FRAMES_PER_SECOND = RATE // FRAME_SAMPLES
PREROLL_FRAMES = 15  # 0.3 s before the first speech frame
START_FRAMES = 2  # consecutive speech frames that start a phrase
END_FRAMES = 30  # 0.6 s without speech ends a phrase
TAIL_FRAMES = 10  # quiet kept after the last speech frame
MIN_SPEECH_FRAMES = 12  # shorter bursts are clicks, not speech
MAX_PHRASE_FRAMES = 25 * FRAMES_PER_SECOND
# Live words: while a phrase is spoken, its audio so far is recognized once
# 1.5 s are in and again after every further second.
LIVE_FIRST_FRAMES = 3 * FRAMES_PER_SECOND // 2
LIVE_EVERY_FRAMES = FRAMES_PER_SECOND
SILENCE_STOP_FRAMES = 60 * FRAMES_PER_SECOND
LEVEL_EVERY = 4  # 12.5 level packets a second
ZERO_DB = -90.0  # exact zeros: the Frame's noise gate is closed
FLOOR_FRAMES = 2 * FRAMES_PER_SECOND  # the floor is the quietest open-gate frame of the last 2 s
FLOOR_MIN_FRAMES = FRAMES_PER_SECOND // 2  # fewer open-gate frames than this use the default
FLOOR_DEFAULT_DB = -60.0
SPEECH_MARGIN_DB = 10.0
SPEECH_MIN_DB = -55.0
LEVEL_RANGE_DB = 40.0

MAX_PACKET = 16384
MAX_REPLY = 64 * 1024
MAX_PROMPT = 200
REQUEST_TIMEOUT = 10.0
# A server that is off, asleep or behind a dropping firewall never refuses;
# give up on connecting sooner than on an answer, so the fallback starts.
CONNECT_TIMEOUT = 3.0
# After the server could not be reached or timed out, phrases with the
# fallback go straight to the device for this long, and live words pause,
# instead of waiting out the server again for each one.
SERVER_RETRY = 30.0
ALIVE_TIMEOUT = 2.0
MAX_QUEUED = 8
MAX_QUEUED_FRAMES = 120 * FRAMES_PER_SECOND
CHARS_PER_SECOND = 25
DEFAULT_PORT = 8031
DEVICE_IDLE = 60.0  # the on-device model is unloaded after this long unused
DEVICE_START_TIMEOUT = 30.0
# On the Frame a phrase takes about 2 s at 8-bit but 5 s or more at 5-bit,
# and a new model loads first.
DEVICE_TIMEOUT = 30.0
DEVICE_THREADS = 4
NANO_RETRY = 60.0  # Don't evict warm Whisper on every phrase after a failed Nano launch.
# The on-device models (docs/dictation.md, On-device recognition), from
# Hugging Face ggerganov/whisper.cpp at a pinned revision: the file fetched,
# its size and SHA-256. The 4-bit model is made on the Frame from the f16 file.
MODEL_REVISION = "5359861c739e955e79d9a303bcbc70fb988958b1"
MODELS = {
    "small-q8_0": ("ggml-small-q8_0.bin", 264464607,
                   "49c8fb02b65e6049d5fa6c04f81f53b867b5ec9540406812c643f177317f779f"),
    "small-q5_1": ("ggml-small-q5_1.bin", 190085487,
                   "ae85e4a935d7a567bd102fe55afc16bb595bdb618e11b2fc7591bc08120411bb"),
    "small-q4_0": ("ggml-small.bin", 487601967,
                   "1be3a9b2063867b937e64e2ec7483364a79917e157fa98c5d94b5c1fffea987b"),
}
# Size produced by the pinned whisper-quantize from the pinned f16 input.
Q4_BYTES = 145458015
NANO_REVISION = "4155e4a616703c5ca9c62e75b3fb73c12abaaecf"
NANO = ("cohere-transcribe-456M-v2.0-Q5_K.gguf", 323258208,
        "3d302912d2d61db4de9af715f36223272f968001694c5151c7d618ad4929614f")
# Mandarin needs an explicit Simplified profile. Older or custom zh profiles
# without a script retain their Whisper prompt, just like Traditional Chinese.
NANO_LANGUAGES = frozenset("ar de el en es fr it ja ko nl pl pt vi".split())
MODEL_HOST = "huggingface.co"
DOWNLOAD_TIMEOUT = 30.0
DOWNLOAD_CHUNK = 1 << 20
QUANTIZE_TIMEOUT = 600.0
UPLOAD_NAME = "phrase.wav"
AUDIO_FORMAT = ["--raw", "--rate", str(RATE), "--channels", "1", "--format", "s16"]
RECORDER = ["pw-record", *AUDIO_FORMAT, "--media-role", "Communication", "-"]
# While a game runs, SteamOS puts WirePlumber "smart" filters (echo
# cancellation, noise suppression) between the microphone and every recording,
# and they cut words (docs/dictation.md, Microphone). The recorder then links
# itself to the microphone instead. The default socket may not create links,
# so it uses the session manager's socket; without one, it records the default
# source as before.
MANAGER_REMOTE = "pipewire-0-manager"
DIRECT_NODE = "framekeyboard-dictation"
LINK_WAIT = 1.0  # for the recorder's input port to appear
STALL_TIMEOUT = 1.0  # a linked recorder that delivers nothing is replaced
GAME_CHECK = 20.0  # how often a phrase start looks again for running filters


class Failure(Exception):
    """A fixed status code; the only failure detail that leaves the helper."""


def harden():
    # Audio and text sit in this process's memory; keep them out of core dumps.
    with contextlib.suppress(OSError, ValueError):
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with contextlib.suppress(OSError, AttributeError):
        ctypes.CDLL(None, use_errno=True).prctl(4, 0, 0, 0, 0)  # PR_SET_DUMPABLE


def spa_rules(text):
    """`{ key = value, key = "value" }`, as in filter.smart.target, or None."""
    if not isinstance(text, str) or not text.strip().startswith("{") or not text.strip().endswith("}"):
        return None
    rules = {}
    for match in re.finditer(r'([\w.-]+)\s*[=:]\s*("(?:[^"\\]|\\.)*"|[^\s,}]+)', text.strip()[1:-1]):
        value = match.group(2)
        rules[match.group(1)] = value[1:-1] if value.startswith('"') else value
    return rules or None


def filtered_microphone(dump):
    """In a pw-dump listing, the one device that smart source filters capture
    from: (node name, output ports, whether a filter is working on it now).
    None when no source filter targets exactly one device."""
    objects = [o for o in dump if isinstance(o, dict)] if isinstance(dump, list) else []

    def props(o):
        info = o.get("info")
        values = info.get("props") if isinstance(info, dict) else None
        return values if isinstance(values, dict) else {}
    nodes = [o for o in objects if o.get("type") == "PipeWire:Interface:Node"]
    groups, targets = set(), set()
    for node in nodes:
        p = props(node)
        if p.get("media.class") != "Audio/Source" or p.get("filter.smart") not in (True, "true"):
            continue
        rules = spa_rules(p.get("filter.smart.target"))
        if rules is None or "node.link-group" not in p:
            continue
        matches = [n for n in nodes if "node.link-group" not in props(n) and
                   all(str(props(n).get(key)) == value for key, value in rules.items())]
        if len(matches) != 1:
            return None
        groups.add(p["node.link-group"])
        targets.add(matches[0].get("id"))
    if len(targets) != 1:
        return None
    target = targets.pop()
    name = next(props(n).get("node.name") for n in nodes if n.get("id") == target)
    ports = sorted(props(o).get("port.name") for o in objects if o.get("type") == "PipeWire:Interface:Port" and
                   props(o).get("node.id") == target and props(o).get("port.direction") == "out" and
                   props(o).get("port.monitor") not in (True, "true") and isinstance(props(o).get("port.name"), str))
    if not isinstance(name, str) or not ports:
        return None
    # The filters' own capture streams share their source's link group.
    by_id = {n.get("id"): props(n).get("node.link-group") for n in nodes}
    linked = any(o.get("type") == "PipeWire:Interface:Link" and isinstance(o.get("info"), dict) and
                 o["info"].get("output-node-id") == target and
                 by_id.get(o["info"].get("input-node-id")) in groups for o in objects)
    # They stay linked with nothing using them; they run only while something
    # records through them, such as a game's voice chat or a streamed session.
    running = any(by_id.get(n.get("id")) in groups and props(n).get("media.class") == "Audio/Source" and
                  isinstance(n.get("info"), dict) and n["info"].get("state") == "running" for n in nodes)
    return name, ports, linked and running


def level_db(frame):
    samples = array.array("h")
    samples.frombytes(frame)
    energy = sum(x * x for x in samples)
    if energy == 0:
        return -96.0
    return 10 * math.log10(energy / len(samples) / (32768.0 * 32768.0))


class PhraseDetector:
    """Energy phrase detection with an adaptive floor.

    Exact zeros mean the microphone's noise gate is closed, which is certain
    silence and never moves the floor. Background noise passes only while the
    gate is open, so the floor is the quietest open-gate frame of the last 2 s:
    the dips between words reach it, and speech must stand out from it.
    """

    def __init__(self):
        self.recent = collections.deque(maxlen=FLOOR_FRAMES)
        self.history = collections.deque(maxlen=PREROLL_FRAMES)
        self.history_levels = collections.deque(maxlen=PREROLL_FRAMES)
        self.reset()

    def reset(self):
        self.recent.clear()
        self.idle = self.counter = 0
        self.phrase = None
        self.levels = []  # each phrase frame's level, re-checked against the final floor
        self.speech = self.quiet = self.run = self.frames = 0
        self.history.clear()
        self.history_levels.clear()

    def feed(self, frame):
        """Returns ("level", n), ("start",), ("end", pcm or None) and ("silence",) events."""
        db = level_db(frame)
        if db > ZERO_DB:
            self.recent.append(db)
        floor = self.floor()
        speech = db > ZERO_DB and db > max(floor + SPEECH_MARGIN_DB, SPEECH_MIN_DB)
        events = []
        self.idle = 0 if speech else self.idle + 1
        if self.phrase is None:
            self.history.append(frame)
            self.history_levels.append(db)
            self.run = self.run + 1 if speech else 0
            if self.run >= START_FRAMES:
                self.phrase = bytearray(b"".join(self.history))
                self.levels = list(self.history_levels)
                self.history.clear()
                self.history_levels.clear()
                self.speech, self.quiet, self.frames = self.run, 0, len(self.phrase) // FRAME_BYTES
                events.append(("start",))
            elif self.idle >= SILENCE_STOP_FRAMES:
                events.append(("silence",))
        else:
            self.phrase += frame
            self.levels.append(db)
            self.frames += 1
            if speech:
                self.speech += 1
                self.quiet = 0
            else:
                self.quiet += 1
            if self.quiet >= END_FRAMES:
                events.append(("end", self.finish()))
            elif self.frames >= MAX_PHRASE_FRAMES:
                # A forced split shares no audio with the next phrase, which
                # would make Whisper repeat the words at the cut.
                events.append(("end", self.finish()))
                if speech:
                    self.phrase = bytearray()
                    self.levels = []
                    self.speech, self.quiet, self.frames = 0, 0, 0
                    events.append(("start",))
        self.counter += 1
        if self.counter % LEVEL_EVERY == 0:
            value = 0 if not speech else round(min(1.0, (db - floor) / LEVEL_RANGE_DB) * 255)
            events.append(("level", max(0, value)))
        return events

    def floor(self):
        # Until the window has seen enough open-gate audio, its minimum may be
        # the first word itself, which must not mask that word.
        if len(self.recent) < FLOOR_MIN_FRAMES:
            return min([FLOOR_DEFAULT_DB, *self.recent])
        return min(self.recent)

    def finish(self):
        """Ends the phrase in progress; None when it held too little speech."""
        if self.phrase is None:
            return None
        extra = max(0, self.quiet - TAIL_FRAMES) * FRAME_BYTES
        pcm = bytes(self.phrase[:len(self.phrase) - extra] if extra else self.phrase)
        # Frames counted as speech while the floor was still unknown may have
        # been steady noise; only frames above the floor as it is now count.
        threshold = max(self.floor() + SPEECH_MARGIN_DB, SPEECH_MIN_DB)
        enough = sum(1 for db in self.levels if db > threshold) >= MIN_SPEECH_FRAMES
        self.phrase = None
        self.levels = []
        self.speech = self.quiet = self.run = self.frames = 0
        return pcm if enough else None


def wav_bytes(pcm):
    output = io.BytesIO()
    with wave.open(output, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(RATE)
        wav.writeframes(pcm)
    return output.getvalue()


class ServerRetry:
    """Only the recognition worker writes this monotonic deadline."""

    def __init__(self):
        self.until = 0.0


# Match valid_server_authority in config.cpp. Linux interface names are
# case-sensitive and occupy at most 15 bytes.
IPV6_LITERAL = r"\[[0-9A-Fa-f:.]+(?:%[A-Za-z0-9_.-]{1,15})?\]"


class Target:
    """A self-hosted server address or an on-device recognizer."""

    def __init__(self, server=None, model=None, language=None, device=None, fallback=False,
                 engine=None, script=None, device_prompt="", withhold_context=False, turkic=False):
        # On device: `device` is the model file; with a server, `fallback`
        # lets a phrase the server could not take be recognized there.
        if device is not None and (not isinstance(device, str) or not os.path.isabs(device) or
                                   len(device) > 4096):
            raise Failure("not-configured")
        if language is not None and (not isinstance(language, str) or
                                     not re.fullmatch(r"[a-z]{2,3}", language)):
            raise Failure("not-configured")
        if not isinstance(device_prompt, str) or len(device_prompt) > MAX_PROMPT:
            raise Failure("not-configured")
        self.device, self.engine = device, engine
        self.device_prompt = device_prompt
        self.withhold_context = withhold_context
        self.turkic = turkic
        self.nano = None
        if device and (language in NANO_LANGUAGES or (language == "zh" and script == "Hans")):
            self.nano = os.path.join(os.path.dirname(device), NANO[0])
        self.fallback = bool(fallback and device)
        self.retry = ServerRetry()
        self.paths = []
        if device and not server:
            self.https, self.host, self.port = False, None, 0
            self.model, self.language = None, language
            return
        if not isinstance(server, str) or len(server) > 256:
            raise Failure("not-configured")
        match = re.fullmatch(r"(?:(https?)://)?(" + IPV6_LITERAL + r"|[A-Za-z0-9.-]{1,253})"
                             r"(?::([0-9]{1,5}))?(/[A-Za-z0-9._~/-]*)?", server)
        if not match:
            raise Failure("not-configured")
        scheme, host, port, path = match.groups()
        self.host = host.strip("[]")
        if host.startswith("[") and ":" not in self.host:
            raise Failure("not-configured")
        self.https = None if scheme is None else scheme == "https"
        self.port = int(port or {"https": 443, "http": 80, None: DEFAULT_PORT}[scheme])
        if not path or path == "/":
            self.paths = ["/v1/audio/transcriptions", "/inference"]
        elif path.rstrip("/").endswith("/v1"):
            self.paths = [path.rstrip("/") + "/audio/transcriptions"]
        else:
            self.paths = [path]
        address, separator, zone = self.host.partition("%")
        if ":" in address:
            try:
                socket.inet_pton(socket.AF_INET6, address)
            except OSError:
                raise Failure("not-configured") from None
            if zone in (".", ".."):
                raise Failure("not-configured")
        elif address[0].isdigit() or address.startswith("."):
            # inet_aton also accepts octal, hex and abbreviated IPv4. Never
            # let those reach the resolver under a misleading spelling.
            try:
                numeric = socket.inet_aton(address)
            except OSError:
                if re.fullmatch(r"[0-9.]+", address):
                    raise Failure("not-configured") from None
            else:
                if socket.inet_ntoa(numeric) != address:
                    raise Failure("not-configured")
        self.host = address.lower() + separator + zone
        self.selected_https = self.https  # Only the worker resolves a bare address.
        if not 0 < self.port < 65536:
            raise Failure("not-configured")
        # Match config.cpp's text limit in UTF-8 bytes, including non-ASCII model paths.
        if model is not None:
            if not isinstance(model, str) or any(ord(c) < 32 for c in model):
                raise Failure("not-configured")
            try:
                if len(model.encode("utf-8")) > 256:
                    raise Failure("not-configured")
            except UnicodeEncodeError:
                raise Failure("not-configured") from None
        self.model, self.language = model, language
        self.path_index = 0  # advanced, by the worker only, once a fallback path worked

    def share_retry(self, previous):
        # A pause can leave requests in flight. Share only reachability, so
        # their eventual result reaches a resumed capture on the same endpoint.
        if (previous and self.paths and self.paths == previous.paths and
                self.https == previous.https and self.port == previous.port and
                self.host == previous.host):
            self.retry = previous.retry


class Connection:
    """The request in flight, which the main loop can abort from another thread."""

    def __init__(self, local_only=False, *, testing=False):
        self.local_only = local_only
        self.testing = testing
        self.lock = threading.Lock()
        self.socket = None
        self.process = None
        self.aborted = False
        self.device_deadline = None

    def device_time_left(self):
        # Enter the device phase once, after any server wait. The watchdog
        # must see the same phase even if the UI has since changed modes.
        with self.lock:
            now = time.monotonic()
            if self.device_deadline is None:
                if self.aborted:
                    return 0
                self.device_deadline = now + DEVICE_TIMEOUT
            return self.device_deadline - now

    def timeout_reason(self, target):
        with self.lock:
            local = not target.paths or self.device_deadline is not None
            return "device-timeout" if local else "timeout"

    def attach(self, connection):
        with self.lock:
            if self.aborted:
                raise Failure("cancelled")
            self.socket = connection.sock

    def attach_process(self, process):
        with self.lock:
            if self.aborted:
                raise Failure("cancelled")
            self.process = process

    def abort(self):
        with self.lock:
            self.aborted = True
            if self.socket:
                with contextlib.suppress(OSError):
                    self.socket.shutdown(socket.SHUT_RDWR)
            if self.process:
                # The engine restarts on the next phrase; loading takes about 0.3 s.
                with contextlib.suppress(OSError):
                    self.process.kill()


def multipart(fields, audio):
    boundary = "fk" + secrets.token_hex(12)
    parts = []
    for name, value in fields:
        parts.append(f'--{boundary}\r\nContent-Disposition: form-data; name="{name}"\r\n\r\n'.encode()
                     + value.encode("utf-8") + b"\r\n")
    parts.append(f'--{boundary}\r\nContent-Disposition: form-data; name="file"; filename="{UPLOAD_NAME}"'
                 f'\r\nContent-Type: audio/wav\r\n\r\n'.encode() + audio + b"\r\n")
    parts.append(f"--{boundary}--\r\n".encode())
    return b"".join(parts), f"multipart/form-data; boundary={boundary}"


TLS_CONTEXTS = {}  # by certificate file; a context is safe to share between threads


def tls_context(ca_file):
    # Loading the system certificates takes milliseconds, and live words send
    # a request every second.
    if ca_file not in TLS_CONTEXTS:
        TLS_CONTEXTS[ca_file] = ssl.create_default_context(cafile=ca_file)
    return TLS_CONTEXTS[ca_file]


def post(target, path, body, headers, connection, ca_file):
    def connect(https):
        host, scoped, _ = target.host.partition("%")
        if https:
            client = http.client.HTTPSConnection(host, target.port, timeout=CONNECT_TIMEOUT,
                                                context=tls_context(ca_file))
        else:
            client = http.client.HTTPConnection(host, target.port, timeout=CONNECT_TIMEOUT)
        if scoped:
            # Only TCP needs the zone. Keep it out of Host and TLS certificate
            # verification, without changing the resolver for any other job.
            def dial(address, *args, **kwargs):
                return socket.create_connection((target.host, address[1]), *args, **kwargs)
            client._create_connection = dial
        return client

    # Resolve the protocol before submitting any audio. Never replay a POST
    # over HTTP, and never downgrade a verified or explicitly secure target.
    https = target.selected_https is not False
    # A bare address may switch to HTTP once. A TCP refusal may be
    # retried once, on either side of that switch.
    retried = False
    while True:
        if connection.aborted:
            raise Failure("cancelled")
        client = connect(https)
        try:
            client.connect()
            client.sock.settimeout(REQUEST_TIMEOUT)
            break
        except OSError as error:
            connected = client.sock is not None
            client.close()
            if connection.aborted or isinstance(error, ssl.SSLCertVerificationError):
                raise Failure("unreachable")
            # A plain HTTP reply to ClientHello is WRONG_VERSION_NUMBER
            # on some OpenSSL builds and RECORD_LAYER_FAILURE on SteamOS.
            if https and target.selected_https is None and (
                    isinstance(error, (ssl.SSLEOFError, ConnectionResetError, BrokenPipeError)) or
                    getattr(error, "reason", "") in ("WRONG_VERSION_NUMBER", "RECORD_LAYER_FAILURE",
                                                     "HTTP_REQUEST", "UNKNOWN_PROTOCOL") or
                    (connected and isinstance(error, TimeoutError))):
                # Plain HTTP servers can answer the TLS hello with an HTTP
                # error, close the connection or wait for an HTTP request.
                https = False
                continue
            if retried or not isinstance(error, ConnectionRefusedError):
                raise Failure("unreachable")
            retried = True
            time.sleep(0.2)

    target.selected_https = https
    try:
        connection.attach(client)
        client.request("POST", path, body=body, headers=headers)
        response = client.getresponse()
        data = response.read(MAX_REPLY + 1)
        return response.status, data
    except socket.timeout:
        raise Failure("timeout")
    except (OSError, http.client.HTTPException):
        raise Failure("cancelled" if connection.aborted else "unreachable")
    finally:
        client.close()


ANNOTATION = re.compile(r"\[[^\]\n]{0,40}\]|\((?:[A-Za-z]+(?: [A-Za-z]+){0,2})\)|[♪♫]")
LOOP_CHARACTERS = re.compile(r"(.{1,20}?)\1{3,}", re.S)


def word_key(word):
    return word.strip(".,!?;:").lower()


def clean(text, language, seconds):
    """Returns (text, None) or (None, reason) for a recognizer's reply text."""
    if not isinstance(text, str):
        return None, "invalid"
    try:
        text.encode("utf-8")
    except UnicodeEncodeError:  # lone surrogates from JSON escapes
        return None, "invalid"
    text = ANNOTATION.sub(" ", text)
    text = "".join(" " if unicodedata.category(c) in ("Cc", "Cs", "Co", "Cn") else c for c in text)
    words = text.split()
    if language in ("ja", "zh"):
        text = LOOP_CHARACTERS.sub(r"\1", " ".join(words))
    else:
        # A word repeated four or more times in a row is Whisper looping; keep one.
        kept, run = [], 0
        for index, word in enumerate(words):
            run = run + 1 if index and word_key(word) == word_key(words[index - 1]) else 1
            if run == 4:
                del kept[-2:]
            elif run < 4:
                kept.append(word)
        text = " ".join(kept)
    text = text.strip()
    if not text:
        return None, "empty"
    if len(text) > CHARS_PER_SECOND * seconds + 20:
        return None, "too-long"
    return text, None


class Engine:
    """One native engine, started on the first on-device phrase and kept
    loaded until unused for DEVICE_IDLE. The worker recognizes and unloads
    the engine. Shutdown takes the same lock to release any remaining child."""

    def __init__(self, path):
        self.path = path
        self.lock = threading.Lock()
        self.process = None
        self.model = None
        self.buffer = b""
        self.ended = False  # its output closed
        self.used = 0.0
        self.nano_path = path and os.path.join(os.path.dirname(path), "framekeyboard-cohere")
        self.nano_retry_at = 0.0
        self.nano_request_errors = 0

    def whisper_available(self):
        return bool(self.path and os.path.isfile(self.path) and os.access(self.path, os.X_OK))

    def nano_available(self):
        return bool(self.nano_path and os.path.isfile(self.nano_path) and os.access(self.nano_path, os.X_OK))

    def recognize(self, model, language, prompt, pcm, connection):
        with self.lock:
            if connection.aborted:
                return "error", "cancelled"
            if connection.device_time_left() <= 0:
                return "error", "timeout"
            if not model_installed(model):
                return "error", "model-missing"
            nano = os.path.basename(model) == NANO[0]
            if nano and (time.monotonic() < self.nano_retry_at or not self.nano_available()):
                return "error", "device-failed"
            if self.process and (self.process.poll() is not None or self.model != model):
                self._stop()
            try:
                if self.process is None:
                    if not self._start(model, connection):
                        if nano and not connection.aborted:
                            self.nano_retry_at = time.monotonic() + NANO_RETRY
                        return "error", "cancelled" if connection.aborted else "device-failed"
                else:
                    connection.attach_process(self.process)
            except Failure as failure:
                # Cancellation may race Popen before the request owns its child.
                self._stop()
                return "error", str(failure)
            header = json.dumps({"samples": len(pcm) // 2, "language": language or "",
                                 "prompt": prompt or ""}, ensure_ascii=False).encode() + b"\n"
            self.ended = False
            try:
                line = None
                if self._write(header + pcm, connection):
                    line = self._line(connection.device_time_left())
            except OSError:
                line, self.ended = None, True  # a broken pipe: it is gone
            self.used = time.monotonic()
            if line is None:
                # Its output closes before it can be reaped, so an ended
                # stream counts as dead, not as slow.
                died = self.ended or self.process.poll() is not None
                self._stop()
                if nano and died and not connection.aborted:
                    self.nano_retry_at = time.monotonic() + NANO_RETRY
                return "error", ("cancelled" if connection.aborted else
                                 "device-failed" if died else "timeout")
            try:
                reply = json.loads(line)
            except ValueError:
                reply = None
            if not isinstance(reply, dict) or not isinstance(reply.get("text"), str):
                # One request can fail in isolation. Repeated failures after
                # startup otherwise evict a healthy Whisper child every phrase.
                if nano and not connection.aborted:
                    self.nano_request_errors += 1
                    if self.nano_request_errors >= 2:
                        self.nano_retry_at = time.monotonic() + NANO_RETRY
                return "error", "device-failed"
            if nano:
                self.nano_request_errors = 0
            return "text", reply["text"]

    def idle_wait(self, now):
        """Seconds until the loaded engine is due to unload; None when none is loaded."""
        if self.process is None:
            return None
        return max(0.25, self.used + DEVICE_IDLE - now + 0.1)

    def unload_if_idle(self, now):
        if self.lock.acquire(blocking=False):
            try:
                if self.process and now - self.used > DEVICE_IDLE:
                    self._stop()
            finally:
                self.lock.release()

    def close(self):
        with self.lock:
            self._stop()

    def _start(self, model, connection):
        if connection.aborted:
            raise Failure("cancelled")
        if connection.device_time_left() <= 0:
            raise Failure("timeout")
        path = self.nano_path if os.path.basename(model) == NANO[0] else self.path
        if not path or not os.path.isfile(path):
            return False
        try:
            self.process = subprocess.Popen(
                [path, "--model", model, "--threads", str(DEVICE_THREADS)], stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, close_fds=True)
        except OSError:
            return False
        # EOF describes this child's pipe only, including its startup read.
        self.model, self.buffer, self.ended = model, b"", False
        # Cancel owns the process throughout model loading, not only recognition.
        # Killing it closes stdout and wakes the readiness wait immediately.
        connection.attach_process(self.process)
        line = self._line(min(DEVICE_START_TIMEOUT, connection.device_time_left()))
        if connection.aborted:
            raise Failure("cancelled")
        if line is None and not self.ended and self.process.poll() is None:
            raise Failure("timeout")
        with contextlib.suppress(ValueError, TypeError):
            reply = json.loads(line)
            if isinstance(reply, dict) and reply.get("ready") is True:
                return True
        self._stop()
        return False

    def _write(self, request, connection):
        # A ready engine can stall before reading even the first audio block.
        # Never buffer a partial request in Python: closing a buffered writer
        # would try to flush it again during timeout cleanup.
        fd = self.process.stdin.fileno()
        os.set_blocking(fd, False)
        remaining = memoryview(request)
        while remaining:
            left = connection.device_time_left()
            if connection.aborted or left <= 0 or not select.select([], [fd], [], left)[1]:
                return False
            try:
                sent = os.write(fd, remaining)
            except BlockingIOError:
                continue
            if not sent:
                raise BrokenPipeError()
            remaining = remaining[sent:]
        return True

    def _line(self, timeout):
        """The engine's next reply line, or None when it ends or is too slow."""
        deadline = time.monotonic() + timeout
        out = self.process.stdout.fileno()
        while b"\n" not in self.buffer:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([out], [], [], left)[0]:
                return None
            data = os.read(out, 65536)
            if not data:
                self.ended = True
                return None
            if len(self.buffer) > MAX_REPLY:
                return None
            self.buffer += data
        line, _, self.buffer = self.buffer.partition(b"\n")
        # Whisper's tokens can split a character, and the engine passes its
        # bytes on as they are: a broken character is dropped, not replaced.
        return line.decode("utf-8", "ignore")

    def _stop(self):
        process, self.process = self.process, None
        if process is None:
            return
        with contextlib.suppress(OSError):
            process.kill()
        with contextlib.suppress(subprocess.TimeoutExpired):
            process.wait(1)
        for stream in (process.stdin, process.stdout):
            with contextlib.suppress(OSError):
                stream.close()


def model_file(name):
    """The file a downloaded model is used from."""
    return "ggml-small-q4_0.bin" if name == "small-q4_0" else MODELS[name][0]


def model_installed(path):
    """Check published output sizes, including the converted 4-bit file."""
    filename = os.path.basename(path)
    try:
        info = os.stat(path)
    except OSError:
        return False
    if not stat.S_ISREG(info.st_mode):
        return False
    if filename == NANO[0]:
        return info.st_size == NANO[1]
    for name, (_, size, _) in MODELS.items():
        if filename == model_file(name):
            return info.st_size == (Q4_BYTES if name == "small-q4_0" else size)
    return True  # custom engine paths outside the built-in catalog


def model_host(host):
    # Hugging Face redirects downloads to its CDN; content is checked by hash.
    return bool(host) and (host == MODEL_HOST or host.endswith("." + MODEL_HOST) or host.endswith(".hf.co"))


class Download(threading.Thread):
    """Fetches the missing models on a single worker. A temporary
    file is renamed into place only after its size and SHA-256 match, so a
    model file that exists is a whole, verified one. `report(state, **values)`
    must be safe to call from this thread."""

    def __init__(self, name, directory, quantize, ca_file, report, origin=(MODEL_HOST, 443), nano=True):
        super().__init__(daemon=True)
        self.name, self.directory, self.quantize = name, directory, quantize
        self.origin = origin  # tests serve the model locally
        self.nano = nano
        self.ca_file, self.report = ca_file, report
        self.cancelled = False
        self.client = None
        self.converter = None  # the 4-bit quantizer while it runs

    def cancel(self):
        self.cancelled = True
        client = self.client
        # HTTPConnection.close() clears client.sock on the download thread.
        # Hold a single reference across the check and shutdown.
        sock = client.sock if client else None
        if sock is not None:
            with contextlib.suppress(OSError):
                sock.shutdown(socket.SHUT_RDWR)
        converter = self.converter
        if converter:
            with contextlib.suppress(OSError):
                converter.kill()

    def run(self):
        # Every exit reports ready or failed: the keyboard waits for one, and
        # keeps the on-device mic unavailable until it comes.
        try:
            # Install Whisper first so a cancelled Nano download leaves every
            # language usable. An upgrade reuses its already installed Whisper.
            files = [(MODELS[self.name], model_file(self.name),
                      f"/ggerganov/whisper.cpp/resolve/{MODEL_REVISION}")]
            if self.nano:
                files.append((NANO, NANO[0],
                              f"/sakasegawa/cohere-transcribe-2.0-nano-GGUF/resolve/{NANO_REVISION}"))
            missing = [(spec, base) for spec, output, base in files
                       if not model_installed(os.path.join(self.directory, output))]
            total = sum(spec[1] for spec, _ in missing)
            offset = 0
            for spec, base in missing:
                if self.cancelled:
                    raise Failure("cancelled")
                try:
                    self.fetch(spec, base, offset, total)
                finally:
                    with contextlib.suppress(OSError):
                        os.unlink(os.path.join(self.directory, spec[0] + ".part"))
                offset += spec[1]
            self.report("ready")
        except Failure as failure:
            self.report("failed", reason="cancelled" if self.cancelled else str(failure))
        except OSError:
            self.report("failed", reason="cancelled" if self.cancelled else "disk")
        except Exception:
            self.report("failed", reason="cancelled" if self.cancelled else "unreachable")

    def fetch(self, spec, base, offset, total):
        source, size, digest = spec
        try:
            os.makedirs(self.directory, mode=0o700, exist_ok=True)
        except OSError:
            raise Failure("disk")
        final = os.path.join(self.directory, source)
        part = final + ".part"
        (host, port), path = self.origin, f"{base}/{source}"
        for _ in range(5):
            context = ssl.create_default_context(cafile=self.ca_file)
            self.client = http.client.HTTPSConnection(host, port, timeout=DOWNLOAD_TIMEOUT, context=context)
            try:
                self.client.request("GET", path, headers={"User-Agent": "FullKeyboard-Dictation/1"})
                response = self.client.getresponse()
                if response.status in (301, 302, 303, 307, 308):
                    location = urlsplit(response.getheader("Location") or "")
                    if location.scheme != "https" or not (model_host(location.hostname) or
                                                          location.hostname == self.origin[0]):
                        raise Failure("unreachable")
                    host, port = location.hostname, location.port or 443
                    path = location.path + (f"?{location.query}" if location.query else "")
                    self.client.close()
                    continue
                if response.status != 200:
                    raise Failure("unreachable")
                self.save(response, part, size, digest, offset, total)
                break
            except (OSError, http.client.HTTPException):
                raise Failure("unreachable")
            finally:
                self.client.close()
        else:
            raise Failure("unreachable")
        try:
            if self.cancelled:
                raise Failure("cancelled")
            os.replace(part, final)
        except OSError:
            raise Failure("disk")
        if self.name == "small-q4_0" and source == MODELS[self.name][0]:
            self.make_q4(final)

    def save(self, response, part, size, digest, offset, total):
        hashed, done, reported = hashlib.sha256(), 0, -1
        try:
            with open(part, "wb") as output:
                os.fchmod(output.fileno(), 0o600)
                while True:
                    if self.cancelled:
                        raise Failure("cancelled")
                    data = response.read(DOWNLOAD_CHUNK)
                    if not data:
                        break
                    done += len(data)
                    if done > size:
                        raise Failure("checksum")
                    try:
                        output.write(data)
                    except OSError:
                        raise Failure("disk")
                    hashed.update(data)
                    percent = done * 100 // size
                    if percent != reported:
                        reported = percent
                        self.report("progress", done=offset + done, total=total)
        except OSError:
            raise Failure("disk")
        if done != size or hashed.hexdigest() != digest:
            raise Failure("checksum")

    def make_q4(self, f16):
        output = os.path.join(self.directory, model_file(self.name))
        try:
            if not self.quantize or not os.path.isfile(self.quantize):
                raise Failure("quantize")
            if self.cancelled:
                raise Failure("cancelled")
            self.report("quantizing")
            # Held, so Cancel and the helper's exit can stop it (cancel()).
            self.converter = subprocess.Popen([self.quantize, f16, output + ".part", "q4_0"],
                                              stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                              stderr=subprocess.DEVNULL)
            if self.cancelled:  # canceled while it was starting
                self.converter.kill()
            try:
                code = self.converter.wait(timeout=QUANTIZE_TIMEOUT)
            except subprocess.TimeoutExpired:
                self.converter.kill()
                self.converter.wait()
                raise Failure("quantize")
            finally:
                self.converter = None
            if self.cancelled:
                raise Failure("cancelled")
            if code != 0 or os.path.getsize(output + ".part") != Q4_BYTES:
                raise Failure("quantize")
            os.replace(output + ".part", output)
        except OSError:
            raise Failure("quantize")
        finally:
            for leftover in (f16, output + ".part"):
                with contextlib.suppress(OSError):
                    os.unlink(leftover)


def server_down(target):
    """Whether the fallback is skipping a server that just could not answer."""
    return target.fallback and time.monotonic() < target.retry.until


def recognize_device(target, pcm, prompt, connection):
    """Resolve one complete phrase locally. Only the final result is delivered."""
    if connection.aborted:
        return "error", "cancelled"
    if not any(pcm):
        return "dropped", "empty"
    connection.device_time_left()
    if target.nano and model_installed(target.nano):
        # Nano has no text prompt. Keep the context for a possible Whisper
        # pass, within the same cancellable job and overall phrase deadline.
        kind, value = target.engine.recognize(target.nano, target.language, "", pcm, connection)
        if connection.aborted:
            return "error", "cancelled"
        if kind == "text" and value.strip():
            return finish(kind, value, target, pcm)
        if kind == "error" and value not in ("device-failed", "model-missing"):
            return kind, value
        # Empty results can occur on voiced clips. Never retry rejected
        # annotations, timeouts or cancelled requests.
        if connection.device_time_left() <= 0:
            return "error", "timeout"
    kind, value = target.engine.recognize(target.device, target.language, prompt, pcm, connection)
    return finish(kind, value, target, pcm)


def recognize(target, pcm, prompt, connection, ca_file, fallback=True):
    """Runs on the worker thread. Returns ("text", text), ("device-text", text)
    when the fallback recognized it on the Frame, ("dropped", reason) or
    ("error", code)."""
    if target.device and not target.paths:
        return recognize_device(target, pcm, prompt, connection)
    if connection.local_only or (fallback and server_down(target)):
        result = ("error", "unreachable")  # Not asked again until SERVER_RETRY has passed.
    else:
        result = recognize_server(target, pcm, prompt, connection, ca_file)
        # An undecodable phrase is dropped without stopping dictation. It
        # cannot validate a server or clear its on-device fallback deadline.
        if connection.testing and result == ("dropped", "invalid"):
            return "error", "bad-reply"
        if result[0] != "error":
            target.retry.until = 0.0
        elif target.fallback and result[1] in ("unreachable", "timeout") and not connection.aborted:
            target.retry.until = time.monotonic() + SERVER_RETRY
    if (fallback and target.fallback and result[0] == "error" and result[1] in ("unreachable", "timeout")
            and not connection.aborted):
        kind, value = recognize_device(target, pcm, prompt, connection)
        return ("device-text", value) if kind == "text" else (kind, value)
    return result


def finish(kind, value, target, pcm):
    if kind != "text":
        return kind, value
    text, reason = clean(value, target.language, len(pcm) / (2 * RATE))
    return ("text", text) if text is not None else ("dropped", reason)


def recognize_server(target, pcm, prompt, connection, ca_file):
    # An outstanding phrase can outlive its capture and the current settings.
    if target.withhold_context:
        prompt = target.device_prompt
    fields = [("response_format", "json"), ("temperature", "0")]
    if target.language:
        fields.append(("language", target.language))
    if prompt:
        fields.append(("prompt", prompt))
    if target.model:
        fields.append(("model", target.model))
    body, content_type = multipart(fields, wav_bytes(pcm))
    headers = {"Content-Type": content_type, "User-Agent": "FullKeyboard-Dictation/1"}
    first = target.path_index
    try:
        for index in range(first, len(target.paths)):
            status, data = post(target, target.paths[index], body, headers, connection, ca_file)
            if status == 404 and index + 1 < len(target.paths):
                continue
            if status == 200:
                target.path_index = index
            break
    except Failure as failure:
        return "error", str(failure)
    if status == 429:
        return "error", "rate-limited"
    if status != 200:
        return "error", "server-error"
    if len(data) > MAX_REPLY:
        return "error", "bad-reply"
    try:
        reply = json.loads(data.decode("utf-8"))
    except UnicodeDecodeError:
        return "dropped", "invalid"
    except ValueError:
        return "error", "bad-reply"
    if not isinstance(reply, dict) or not isinstance(reply.get("text"), str):
        return "error", "bad-reply"
    text, reason = clean(reply["text"], target.language, len(pcm) / (2 * RATE))
    return ("text", text) if text is not None else ("dropped", reason)


class Phrase:
    # A phrase goes where it was recorded for: a capture restarted with
    # another server or model must not retarget audio still waiting its turn.
    def __init__(self, ident, pcm, target, local_only=False):
        self.id, self.pcm, self.prompt, self.ready_sent = ident, pcm, None, False
        self.target = target
        self.local_only = local_only


class Helper:
    def __init__(self, peer, recorder, ca_file, engine=None):
        self.peer, self.recorder_command, self.ca_file = peer, recorder, ca_file
        self.engine = Engine(engine)
        self.quantize = os.path.join(os.path.dirname(engine), "whisper-quantize") if engine else None
        self.download = None
        self.download_events = queue.Queue()
        self.target = None
        self.route_id = 0
        self.capturing = False
        self.recorder = None
        self.direct = False  # the recorder is linked to the microphone itself
        self.notified = False  # the keyboard heard that game sound may come through
        self.checked = 0.0  # when the graph was last looked at
        self.game_check = GAME_CHECK
        self.last_audio = 0.0
        self.pending_audio = b""
        self.detector = PhraseDetector()
        self.next_id = 1
        self.current = None  # id of the phrase being spoken
        self.current_local = False
        self.live = False  # recognize the phrase being spoken as it grows
        self.live_prompt = None  # its prompt, asked for once and kept for the final request
        self.live_asked = False
        self.live_frames = 0  # its length at the last partial request
        self.queue = collections.deque()
        self.inflight = None  # (kind, phrase or None, Connection)
        self.results = queue.Queue()
        self.jobs = queue.Queue()
        self.wake_read, self.wake_write = os.pipe()
        os.set_blocking(self.wake_read, False)
        self.last_packet = time.monotonic()
        self.started = 0.0
        self.worker = threading.Thread(target=self.work, daemon=True)
        self.worker.start()

    # Packets
    def send(self, op, **values):
        data = json.dumps(dict(op=op, **values), ensure_ascii=False).encode()
        if len(data) > MAX_PACKET:
            raise Failure("oversized-packet")
        try:
            self.peer.sendall(data)
        except socket.timeout:
            # A keyboard that stops reading must not keep the microphone open.
            self.drop_capture(include_test=True)

    def send_level(self, value):
        # Levels are only for display: drop them rather than wait for the
        # keyboard. MSG_DONTWAIT alone still waits on a socket with a timeout.
        if not select.select([], [self.peer], [], 0)[1]:
            return
        with contextlib.suppress(BlockingIOError, InterruptedError, socket.timeout):
            self.peer.send(json.dumps({"op": "level", "value": value}).encode(), socket.MSG_DONTWAIT)

    def command(self, message):
        op = message.get("op")
        if op == "alive":
            return
        if op == "configure":
            # Never replace a live capture's destination before sealing its audio.
            if self.capturing:
                self.finish_capture()
            self.configure(message)
        elif op == "capture" and isinstance(message.get("on"), bool):
            self.set_capture(message["on"])
        elif op == "prompt" and isinstance(message.get("id"), int) and isinstance(message.get("text"), str):
            head = self.queue[0] if self.queue else None
            if (self.live_asked and self.live_prompt is None and message["id"] == self.current and
                    not self.queue):
                self.live_prompt = message["text"][-MAX_PROMPT:]
            # A head in flight already has its prompt; one waiting behind a
            # test or a partial keeps an answer that arrives meanwhile.
            elif head and head.id == message["id"] and head.prompt is None:
                head.prompt = message["text"][-MAX_PROMPT:]
        elif op == "cancel":
            self.drop_capture()
            # The acknowledgement delimits capture packets, not Test results.
            self.send("cancelled")
        elif op == "test":
            self.start_test(message)
        elif op == "download" and message.get("model") in MODELS and isinstance(message.get("directory"), str) \
                and os.path.isabs(message["directory"]):
            self.start_download(message["model"], message["directory"])
        elif op == "download-cancel":
            if self.download:
                self.download.cancel()
        else:
            raise Failure("invalid-command")

    def configure(self, message):
        # Capture can already be queued behind Configure. Invalidate the old
        # route first so a rejected configuration cannot record to it.
        previous = self.target
        self.target = None
        if "url" in message:  # Never reinterpret a retired destination as another route.
            raise Failure("not-configured")
        device = message.get("device")
        if device and not self.engine.whisper_available():
            if not message.get("server"):
                raise Failure("device-failed")
            device = None  # Missing local capability must not disable a server.
        target = Target(message.get("server"), message.get("model"),
                        message.get("language"), device,
                        message.get("fallback") is True, self.engine, message.get("script"),
                        message.get("device_prompt", ""), message.get("withhold_context") is True,
                        message.get("turkic") is True)
        target.share_retry(previous)
        self.target = target
        self.live = message.get("live") is True
        self.current_local = False
        self.local_preroll = 0
        self.route_id = message.get("route_id", 0)
        self.reported_until = None
        self.report_route()

    def report_route(self):
        # Only the current capture can describe where the next audio goes.
        # An older job may finish for a different endpoint after configure.
        if not self.route_id or not self.target:
            return
        until = self.target.retry.until if server_down(self.target) else 0.0
        if until != self.reported_until:
            if until and self.capturing:
                self.local_buffered = True
            self.reported_until = until
            self.send("route", id=self.route_id, until=until)

    # Capture
    def set_capture(self, on):
        if on and not self.capturing:
            if self.target is None:
                raise Failure("not-configured")
            self.local_buffered = server_down(self.target)
            self.pending_local = self.current_local = False
            self.local_preroll = 0
            self.start_recorder()
            self.capturing = True
        elif not on:
            if self.capturing:
                self.finish_capture()
            # Every phrase spoken before the pause has now been announced.
            self.send("paused")

    def finish_capture(self):
        self.stop_recorder()
        self.capturing = False
        # A completed phrase owns its bytes and original target. Discard any
        # pre-roll and partial frame even when speech never reached onset.
        self.end_phrase(self.detector.finish())
        self.detector.reset()
        self.pending_audio = b""

    def start_recorder(self, direct=True):
        # Tests pass their own recorder, which is used as given.
        recorder = self.start_direct() if direct and self.recorder_command is RECORDER else None
        self.direct = recorder is not None
        if recorder is None:
            try:
                recorder = subprocess.Popen(self.recorder_command, stdin=subprocess.DEVNULL,
                                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                            close_fds=True)
            except OSError:
                raise Failure("no-microphone")
        self.recorder = recorder
        os.set_blocking(self.recorder.stdout.fileno(), False)
        self.pending_audio = b""
        # Finding and linking the microphone can take a moment.
        self.last_audio = self.last_packet = time.monotonic()

    def start_direct(self):
        """A recorder linked to the microphone in front of the smart filters, or None."""
        runtime = os.environ.get("XDG_RUNTIME_DIR", "")
        if not runtime or not os.path.exists(os.path.join(runtime, MANAGER_REMOTE)):
            return None
        microphone = self.microphone()
        if microphone is None:
            return None
        quiet = dict(stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                     env=dict(os.environ, PIPEWIRE_REMOTE=MANAGER_REMOTE))
        name, ports, filtered = microphone
        node = f"{DIRECT_NODE}-{os.getpid()}"
        try:
            recorder = subprocess.Popen(["pw-record", *AUDIO_FORMAT, "-P",
                                         f"{{ node.autoconnect = false, node.name = {node} }}", "-"],
                                        stdout=subprocess.PIPE, close_fds=True, **quiet)
        except OSError:
            return None
        # Every channel goes to the one mono input, as SteamOS's own filter
        # mixes them. The links end with the recorder's port.
        pending = list(ports)
        deadline = time.monotonic() + LINK_WAIT
        while pending and time.monotonic() < deadline and recorder.poll() is None:
            try:
                linked = subprocess.run(["pw-link", f"{name}:{pending[0]}", f"{node}:input_MONO"],
                                        stdout=subprocess.DEVNULL, timeout=1, **quiet).returncode == 0
            except (OSError, subprocess.SubprocessError):
                linked = False
            if linked:
                pending.pop(0)
            else:
                time.sleep(0.05)
        if pending:
            self.recorder = recorder
            self.stop_recorder()
            return None
        self.notified = False
        self.notify(filtered)
        return recorder

    def microphone(self):
        """filtered_microphone() for the graph as it is now, or None."""
        dump = self.graph()
        return None if dump is None else filtered_microphone(dump)

    def graph(self):
        """The pw-dump listing as it is now, or None if it could not be read."""
        try:
            listing = subprocess.run(["pw-dump"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, timeout=2, check=True,
                                     env=dict(os.environ, PIPEWIRE_REMOTE=MANAGER_REMOTE))
            return json.loads(listing.stdout)
        except (OSError, ValueError, subprocess.SubprocessError):
            return None
        finally:
            # The wait was this process's own: audio and keep-alives queued
            # meanwhile are not a stalled link or keyboard.
            self.checked = self.last_audio = self.last_packet = time.monotonic()

    def notify(self, filtered):
        # The filters run during a play session; dictation records around
        # them, so the session's sound can reach it. Said when that changes.
        if filtered != self.notified:
            self.notified = filtered
            self.send("microphone", unfiltered=filtered)

    def stop_recorder(self):
        recorder, self.recorder = self.recorder, None
        self.direct = False
        if recorder is None:
            return
        with contextlib.suppress(OSError):
            recorder.terminate()
        try:
            recorder.wait(0.5)
        except subprocess.TimeoutExpired:
            recorder.kill()
            with contextlib.suppress(subprocess.TimeoutExpired):
                recorder.wait(0.5)
        with contextlib.suppress(OSError):
            recorder.stdout.close()

    def read_audio(self):
        # pw-record supplies bytes without timestamps. A read spanning the
        # retry boundary and any backlog already in the pipe stay local.
        was_local = self.local_buffered or server_down(self.target)
        try:
            data = os.read(self.recorder.stdout.fileno(), FRAME_BYTES * 50)
        except BlockingIOError:
            return
        if data:
            self.last_audio = time.monotonic()
        else:
            self.stop_recorder()
            self.capturing = False
            self.drop_capture()
            self.send("error", reason="capture-stopped")
            return
        local = server_down(self.target)
        self.local_buffered = local
        if was_local and not local:
            self.local_buffered = bool(select.select([self.recorder.stdout], [], [], 0)[0])
        self.feed_audio(data, local or was_local)

    def feed_audio(self, data, local):
        # Keep the restriction with a split frame, then with the whole phrase
        # if any of its samples (including the detector's pre-roll) are local.
        first_local = self.pending_local
        audio = self.pending_audio + data
        whole = len(audio) - len(audio) % FRAME_BYTES
        self.pending_audio = audio[whole:]
        self.pending_local = bool(self.pending_audio) and (local or (not whole and first_local))
        for offset in range(0, whole, FRAME_BYTES):
            if local or (not offset and first_local):
                if self.current is None:
                    self.local_preroll = PREROLL_FRAMES
                else:
                    self.current_local = True
            elif self.local_preroll:
                self.local_preroll -= 1
            for event in self.detector.feed(audio[offset:offset + FRAME_BYTES]):
                self.handle(event)
                if not self.capturing:
                    return

    def handle(self, event):
        kind = event[0]
        if kind == "level":
            self.send_level(event[1])
        elif kind == "start":
            self.current_local = bool(self.local_preroll) or server_down(self.target)
            self.local_preroll = 0
            if self.direct and time.monotonic() - self.checked > self.game_check:
                # A session may have started or ended since capture did. Each
                # look runs pw-dump, so it is not repeated for every phrase.
                # A look that failed says nothing about the filters.
                dump = self.graph()
                if dump is not None:
                    microphone = filtered_microphone(dump)
                    self.notify(microphone is not None and microphone[2])
            self.current = self.next_id
            self.next_id += 1
            self.live_prompt, self.live_asked, self.live_frames = None, False, 0
            self.send("phrase", id=self.current)
        elif kind == "end":
            self.end_phrase(event[1])
        elif kind == "silence":
            self.finish_capture()
            self.send("capture", on=False, reason="silence")

    def end_phrase(self, pcm):
        ident, self.current = self.current, None
        prompt, self.live_prompt, self.live_asked = self.live_prompt, None, False
        if ident is None:
            return
        if pcm is None:
            self.send("dropped", id=ident, reason="empty")
            return
        queued = sum(len(p.pcm) for p in self.queue) // FRAME_BYTES + len(pcm) // FRAME_BYTES
        if len(self.queue) >= MAX_QUEUED or queued > MAX_QUEUED_FRAMES:
            self.fail("backlog-full")
            return
        phrase = Phrase(ident, pcm, self.target, self.current_local or server_down(self.target))
        if prompt is not None:
            # Live words asked for this phrase's prompt before its first
            # partial; the final request uses the same one.
            phrase.prompt, phrase.ready_sent = prompt, True
        self.queue.append(phrase)

    # Recognition
    def request_prompt(self, ident, target):
        # Ask for current context with the hint, permission and spacing of
        # the capture that owns this phrase, including the first partial.
        self.send("ready", id=ident, hint=target.device_prompt, restricted=target.withhold_context,
                  unspaced=target.language in ("ja", "zh"), turkic=target.turkic)

    def pump(self):
        if self.inflight:
            return
        if not self.queue:
            self.pump_live()
            return
        head = self.queue[0]
        if head.prompt is None:
            if not head.ready_sent:
                head.ready_sent = True
                self.request_prompt(head.id, head.target)
            return
        connection = Connection(local_only=head.local_only)
        self.inflight = ("phrase", head, connection)
        self.started = time.monotonic()
        self.jobs.put((head.target, head.pcm, head.prompt, connection, True))

    def pump_live(self):
        """Recognizes the phrase being spoken so far, once nothing else waits."""
        phrase = self.detector.phrase
        if not self.live or not self.capturing or self.current is None or phrase is None:
            return
        if self.current_local or server_down(self.target):
            return  # Live words need the server; the phrase itself goes to the device.
        frames = len(phrase) // FRAME_BYTES
        if frames < LIVE_FIRST_FRAMES or frames - self.live_frames < LIVE_EVERY_FRAMES:
            return
        if self.live_prompt is None:
            if not self.live_asked:
                self.live_asked = True
                self.request_prompt(self.current, self.target)
            return
        connection = Connection()
        # The worker owns the audio. Keep only the id and the capture's
        # original policy here, as a reconfigure can precede the reply.
        self.inflight = ("partial", Phrase(self.current, None, self.target), connection)
        self.started = time.monotonic()
        self.live_frames = frames
        # A partial never falls back: the final request will, if it must.
        self.jobs.put((self.target, bytes(phrase), self.live_prompt, connection, False))

    def start_download(self, name, directory):
        if not self.engine.whisper_available():
            self.send("download", state="failed", reason="device-failed")
            return
        if self.download and self.download.is_alive():
            self.send("download", state="failed", reason="busy")
            return

        def report(state, **values):
            self.download_events.put(dict(state=state, **values))
            with contextlib.suppress(OSError):
                os.write(self.wake_write, b"x")
        self.download = Download(name, directory, self.quantize, self.ca_file, report,
                                 nano=self.engine.nano_available())
        self.download.start()

    def start_test(self, message):
        # A target in the packet, such as an address not yet applied, is
        # tested on its own; phrases still waiting keep the configured one.
        if "url" in message:
            self.send("test", ok=False, reason="not-configured")
            return
        target = self.target
        if "server" in message:
            try:
                target = Target(message.get("server"), message.get("model"),
                                message.get("language"), None, False, self.engine)
                # An explicit test bypasses backoff. A successful answer from
                # the configured endpoint restores normal routing immediately.
                target.share_retry(self.target)
            except Failure as failure:
                self.send("test", ok=False, reason=str(failure))
                return
        if target is None:
            self.send("test", ok=False, reason="not-configured")
            return
        if self.inflight:
            self.send("test", ok=False, reason="busy")
            return
        connection = Connection(testing=True)
        self.inflight = ("test", None, connection)
        self.started = time.monotonic()
        self.jobs.put((target, b"\0\0" * (RATE // 2), "", connection, False))

    def work(self):
        while True:
            # Only local inference refreshes this deadline. A remote-only
            # session can keep the capture loop busy for hours. Reap on the
            # worker so waiting for the child never delays microphone reads.
            try:
                job = self.jobs.get(timeout=self.engine.idle_wait(time.monotonic()))
            except queue.Empty:
                self.engine.unload_if_idle(time.monotonic())
                continue
            if job is None:
                return
            self.engine.unload_if_idle(time.monotonic())
            self.run_job(job)
            del job  # Don't retain audio or prompts during the next idle wait.

    def run_job(self, job):
        target, pcm, prompt, connection, fallback = job
        try:
            result = recognize(target, pcm, prompt, connection, self.ca_file, fallback)
        except Exception:  # never let a worker failure leave text or traces behind
            result = ("error", "bad-reply")
        if result == ("error", "timeout"):
            result = ("error", connection.timeout_reason(target))
        self.results.put((connection, result))
        with contextlib.suppress(OSError):
            os.write(self.wake_write, b"x")

    def finish_request(self):
        with contextlib.suppress(BlockingIOError):
            os.read(self.wake_read, 64)
        while True:
            try:
                event = self.download_events.get_nowait()
            except queue.Empty:
                break
            self.send("download", **event)
        while True:
            try:
                connection, (kind, value) = self.results.get_nowait()
            except queue.Empty:
                return
            self.report_route()
            if not self.inflight or self.inflight[2] is not connection:
                continue  # canceled or timed out before it returned
            job, phrase, _ = self.inflight
            self.inflight = None
            if job == "test":
                # A valid reply to silence can have empty or filtered text.
                if kind == "error":
                    self.send("test", ok=False, reason=value)
                else:
                    self.send("test", ok=True)
            elif job == "partial":
                # The words so far; one that returned nothing is simply skipped,
                # and with the fallback so is a failed one: the final request
                # falls back instead.
                if kind == "text":
                    self.send("partial", id=phrase.id, text=value)
                elif kind == "error" and self.partial_failure_stops_capture(phrase):
                    self.fail(value)
            elif kind == "text":
                self.queue.popleft()
                self.send("text", id=phrase.id, text=value)
            elif kind == "device-text":
                self.queue.popleft()
                self.send("text", id=phrase.id, text=value, device=True)
            elif kind == "dropped":
                self.queue.popleft()
                self.send("dropped", id=phrase.id, reason=value)
            else:
                self.fail(value)

    def partial_failure_stops_capture(self, phrase):
        # A final request can still finish the old phrase. A stale partial
        # must never cancel another capture or clear its pending phrases.
        return phrase.target is self.target and not phrase.target.fallback

    def request_limit(self):
        """How long the request in flight may take: the device is slower than a
        server, and a fallback runs after the server gave up."""
        if not self.inflight or self.inflight[0] != "phrase":
            return REQUEST_TIMEOUT  # Tests and live partials never start a local engine.
        target = self.inflight[1].target
        if target.device:
            return DEVICE_TIMEOUT if not target.paths else REQUEST_TIMEOUT * 2 + DEVICE_TIMEOUT
        return REQUEST_TIMEOUT

    def check_timeout(self):
        if self.inflight and time.monotonic() - self.started > self.request_limit() + 1:
            job, phrase, connection = self.inflight
            connection.abort()
            self.inflight = None
            if job == "test":
                self.send("test", ok=False, reason="timeout")
            elif job != "partial" or self.partial_failure_stops_capture(phrase):
                self.fail(connection.timeout_reason(phrase.target))

    def fail(self, reason):
        self.drop_capture()
        self.send("error", reason=reason)

    def drop_capture(self, *, include_test=False):
        if self.capturing:
            self.stop_recorder()
            self.capturing = False
        self.detector.reset()
        self.pending_audio = b""
        self.current = None
        self.live_prompt, self.live_asked, self.live_frames = None, False, 0
        self.queue.clear()
        # A Test owns its own request. Stopping the microphone must leave
        # its result or timeout intact so the card can enable Test again.
        if self.inflight and (include_test or self.inflight[0] != "test"):
            self.inflight[2].abort()
            self.inflight = None

    # Main loop
    def run(self):
        try:
            while True:
                watched = [self.peer, self.wake_read]
                if self.recorder:
                    watched.append(self.recorder.stdout)
                # The worker owns engine eviction. The capture loop can sleep
                # indefinitely when no recorder or requests need attention.
                busy = self.capturing or self.queue or self.inflight
                timeout = 0.25 if busy else None
                readable, _, _ = select.select(watched, [], [], timeout)
                if self.peer in readable:
                    data, _, flags, _ = self.peer.recvmsg(MAX_PACKET)
                    if not data:
                        return
                    self.last_packet = time.monotonic()
                    try:
                        if flags & socket.MSG_TRUNC:
                            raise Failure("invalid-command")
                        message = json.loads(data)
                        if not isinstance(message, dict):
                            raise Failure("invalid-command")
                        self.command(message)
                    except (ValueError, Failure) as failure:
                        reason = str(failure) if isinstance(failure, Failure) else "invalid-command"
                        self.fail(reason)
                if self.wake_read in readable:
                    self.finish_request()
                if self.recorder and self.recorder.stdout in readable:
                    try:
                        self.read_audio()
                    except Failure as failure:
                        self.fail(str(failure))
                if self.capturing and self.direct and time.monotonic() - self.last_audio > STALL_TIMEOUT:
                    # The link was lost, for example as the filters were
                    # rearranged; the default source still works, filtered.
                    self.stop_recorder()
                    self.notify(False)
                    try:
                        self.start_recorder(direct=False)
                    except Failure as failure:
                        self.capturing = False
                        self.fail(str(failure))
                self.check_timeout()
                if (self.capturing or self.queue or self.inflight) and \
                        time.monotonic() - self.last_packet > ALIVE_TIMEOUT:
                    self.fail("keyboard-stalled")
                    self.last_packet = time.monotonic()
                self.pump()
        except (BrokenPipeError, ConnectionResetError):
            return
        finally:
            # A SIGTERM arriving now must not cut cleanup short.
            with contextlib.suppress(ValueError):  # not the main thread in tests
                signal.signal(signal.SIGTERM, signal.SIG_IGN)
            # A daemon thread dies with the helper, but its quantizer would
            # not: stop it before anything that can wait, such as the engine.
            download = self.download
            if download and download.is_alive():
                download.cancel()
            self.drop_capture(include_test=True)
            self.jobs.put(None)
            self.engine.close()
            if download and download.is_alive():
                download.join(2)


def engine_path():
    """framekeyboard-whisper in an installed release, or in a build directory."""
    here = os.path.dirname(os.path.abspath(__file__))
    for candidate in (os.path.join(here, "..", "..", "..", "lib", "framekeyboard", "framekeyboard-whisper"),
                      os.path.join(here, "..", "engines", "framekeyboard-whisper")):
        if os.path.isfile(candidate) and os.access(candidate, os.X_OK):
            return os.path.normpath(candidate)
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fd", type=int, required=True)
    # Test-only seams; the keyboard never passes them.
    parser.add_argument("--recorder", default="")
    parser.add_argument("--ca-file", default=None)
    parser.add_argument("--engine", default=None)
    parser.add_argument("--game-check", type=float, default=GAME_CHECK)
    args = parser.parse_args()
    harden()
    peer = socket.socket(fileno=args.fd)
    if peer.family != socket.AF_UNIX or peer.type != socket.SOCK_SEQPACKET:
        return 1
    peer.settimeout(ALIVE_TIMEOUT)
    recorder = [args.recorder] if args.recorder else RECORDER

    def interrupted(signum, frame):
        raise SystemExit(0)
    signal.signal(signal.SIGTERM, interrupted)
    helper = Helper(peer, recorder, args.ca_file, args.engine or engine_path())
    helper.game_check = args.game_check
    helper.run()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
