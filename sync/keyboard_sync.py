"""Full Keyboard peer worker. Only the owning app can approve a peer or apply a draft."""
import argparse
import asyncio
import hashlib
import hmac
import ipaddress
import json
import os
from pathlib import Path
import secrets
import socket
import ssl
import struct
import subprocess
import tempfile
import time

PORT = 48732
MAX = 768 * 1024
DISCOVERY = b"FullKeyboard/1 PC"
RESPONSE = b"FullKeyboard/1 Frame"
# Server URLs, credentials, system integration, placement and PC input routes
# are intentionally machine-local. No learned data or executable payloads.
PREFS = set("""remember_last_language hide_numpad background_surface hover_fade curved_keyboard
haptic_sounds haptic_effect haptic_volume use_drag_to_move auto_leveling vibration swipe_typing
typing_suggestions key_flicks key_flick_distance swipe_auto_space swipe_backspace_word swipe_switch
haptic_sounds_switch key_flicks_switch emoji_close_on_select shortcuts shortcuts_switch
extended_key_collision flick_only flick_katakana dictation_send_gap_ms dictation_direct
dictation_fallback dictation_device_model dictation""".split())
MODELS = {"small-q8_0": 264464607, "small-q5_1": 190085487, "small-q4_0": 145458015}
NANO = "cohere-transcribe-456M-v2.0-Q5_K.gguf"


def encode(obj):
    return json.dumps(obj, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode()


def write(path, obj):
    data = encode(obj)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(f.name, path)


def read(path, default):
    try:
        with path.open("rb") as f:
            data = f.read(MAX + 1)
    except FileNotFoundError:
        return default
    if len(data) > MAX:
        raise ValueError
    return json.loads(data)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def stamp(path):
    try:
        return path.stat().st_mtime_ns
    except FileNotFoundError:
        return 0


def preferences(obj):
    if obj.get("schema_version") != 1:
        raise ValueError
    result = {k: obj[k] for k in PREFS if k in obj and type(obj[k]) in (str, bool, int, float)}
    result["schema_version"] = 1
    result["active"] = {k: obj["active"][k] for k in ("layout", "language", "theme")}
    result["favorites"] = [{k: f[k] for k in ("id", "name", "layout", "language", "theme") if k in f}
                           for f in obj.get("favorites", [])]
    if obj.get("remember_last_language") and obj.get("remembered_language"):
        result["remembered_language"] = {k: obj["remembered_language"][k] for k in ("layout", "language")}
    return result


def profiles(obj):
    if obj.get("schema_version") != 1:
        raise ValueError
    result = []
    for p in obj["profiles"]:
        buttons = []
        for b in p["buttons"]:
            a = b["action"]
            if a["kind"] == "run":
                continue
            if a["kind"] not in ("keys", "macro"):
                raise ValueError
            # Only known key/step fields survive even in hand-edited files.
            def chord(c):
                return {k: c[k] for k in ("key", "modifiers") if k in c}
            if a["kind"] == "keys":
                action = {"kind": "keys", "chords": [chord(c) for c in a["chords"]]}
            else:
                steps = [{"keys": [chord(c) for c in s["keys"]]} if "keys" in s else
                         {"wait_ms": s["wait_ms"]} for s in a["steps"]]
                action = {"kind": "macro", "steps": steps,
                          "repeat": {k: a["repeat"][k] for k in ("mode", "count") if k in a["repeat"]}}
            buttons.append({"label": b["label"], "action": action})
        if buttons or not p["buttons"]:
            result.append({"id": p["id"], "name": p["name"], "buttons": buttons})
    return {"schema_version": 1, "profiles": result, "apps": []}


class Replica:
    def __init__(self, config, models, role):
        self.config, self.models, self.role = config, models, role
        self.root = config / ".sync"
        self.root.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.record = self.root / "revision.json"
        self.meta = read(self.record, {})
        self.peer = self.root / "peer.json"
        self.cache = None
        self.files = (config / "config.json", config / "shortcuts.json")

    def stamps(self):
        return [stamp(p) for p in self.files]

    def local(self):
        marks = self.stamps()
        if self.cache and self.cache[0] == marks:
            return self.cache[1]
        config = read(self.files[0], {"schema_version": 1, "active":
                      {"layout": "en-us-full", "language": "en-us", "theme": "graphite"}})
        shortcuts = read(self.files[1], {"schema_version": 1, "profiles": []})
        data = [preferences(config), profiles(shortcuts)]
        if marks != self.stamps():
            raise ValueError
        self.cache = marks, data
        return data

    def version(self, imported=None):
        data = self.local()
        fingerprint = digest(encode(data))
        if imported is not None or self.meta.get("hash") != fingerprint:
            old = self.meta.get("version", [0])[0]
            version = imported or [max(old + 1, *self.cache[0]), self.role]
            self.meta.update(hash=fingerprint, version=version)
            write(self.record, self.meta)
        return self.meta["version"]

    def inventory(self):
        def present(filename, size):
            path = self.models / filename
            return path.is_file() and path.stat().st_size == size
        found = [m for m in MODELS if present("ggml-" + m + ".bin", MODELS[m])]
        if present(NANO, 323258208):
            found.append("nano")
        return found

    def summary(self):
        return {"version": self.version(), "models": self.inventory()}

    def stage(self, data, marks, serial):
        folder = self.root / "incoming"
        folder.mkdir(mode=0o700, exist_ok=True)
        write(folder / "config.json", preferences(data[0]))
        write(folder / "shortcuts.json", profiles(data[1]))
        write(folder / "request.json", {"id": serial, "marks": marks})


async def receive(reader, timeout=15):
    async def packet():
        n, = struct.unpack("!I", await reader.readexactly(4))
        if not 1 <= n <= MAX:
            raise ValueError
        value = json.loads(await reader.readexactly(n))
        if type(value) is not dict:
            raise ValueError
        return value
    return await asyncio.wait_for(packet(), timeout)


async def send(writer, **packet):
    data = encode(packet)
    if len(data) > MAX:
        raise ValueError
    writer.write(struct.pack("!I", len(data)) + data)
    await asyncio.wait_for(writer.drain(), 8)


def local_ip(address):
    a = ipaddress.ip_address(address)
    return a.is_private or a in ipaddress.ip_network("100.64.0.0/10")


class Discovery(asyncio.DatagramProtocol):
    def __init__(self, queue=None):
        self.queue = queue

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        if not local_ip(addr[0]):
            return
        if self.queue is None and data == DISCOVERY:
            self.transport.sendto(RESPONSE, addr)
        if self.queue is not None and data == RESPONSE and not self.queue.full():
            self.queue.put_nowait(addr[0])


def server_context(root):
    cert, key = root / "certificate.pem", root / "key.pem"
    if not (cert.exists() and key.exists()):
        subprocess.run(["/usr/bin/openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt",
                        "ec_paramgen_curve:prime256v1", "-nodes", "-subj", "/CN=Full Keyboard",
                        "-days", "3650", "-keyout", str(key), "-out", str(cert)],
                       check=True, capture_output=True, timeout=10)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    ctx.load_cert_chain(cert, key)
    return ctx, digest(ssl.PEM_cert_to_DER_cert(cert.read_text()))


def comparison(cert, commitment, challenge):
    # Both sides commit to the Frame certificate and the PC credential
    # before the Frame generates a fresh, unpredictable pairing challenge.
    raw = encode(["Full Keyboard pairing 1", cert, commitment, challenge])
    return f"{int(digest(raw),16) % 10**10:010}"


def version(value):
    if (not isinstance(value, list) or len(value) != 2 or type(value[0]) is not int
            or not 0 <= value[0] < 2**63 or value[1] not in ("pc", "frame")):
        raise ValueError
    return value


class Control:
    def __init__(self, sock):
        self.sock = sock
        sock.setblocking(False)
        self.loop = asyncio.get_running_loop()
        self.inbox = asyncio.Queue(20)
        self.last = ""

    def state(self, message):
        if self.last != message:
            self.sock.send(message.encode())
            self.last = message

    async def listen(self):
        while True:
            msg = await self.loop.sock_recv(self.sock, 128)
            if not msg:
                return
            await self.inbox.put(msg.decode())

    async def wait(self, options, timeout=180):
        async def answer():
            while True:
                reply = await self.inbox.get()
                if reply in options:
                    return reply
        return await asyncio.wait_for(answer(), timeout)


class Service:
    def __init__(self, replica, control):
        self.r, self.ui = replica, control
        self.busy = False
        self.pause_until = 0
        self.serial = 0

    async def window(self, code):
        helper = Path(__file__).resolve().parents[3] / "lib/framekeyboard/framekeyboard-pair"
        if self.r.role != "frame" or not helper.is_file():
            return None
        # No code in process arguments or logs. Closing stdin also retires
        # the standalone dialog if its owning worker disappears.
        try:
            proc = await asyncio.create_subprocess_exec(
                str(helper), stdin=asyncio.subprocess.PIPE,
                stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.DEVNULL)
        except OSError:
            return None
        try:
            proc.stdin.write(code.encode("ascii"))
            await proc.stdin.drain()
            result = await proc.wait()
            if result == 0:
                return "accept " + code
            if result == 2:
                return "reject " + code
            return None
        except (BrokenPipeError, ConnectionError):
            return None
        finally:
            proc.stdin.close()
            try:
                await asyncio.wait_for(proc.wait(), 1)
            except asyncio.TimeoutError:
                if proc.returncode is None:
                    proc.kill()
                await proc.wait()

    async def approve(self, code, reader=None):
        self.ui.state("pair " + code)
        card = asyncio.create_task(self.ui.wait({"accept " + code, "reject " + code}))
        dialog = asyncio.create_task(self.window(code))
        tasks = {card, dialog}
        try:
            pending = tasks.copy()
            while True:
                done, pending = await asyncio.wait(pending, timeout=.25,
                                                   return_when=asyncio.FIRST_COMPLETED)
                if reader is not None and reader.at_eof():
                    raise ConnectionError
                if card in done:
                    reply = card.result()
                    break
                if dialog in done and dialog.result():
                    reply = dialog.result()
                    break
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
        if reply.startswith("reject"):
            self.pause_until = time.monotonic() + 60
            raise ValueError
        self.ui.state("waiting")

    async def server_auth(self, reader, writer, fingerprint):
        first = await receive(reader, 6)
        known = read(self.r.peer, None)
        if known:
            if not hmac.compare_digest(known["commitment"], digest(first["token"].encode())):
                raise ValueError
        else:
            committed = first["commitment"]
            if len(committed) != 64 or not isinstance(committed, str):
                raise ValueError
            challenge = secrets.token_hex(32)
            await send(writer, challenge=challenge)
            await self.approve(comparison(fingerprint, committed, challenge), reader)
            await send(writer, approved=True)
            token = (await receive(reader, 185))["token"]
            if not hmac.compare_digest(committed, digest(token.encode())):
                raise ValueError
            write(self.r.peer, {"commitment": committed})
        await send(writer, ready=True)

    async def client_auth(self, reader, writer):
        fingerprint = digest(writer.get_extra_info("ssl_object").getpeercert(binary_form=True))
        peer = read(self.r.peer, None)
        if peer:
            # No credentials or settings before the pinned identity matches.
            if not hmac.compare_digest(peer["certificate"], fingerprint):
                raise ValueError
            await send(writer, token=peer["token"])
        else:
            token = secrets.token_hex(32)
            commitment = digest(token.encode())
            await send(writer, commitment=commitment)
            challenge = (await receive(reader))["challenge"]
            await self.approve(comparison(fingerprint, commitment, challenge), reader)
            if (await receive(reader, 185)).get("approved") is not True:
                raise ValueError
            await send(writer, token=token)
            peer = {"certificate": fingerprint, "token": token, "initial": True}
        if (await receive(reader)).get("ready") is not True:
            raise ValueError
        if peer.get("initial"):
            write(self.r.peer, peer)
            self.ui.state("direction")
            direction = await self.ui.wait({"pc", "frame"}, 300)
            await send(writer, direction=direction)
            return direction
        await send(writer, direction="auto")
        return "auto"

    async def import_data(self, packet, original):
        incoming = version(packet["version"])
        if self.r.version() != original:
            raise ValueError
        self.serial += 1
        key = str(self.serial)
        self.r.stage(packet["data"], self.r.cache[0], key)
        self.ui.state("apply " + key)
        reply = await self.ui.wait({"saved " + key, "busy " + key, "invalid " + key}, 12)
        if reply.startswith("busy"):
            self.ui.state("finish")
            return False
        if not reply.startswith("saved"):
            self.ui.state("invalid")
            return False
        self.r.version(incoming)
        return True

    def models(self, available):
        if type(available) is not list or not all(m in (*MODELS, "nano") for m in available):
            raise ValueError
        # Deleting a model affects this device only. Request a missing model
        # on first sync or when the peer actually adds it, not every poll.
        old = self.r.meta.get("models", [])
        if available == old:
            return
        fresh = set(available) - set(old) - set(self.r.inventory())
        if "nano" in fresh:
            fresh.remove("nano")
            fresh.add(next((m for m in available if m in MODELS), "small-q8_0"))
        for model in sorted(fresh):
            self.ui.state("model " + model)
        self.r.meta["models"] = available
        write(self.r.record, self.r.meta)

    async def exchange(self, reader, writer, initial):
        while True:
            here = self.r.summary()
            await send(writer, **here)
            there = await receive(reader, 35)
            remote = version(there["version"])
            local = here["version"]
            source = initial
            if source == "auto" and local != remote:
                source = self.r.role if local > remote else ("pc" if self.r.role == "frame" else "frame")
            success = True
            if source == self.r.role:
                # A deliberate first copy supersedes either prior clock.
                revision = local if initial == "auto" else [max(local[0], remote[0], time.time_ns()) + 1, source]
                if self.r.version() != local:
                    raise ValueError
                await send(writer, version=revision, data=self.r.local())
                success = (await receive(reader, 24)).get("saved") is True
                if success and initial != "auto" and self.r.version() == local:
                    self.r.version(revision)
            elif source != "auto":
                packet = await receive(reader)
                success = await self.import_data(packet, local)
                await send(writer, saved=success)
            if success:
                if initial != "auto" and self.r.role == "pc":
                    peer = read(self.r.peer, None)
                    peer["initial"] = False
                    write(self.r.peer, peer)
                initial = "auto"
                self.models(there["models"])
                self.ui.state("linked")
            elif source == self.r.role:
                self.ui.state("peer_busy")
            await asyncio.sleep(2)

    async def serve_one(self, reader, writer, fingerprint):
        if self.busy or time.monotonic() < self.pause_until or not local_ip(writer.get_extra_info("peername")[0]):
            writer.close()
            return
        self.busy = True
        try:
            await self.server_auth(reader, writer, fingerprint)
            self.ui.state("waiting")
            choice = (await receive(reader, 310))["direction"]
            if choice not in ("pc", "frame", "auto"):
                raise ValueError
            await self.exchange(reader, writer, choice)
        except (OSError, ValueError, KeyError, TypeError, AttributeError, asyncio.IncompleteReadError):
            pass
        finally:
            writer.close()
            self.busy = False
            self.ui.state("ready")

    async def frame(self):
        ctx, fingerprint = server_context(self.r.root)
        async def accept(reader, writer):
            await self.serve_one(reader, writer, fingerprint)
        server = await asyncio.start_server(accept, "0.0.0.0", PORT, ssl=ctx, ssl_handshake_timeout=5)
        transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            Discovery, local_addr=("0.0.0.0", PORT))
        self.ui.state("ready")
        try:
            async with server:
                await server.serve_forever()
        finally:
            transport.close()

    async def pc(self):
        loop = asyncio.get_running_loop()
        queue = asyncio.Queue(16)
        transport, _ = await loop.create_datagram_endpoint(lambda: Discovery(queue),
            local_addr=("0.0.0.0", 0), allow_broadcast=True)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        # The first connection is verified by comparing codes on the two
        # screens. Subsequent connections verify the stored certificate pin.
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        ctx.minimum_version = ssl.TLSVersion.TLSv1_3
        known_address = None
        try:
            while True:
                self.ui.state("looking")
                hosts = set()
                if known_address:
                    hosts.add(known_address)
                transport.sendto(DISCOVERY, ("255.255.255.255", PORT))
                if not known_address:
                    for name in ("steam-frame", "steam-frame.local"):
                        try:
                            answers = await asyncio.wait_for(loop.getaddrinfo(name, PORT,
                                family=socket.AF_INET, type=socket.SOCK_STREAM), 1.2)
                            hosts.update(item[4][0] for item in answers if local_ip(item[4][0]))
                            if hosts:
                                break
                        except OSError:
                            pass
                await asyncio.sleep(.35)
                while not queue.empty():
                    hosts.add(queue.get_nowait())
                for address in sorted(hosts, key=lambda a: a != known_address):
                    if time.monotonic() < self.pause_until:
                        break
                    writer = None
                    try:
                        reader, writer = await asyncio.wait_for(asyncio.open_connection(
                            address, PORT, ssl=ctx, server_hostname="framekeyboard", ssl_handshake_timeout=3), 4)
                        direction = await self.client_auth(reader, writer)
                        known_address = address
                        await self.exchange(reader, writer, direction)
                    except (OSError, ValueError, KeyError, TypeError, AttributeError, asyncio.IncompleteReadError):
                        if known_address == address:
                            known_address = None
                    finally:
                        if writer:
                            writer.close()
                        self.ui.state("looking")
                await asyncio.sleep(4)
        finally:
            transport.close()


async def main():
    os.umask(0o077)
    args = argparse.ArgumentParser()
    args.add_argument("role", choices=["pc", "frame"])
    args.add_argument("config", type=Path)
    args.add_argument("models", type=Path)
    options = args.parse_args()
    sock = socket.socket(fileno=3)
    ui = Control(sock)
    replica = Replica(options.config, options.models, options.role)
    service = Service(replica, ui)
    tasks = [asyncio.create_task(ui.listen()),
             asyncio.create_task(service.pc() if options.role == "pc" else service.frame())]
    done, pending = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
    for task in pending:
        task.cancel()
    for task in done:
        task.result()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except Exception:
        # Network messages and local paths never go to an application log.
        raise SystemExit(1)
