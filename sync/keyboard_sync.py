"""Pair on explicit request. Exchange drafts only on the current SteamVR link."""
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
import uuid

PORT = 48732
MAX = 768 * 1024
DISCOVERY = b"FullKeyboard/2 PC"
RESPONSE = b"FullKeyboard/2 Frame"
PLAY_QUERY = b"FullKeyboard/2 RemotePlay"
PLAY_REPLY = b"FullKeyboard/2 Streaming"
PLAY_LOOKUP = b"FullKeyboard/2 PlayRoute"
PLAY_LIMIT = 10 * 1024
# Server URLs, credentials, system integration, placement and PC input routes
# are intentionally machine-local. No learned data or executable payloads.
PREFS = set("""remember_last_language hide_numpad background_surface hover_fade curved_keyboard
haptic_sounds haptic_effect haptic_volume use_drag_to_move auto_leveling vibration swipe_typing
typing_suggestions key_flicks key_flick_distance swipe_auto_space swipe_backspace_word swipe_switch
haptic_sounds_switch key_flicks_switch emoji_close_on_select shortcuts shortcuts_switch
extended_key_collision flick_only flick_katakana""".split())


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


def markers(values, limit):
    if (type(values) is not list or len(values) > limit or
            any(type(v) is not str or len(v) != 32 or
                any(c not in "0123456789abcdef" for c in v) for v in values)):
        raise ValueError
    return list(dict.fromkeys(values))


def migration_id(tag):
    return uuid.uuid5(uuid.UUID(hex=tag), "shortcut-profile").hex


def run_owner(profile, run_tag):
    # Only the originating installation has Run markers from before the
    # migration. Two headsets can each have had a p1 on the same PC.
    legacy = profile.get("legacy_id")
    if legacy:
        original = run_tag(legacy)
        if migration_id(original) == profile["id"]:
            return original
    return run_tag(profile["id"])


def profiles(obj, run_tag=None, device=None):
    if obj.get("schema_version") != 1:
        raise ValueError
    result = []
    for p in obj["profiles"]:
        buttons = []
        tags = set(markers(p.get("remote_runs", []), 64))
        references = []
        own = None
        if run_tag and tags:
            own = run_owner(p, run_tag)
            tags.discard(own)
        for ref in p.get("remote_buttons", []):
            # Allowlist metadata only. No action, path or command is ever
            # interpreted or forwarded from a remote button reference.
            owner, identity = ref["owner"], ref["id"]
            markers([owner, identity], 2)
            if owner == own:
                continue
            if owner not in tags or not all(isinstance(ref[k], str) for k in ("label", "device")):
                raise ValueError
            references.append({k: ref[k] for k in ("id", "owner", "device", "label")})
        ordinal = 0
        for b in p["buttons"]:
            a = b["action"]
            if a["kind"] == "run":
                if run_tag:
                    own = own or run_owner(p, run_tag)
                    tags.add(own)
                    # Older files acquire a persistent ID on the first round
                    # trip. Never derive it from the label or executable.
                    identity = b.get("run_id") or digest(encode([own, ordinal]))[:32]
                    markers([identity], 1)
                    references.append({"id": identity, "owner": own, "device": device,
                                       "label": b["label"]})
                    ordinal += 1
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
                repeat = a.get("repeat", {"mode": "once"})
                action = {"kind": "macro", "steps": steps,
                          "repeat": {k: repeat[k] for k in ("mode", "count") if k in repeat}}
            buttons.append({"label": b["label"], "action": action})
        profile = {"id": p["id"], "name": p["name"], "buttons": buttons}
        for field in ("legacy_id", "created_on"):
            if field in p:
                profile[field] = p[field]
        # Give every recipient of the same legacy profile the same GUID,
        # even if another PC disconnected before returning its upgrade.
        # Keep pN on the wire until its owner has saved the returned GUID.
        identity = p["id"]
        if identity.startswith("p") and identity.isascii() and identity[1:].isdecimal():
            if run_tag:
                profile["migration_id"] = migration_id(run_tag(identity))
            elif "migration_id" in p:
                profile["migration_id"] = markers([p["migration_id"]], 1)[0]
        if tags:
            profile["remote_runs"] = sorted(tags)
        if references:
            profile["remote_buttons"] = sorted(references, key=lambda ref: ref["owner"])
        result.append(profile)
    doc = {"schema_version": 1, "profiles": result, "apps": []}
    removed = markers(obj.get("removed_runs", []), 256)
    if removed:
        doc["removed_runs"] = removed
    return doc


def receipt_fingerprint(bars):
    # Match receipt_value in the native writer. Shared keys and references
    # use the portable ordering. The local owner is implicit, so append
    # only its Run IDs and labels, in their own relative order.
    document = profiles(bars)
    del document["apps"]
    for profile, saved in zip(document["profiles"], bars["profiles"]):
        for button in saved["buttons"]:
            if button["action"]["kind"] == "run":
                entry = {"label": button["label"], "action": {"kind": "run"}}
                if button.get("run_id"):
                    entry["run_id"] = button["run_id"]
                profile["buttons"].append(entry)
    return digest(encode(document))


def profile_metadata(doc):
    return ({p["id"]: p["legacy_id"] for p in doc["profiles"] if p.get("legacy_id")},
            {p["id"]: p["remote_runs"] for p in doc["profiles"] if p.get("remote_runs")},
            {(p["id"], ref["id"], ref["owner"], ref["device"], ref["label"])
             for p in doc["profiles"] for ref in p.get("remote_buttons", [])},
            set(doc.get("removed_runs", [])))


class Replica:
    def __init__(self, config, models, role):
        self.config, self.models, self.role = config, models, role
        self.root = config / ".sync"
        self.root.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.record = self.root / "revision.json"
        self.meta = read(self.record, {})
        self.cache = None
        self.origin = None
        self.device = "Steam Frame" if role == "frame" else "PC · " + label(socket.gethostname())
        self.files = (config / "config.json", config / "shortcuts.json")

    def run_tag(self, profile):
        # Neither an app ID nor a machine identifier travels with a profile.
        # Use a separate opaque marker per installation and profile so that
        # a round trip never mistakes this device's Run buttons for remote ones.
        if self.origin is None:
            path = self.root / "profile-origin.json"
            self.origin = read(path, None)
            if not self.origin:
                origin = secrets.token_hex(16)
                write(path, origin)
                self.origin = origin
        return digest(encode([self.origin, profile]))[:32]

    def stamps(self):
        return [stamp(p) for p in self.files]

    def local(self):
        marks = self.stamps()
        if self.cache and self.cache[0] == marks:
            return self.cache[1]
        config = read(self.files[0], {"schema_version": 1, "active":
                      {"layout": "en-us-full", "language": "en-us", "theme": "graphite"}})
        shortcuts = read(self.files[1], {"schema_version": 1, "profiles": []})
        data = [preferences(config), profiles(shortcuts, self.run_tag, self.device)]
        if marks != self.stamps():
            raise ValueError
        # Heartbeats reuse the fingerprint until a source file changes.
        self.cache = marks, data, digest(encode(data))
        return data

    def version(self, imported=None):
        self.local()
        fingerprint = self.cache[2]
        # A crash or a rejected two-file write can leave just one new file.
        # Keep advertising the last complete revision so the source retries.
        if imported is None and self.recovering():
            return self.meta["version"]
        if imported is not None or self.meta.get("hash") != fingerprint:
            old = self.meta.get("version", [0])[0]
            version = imported or [max(old + 1, *self.cache[0]), self.role]
            self.checkpoint({"hash": fingerprint, "version": version})
        return self.meta["version"]

    def recovering(self):
        return "pending" in self.meta

    def checkpoint(self, meta):
        # Publish the new state in memory only after the atomic rename.
        # A later local save must not erase another link's unacknowledged
        # first copy, including across a worker restart.
        if "completed" not in meta and self.meta.get("completed"):
            meta["completed"] = self.meta["completed"]
        write(self.record, meta)
        directory = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
        self.meta = meta

    def begin_import(self, revision, data, setup_link=None, link=None, staged=None, receipts=None):
        # Journal every changed attempt before the app can write either file.
        # The peer's offer identifies a retry. The staged pair can also
        # include a local edit rescued from an earlier interrupted attempt.
        incoming = [digest(encode(doc)) for doc in data]
        local = self.local()
        pending = {"revision": revision, "setup_link": setup_link, "link": link,
                   "before": [digest(encode(doc)) for doc in local], "incoming": incoming}
        if receipts:
            pending["receipts"] = receipts
        if staged is not None and staged != data:
            pending["staged"] = [digest(encode(doc)) for doc in staged]
        if pending == self.meta.get("pending"):
            return False
        self.checkpoint({**self.meta, "pending": pending})
        return True

    def saved_by_app(self, pending, name, *, check_profiles=False):
        token = pending.get("receipts", {}).get(name)
        if not token:
            return False
        try:
            with (self.root / "incoming" / (name + ".saved")).open("rb") as f:
                saved, _, fingerprint = f.read(98).partition(b" ")
            if saved != token.encode():
                return False
            if not check_profiles:
                return True
            bars = read(self.files[1], None)
            return bars is not None and receipt_fingerprint(bars).encode() == fingerprint
        except OSError:
            return False

    def recover_source(self, peers, explicit):
        pending = self.meta.get("pending")
        if not isinstance(pending, dict):
            return
        # Let the original link retry normally. After unpairing, or when
        # explicitly chosen to send a new first copy, it may never return.
        link = pending.get("link") or pending.get("setup_link")
        if not explicit and (not link or link in peers):
            return
        data = self.local()
        current = [digest(encode(doc)) for doc in data]
        if digest(encode(data)) == self.meta["hash"]:
            # Only the last committed pair is safe to restore directly.
            # A retry can itself have started from a partially written pair.
            self.checkpoint({k: v for k, v in self.meta.items() if k != "pending"})
            return
        staged = pending.get("staged", pending["incoming"])
        for index, now in enumerate(current):
            if now == staged[index]:
                continue
            stamp_ns = self.cache[0][index]
            if not stamp_ns:
                return  # Missing-file defaults are not a saved edit.
            if now == pending["before"][index]:
                # A local-only save can change the timestamp without ever
                # applying this offer. Require proof from this exact write.
                if not self.saved_by_app(pending, self.files[index].stem):
                    return
        revision = pending["revision"]
        if current != pending["incoming"]:
            revision = [max(revision[0] + 1, self.meta["version"][0] + 1, *self.cache[0]), self.role]
        self.checkpoint({"hash": digest(encode(data)), "version": revision})

    def retry_data(self, data, revision, setup_link=None):
        pending = self.meta.get("pending")
        if not isinstance(pending, dict):
            return data  # First attempt, or a legacy marker without fingerprints.
        result = list(data)
        # An explicit first copy mints a timestamp newer than both clocks.
        # A retry gets a different timestamp even when nothing changed.
        # Match the approved link, direction and the two portable documents.
        same_setup = (setup_link is not None and pending.get("setup_link") == setup_link and
                      revision[1] == pending["revision"][1] and
                      (pending["incoming"] == [digest(encode(x)) for x in data] or
                       self.completed_copy(setup_link, revision[1], data) is not None))
        for index, current in enumerate(self.local()):
            fingerprint = digest(encode(current))
            offered = pending["incoming"][index]
            preserved = pending.get("staged", pending["incoming"])[index] != offered
            if fingerprint == offered or (fingerprint == pending["before"][index] and not preserved):
                # Unwritten or partially imported. Complete it from the peer,
                # never promote the untouched sibling to a new local revision.
                continue
            if (index == 1 and not preserved and
                    self.saved_by_app(pending, "shortcuts", check_profiles=True)):
                # This is the interrupted offer in its native representation,
                # not a subsequent edit. Use the sender's latest document.
                continue
            if same_setup or revision == pending["revision"] or self.cache[0][index] > revision[0]:
                # A separate edit landed while the receipt was missing. Keep
                # that document and publish only after BOTH saves succeed.
                result[index] = current
        return result

    def rejected(self, busy, previous=None):
        # A refusal before writing must not discard an earlier unfinished
        # transaction. A failed save may have replaced only one document.
        if previous is not None and (busy or self.meta["pending"]["before"] ==
                                     [digest(encode(doc)) for doc in self.local()]):
            self.checkpoint({**self.meta, "pending": previous})
        elif busy or digest(encode(self.local())) == self.meta["hash"]:
            self.checkpoint({k: v for k, v in self.meta.items() if k != "pending"})

    def completed_copy(self, link, source, data):
        record = self.meta.get("completed", {}).get(link)
        if record and record["version"][1] == source and record["hash"] == digest(encode(data)):
            return record["version"]
        return None

    def retire_copy(self, link):
        completed = self.meta.get("completed", {})
        if link in completed:
            self.checkpoint({**self.meta, "completed": {k: v for k, v in completed.items() if k != link}})

    def finish_import(self, incoming, data, receipt, recovered_edit=False, setup_link=None,
                      setup_device=False):
        # A later App save can coalesce with the import. Another edit can
        # also land between the acknowledgment and the worker's file read.
        current = self.local()
        marks = self.cache[0]
        edited = receipt[0] == "edited" or marks != list(map(int, receipt[1:]))
        # Publish newly assigned profile GUIDs and owner corrections, even
        # when an unrelated preference on the peer was the newer edit.
        meta = {"hash": digest(encode(current)), "version": incoming}
        if setup_link:
            # Commit the original offer and its receipt together. The saved
            # local revision may already be newer than the offered revision.
            completed = self.meta.get("completed", {})
            record = {**completed.get(setup_link, {}), "hash": digest(encode(data)), "version": incoming}
            if setup_device and setup_link not in completed:
                record["setup_download"] = True
            meta["completed"] = {**completed, setup_link: record}
        if ((edited or recovered_edit) and current != data or
                profile_metadata(current[1]) != profile_metadata(data[1])):
            meta["version"] = [max(incoming[0] + 1, *marks), self.role]
        self.checkpoint(meta)

    def summary(self):
        return {"version": self.version()}

    def outgoing(self, initial):
        packet = {"data": self.local()}
        if initial == self.role == "frame":
            # The only speech preference allowed across the link is an
            # explicit first-copy request for local recognition on the PC.
            cfg = read(self.files[0], {})
            if cfg.get("dictation", "device") == "device":
                packet["setup_device"] = True
        return packet

    def stage(self, data, marks, serial, setup_device=False):
        folder = self.root / "incoming"
        folder.mkdir(mode=0o700, exist_ok=True)
        config = preferences(data[0])
        write(folder / "config.json", config)
        receipts = {}
        # A sparse offer can expand to the existing preferences. Request a
        # receipt only when comparing portable documents is insufficient.
        local_config, local_bars = self.local()
        if len(config) < len(local_config) and all(local_config.get(k) == v for k, v in config.items()):
            receipts["config"] = secrets.token_hex(16)
        bars = profiles(data[1])
        returned = []
        migrated = False
        for profile in bars["profiles"]:
            # Stage the ordinary upgraded model. The metadata difference
            # triggers the same return trip as a receiver-generated GUID.
            if "migration_id" in profile:
                migrated = True
                profile["legacy_id"] = profile["id"]
                profile["id"] = profile.pop("migration_id")
                profile.setdefault("created_on", "frame")
            if profile.get("remote_runs"):
                tag = run_owner(profile, self.run_tag)
                if tag in profile["remote_runs"]:
                    returned.append(profile["id"])
                    profile["remote_runs"].remove(tag)
                    profile["remote_buttons"] = [ref for ref in profile.get("remote_buttons", [])
                                                 if ref["owner"] != tag]
        # Only a confirmed deletion containing this profile's own marker
        # can remove a Run button. Missing profiles alone are insufficient.
        removed = set(bars.get("removed_runs", []))
        deleted, local, migrations = [], [], {}
        for p in local_bars["profiles"]:
            # A pre-PC pN on a PC may be an earlier copy from Steam Frame.
            # Only the originating installation can identify its own pN.
            if "migration_id" in p and p.get("created_on", "frame") == self.role:
                migrations[p["id"]] = p["migration_id"]
            if not p.get("remote_runs"):
                continue
            tag = run_owner(p, self.run_tag)
            if tag in removed:
                deleted.append(p["id"])
            for ref in p.get("remote_buttons", []):
                if ref["owner"] != tag:
                    continue
                identity = ref["id"]
                row = {"profile": p["id"], "id": identity}
                if identity in removed:
                    row["removed"] = True
                    returned.append(p["id"])
                local.append(row)
        # A repeated pN migration, retained Run action or confirmed removal
        # can produce the existing bar even when the wire document differs.
        if data[1] != local_bars and (migrated or local or returned or local_bars.get("removed_runs")):
            receipts["shortcuts"] = secrets.token_hex(16)
        write(folder / "shortcuts.json", bars)
        write(folder / "request.json", {"id": serial, "marks": marks, "setup_device": setup_device,
                                       "migrations": migrations, "returned": returned,
                                       "deleted": deleted, "local_runs": local, "receipts": receipts})
        return receipts


def panel_value(data):
    # The renderer also validates the width, rigid basis and offset limits.
    if (not isinstance(data, str) or len(data) > 512 or not data or data[0] not in "01"
            or any(c not in "0123456789.dh- " for c in data)):
        raise ValueError
    return data


def panel_fields(field, value):
    # Older workers understand the viewer offset and ignore extra JSON fields.
    primary, separator, bar = value.partition(" d ")
    if separator and " h " in primary:
        return {field: primary, "bar_offset": bar}
    return {field: value}


def packet_panel(packet, field):
    value = panel_value(packet[field])
    if "bar_offset" not in packet:
        return value
    bar = packet["bar_offset"]
    if " h " not in value or not isinstance(bar, str):
        raise ValueError
    return panel_value(value + " d " + bar)


async def receive(reader, timeout=15):
    if isinstance(reader, asyncio.Queue):
        return await asyncio.wait_for(reader.get(), timeout)

    async def packet():
        n, = struct.unpack("!I", await reader.readexactly(4))
        if not 1 <= n <= MAX:
            raise ValueError
        value = json.loads(await reader.readexactly(n))
        if type(value) is not dict:
            raise ValueError
        return value
    return await asyncio.wait_for(packet(), timeout)


def write_packet(writer, **packet):
    data = encode(packet)
    if len(data) > MAX:
        raise ValueError
    writer.write(struct.pack("!I", len(data)) + data)


async def send(writer, **packet):
    write_packet(writer, **packet)
    await asyncio.wait_for(writer.drain(), 8)


def local_ip(address):
    a = ipaddress.ip_address(address)
    return a.is_private or a in ipaddress.ip_network("100.64.0.0/10")


def play_address(arguments):
    # Only explicit, unambiguous LAN literals can select a paired PC.
    # The command line also holds account details. Do not retain it, log
    # it, or pass it to discovery or the native keyboard.
    if arguments.count(b"--appid") != 1:
        return None
    at = arguments.index(b"--appid") + 1
    if at >= len(arguments) or not arguments[at].isdigit():
        return None
    # Steam Remote Play supplies --server <IPv4>:<port>. Other fields
    # may contain IP literals too, and must never select a different PC.
    servers = []
    for index, arg in enumerate(arguments):
        if arg == b"--server":
            if index + 1 == len(arguments):
                return None
            servers.append(arguments[index + 1])
        elif arg.startswith(b"--server="):
            servers.append(arg[9:])
    if len(servers) != 1:
        return None
    try:
        address, sep, port = servers[0].decode("ascii").partition(":")
        if sep and (not port.isdecimal() or not 0 < int(port) <= 65535):
            return None
        host = ipaddress.IPv4Address(address)
        if host.is_unspecified or host.is_multicast or host.is_loopback or host.is_link_local:
            return None
        return str(host) if local_ip(str(host)) else None
    except (ValueError, UnicodeError):
        return None


def remote_play_host(pid):
    # The bridge supplies the PID of the connected Steam streaming client
    # from its local socket. A process name alone never enables a route.
    if not pid:
        return None
    try:
        directory = Path("/proc") / str(pid)
        if directory.stat().st_uid != os.getuid() or (directory / "exe").readlink().name != "streaming_client":
            return None
        with (directory / "cmdline").open("rb") as f:
            arguments = f.read(65537)
        if len(arguments) <= 65536 and arguments.endswith(b"\0"):
            return play_address(arguments.split(b"\0"))
    except OSError:
        pass
    return None


class Discovery(asyncio.DatagramProtocol):
    def __init__(self, queue=None, *, playing=None, response=RESPONSE):
        self.queue = queue
        self.playing = playing
        self.response = response

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        if not local_ip(addr[0]):
            return
        if self.queue is None and data == DISCOVERY:
            self.transport.sendto(RESPONSE, addr)
        if self.playing and ((data == PLAY_QUERY and self.playing(addr[0])) or
                             (data == PLAY_LOOKUP and self.playing(None))):
            self.transport.sendto(PLAY_REPLY, addr)
        if self.queue is not None and data == self.response and not self.queue.full():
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


def label(value):
    # A peer supplies only a display label, never an action, path or UI identifier.
    return "".join(c for c in str(value)[:32] if c.isascii() and (c.isalnum() or c in "-_.")) or "Device"


def hex_id(value):
    if not isinstance(value, str) or len(value) != 64 or any(c not in "abcdef0123456789" for c in value):
        raise ValueError
    return value


def proof(code, side, cert, commitment, challenge):
    data = encode(["Full Keyboard pairing 2", side, cert, commitment, challenge])
    return hmac.digest(code.encode("ascii"), data, "sha256").hex()


def stream_host():
    # VR Link has one connected UDP socket to the streaming PC. Linux
    # reports IPv4 and dual-stack sockets in different tables, with each
    # 32-bit word in native byte order. Ignore listeners and ambiguous routes.
    hosts = set()
    for table in ("/proc/net/udp", "/proc/net/udp6"):
        try:
            with open(table, encoding="ascii") as sockets:
                for line in sockets:
                    fields = line.split()
                    if len(fields) < 4 or fields[3] != "01":
                        continue
                    addr, port = fields[2].split(":")
                    if int(port, 16) != 10400 or int(fields[1].split(":")[1], 16) != 10400:
                        continue
                    raw = b"".join(struct.pack("=I", int(addr[i:i+8], 16))
                                   for i in range(0, len(addr), 8))
                    ip = ipaddress.ip_address(raw)
                    hosts.add(str(getattr(ip, "ipv4_mapped", None) or ip))
        except FileNotFoundError:
            continue
        except (OSError, ValueError, IndexError):
            return None
    return hosts.pop() if len(hosts) == 1 else None


def local_interface(address):
    # Discovery can use a VPN even when the VR stream uses Wi-Fi. Check
    # the numeric stream address locally without publishing an interface list.
    try:
        ip = ipaddress.ip_address(address)
        if not ip.is_unspecified and not ip.is_multicast:
            family = socket.AF_INET if ip.version == 4 else socket.AF_INET6
            with socket.socket(family, socket.SOCK_DGRAM) as probe:
                probe.bind((str(ip), 0))
                return True
    except (ValueError, TypeError, OSError):
        pass
    return False


class Links:
    def __init__(self, replica, ui):
        self.replica = replica
        self.path = replica.root / "peers.json"
        self.ui = ui
        self.pc = replica.role == "pc"
        data = read(self.path, {})
        self.saved = data.get("links", {})
        self.revoked = data.get("revoked", {})
        old = replica.root / "peer.json"
        if old.exists():
            if not self.path.exists():
                peer = read(old, {})
                key = digest(peer["token"].encode()) if self.pc else peer["commitment"]
                peer["name"] = "Steam Frame" if self.pc else "PC"
                if self.pc:
                    peer["initial"] = "ask" if peer.get("initial") else "auto"
                self.saved[hex_id(key)[:16]] = peer
                self.save()
            old.unlink()

    def publish(self):
        self.ui.state("peers")
        for key, peer in self.saved.items():
            self.ui.state(f'peer {key} {peer["name"]} · {key[:4]}')

    def save(self):
        write(self.path, {"links": self.saved, "revoked": self.revoked})

    def finish_setup(self, key, initial):
        # Move the original download choice into the queue in the same
        # write that retires setup, including after a lost acknowledgment.
        peer = self.saved[key]
        receipt = self.replica.meta.get("completed", {}).get(key, {})
        updated = {**peer, "initial": "auto"}
        if initial == "frame" and receipt.get("setup_download"):
            updated["setup_download"] = True
        self.saved[key] = updated
        try:
            self.save()
        except OSError:
            self.saved[key] = peer
            raise

    def forget(self, key, remote=False):
        peer = self.saved.pop(key, None)
        if not peer:
            return
        if self.pc and not remote:
            # This receipt can only remove the matching link. Erase the
            # reusable login token immediately, even while offline.
            self.revoked[key] = {"certificate": peer["certificate"],
                                 "receipt": digest(("forget:" + peer["token"]).encode())}
        self.save()
        self.replica.retire_copy(key)
        self.publish()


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

    def forward(self, packet):
        # Transient traffic never enters the status deduplication cache.
        self.sock.send(packet)

    async def listen(self):
        while True:
            msg = await self.loop.sock_recv(self.sock, PLAY_LIMIT + 256)
            if not msg:
                return
            self.command(msg.decode())

    async def wait(self, options, timeout=180):
        async def answer():
            while True:
                reply = await self.inbox.get()
                matches = options(reply) if callable(options) else reply in options
                if matches:
                    return reply
        return await asyncio.wait_for(answer(), timeout)


NETWORK_ERRORS = (OSError, ValueError, KeyError, TypeError, AttributeError,
                  asyncio.IncompleteReadError, asyncio.TimeoutError)


class Service:
    def __init__(self, replica, control):
        self.r, self.ui = replica, control
        self.links = Links(replica, control)
        self.ui.command = self.command
        self.generation, self.headset = "0", None
        self.changed = asyncio.Event()
        self.pairing = False
        self.job = self.session = self.prompt = None
        self.active = None
        self.companion = False
        self.play_pid = 0
        self.play_host = None
        self.play_writer = self.play_session = None
        self.retry_revocation = 0
        self.pause_until = 0
        self.serial = 0
        self.refused_import = None
        self.reload_id = 0
        self.status = "idle"
        self.last_address = None
        self.play_hints = set()
        self.resolve_after = 0
        self.local_panel = self.remote_panel = "0"
        self.panel_writer = self.returning = self.departure = None
        self.sample_op = None
        self.desktop = self.pc_owns = True
        self.pages = False
        self.page_id = 0
        self.awaiting_panel = False
        self.links.publish()

    def command(self, message):
        if message.startswith("play-pid ") and self.r.role == "frame":
            pid = int(message[9:])
            if pid != self.play_pid:
                self.play_pid = pid
                self.play_host = remote_play_host(pid)
                if self.play_writer:
                    self.play_writer.close()
            return
        if message.startswith("companion ") and self.r.role == "pc":
            enabled = message == "companion on"
            if enabled != self.companion:
                self.companion = enabled
                if self.job and not self.pairing and not self.headset:
                    self.job.cancel()
                self.changed.set()
            return
        if message.startswith("play-send "):
            _, session, body = message.split(" ", 2)
            writer = self.play_writer
            if writer and self.play_session == session and not writer.is_closing():
                if (len(body.encode()) > PLAY_LIMIT or writer.transport.get_write_buffer_size() > MAX or
                        body == "stop"):
                    writer.close()
                    return
                write_packet(writer, play=body)
            return
        if message == "profiles-reloaded":
            self.reload_id += 1
            self.refused_import = None
            return
        if message.startswith("download-accepted ") and self.r.role == "pc":
            _, generation, key = message.split()
            peer = self.links.saved.get(key)
            if generation == self.generation and peer and peer.pop("setup_download", False):
                self.links.save()
            return
        if message.startswith("choose ") and self.r.role == "pc":
            _, key, direction = message.split()
            peer = self.links.saved.get(key)
            if peer and peer["initial"] == "ask" and direction in ("pc", "frame"):
                peer["initial"] = direction
                self.links.save()
                self.status = "idle"
                # A live panel session picks this up on its next heartbeat.
                # Never interrupt the keyboard just to change copy direction.
                if self.active != key:
                    self.changed.set()
                else:
                    self.ui.state("copying")
            return
        if message.startswith(("depart ", "sample ")) and self.r.role == "frame":
            op, generation, value = message.split(" ", 2)
            if (generation == self.generation and op == self.sample_op and
                    self.departure and not self.departure.done()):
                self.departure.set_result(self.local_panel if value == "-" else panel_value(value))
            return
        if message.startswith("page ") and self.r.role == "pc":
            _, generation, page = message.split()
            if self.generation == generation and self.headset:
                self.desktop = page == "pc"
                self.switch_page()
            return
        if message.startswith("panel "):
            _, generation, value = message.split(" ", 2)
            if (self.generation == generation and self.headset and
                    (self.r.role != "pc" or self.pc_owns)):
                self.local_panel = panel_value(value)
                writer = self.panel_writer
                if writer and not writer.is_closing() and writer.transport.get_write_buffer_size() < MAX:
                    write_packet(writer, **panel_fields("panel", self.local_panel))
            return
        if message.startswith("route "):
            self.local_panel = "0"
            self.panel_writer = None
            self.desktop = True
            _, self.generation, device = message.split()
            self.headset = None if device == "-" else hex_id(device)
            if self.session:
                self.session.cancel()
            if self.pairing:
                return
        elif message.startswith("forget "):
            key = message[7:]
            self.links.forget(key)
            self.retry_revocation = 0
            if self.active == key and self.session:
                self.session.cancel()
            # The PC scan owns the entire live exchange. A different link's
            # revocation is already durable and can wait for the next scan.
            if self.r.role == "frame" or ((self.pairing or self.active) and self.active != key):
                return
            self.pairing = False
        elif message in ("start", "cancel") and self.r.role == "pc":
            if (message == "start") == self.pairing:
                return
            self.pairing = message == "start"
            self.status = "idle"
        else:
            self.ui.inbox.put_nowait(message)
            return
        if self.job:
            self.job.cancel()
        self.changed.set()

    async def window(self, code):
        # One Gamescope window per challenge. Only the private pipe carries
        # the digits. Parent exit or cancellation also closes the window.
        helper = Path(__file__).resolve().parents[3] / "lib/framekeyboard/framekeyboard-pair"
        proc = await asyncio.create_subprocess_exec(
            str(helper), stdin=asyncio.subprocess.PIPE,
            stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.DEVNULL)
        try:
            proc.stdin.write(code.encode("ascii"))
            await proc.stdin.drain()
            return await proc.wait()
        finally:
            proc.stdin.close()
            try:
                await asyncio.wait_for(proc.wait(), 1)
            except asyncio.TimeoutError:
                if proc.returncode is None:
                    proc.kill()
                await proc.wait()

    async def server_pair(self, reader, writer, cert, first):
        if time.monotonic() < self.pause_until:
            await send(writer, cooldown=True)
            return
        if self.prompt or not self.headset:
            raise ValueError
        committed = hex_id(first["commitment"])
        key = committed[:16]
        if key in self.links.saved:
            raise ValueError
        code = f"{secrets.randbelow(1000000):06}"
        challenge = secrets.token_hex(32)
        self.prompt = asyncio.create_task(self.window(code))
        self.ui.state("prompt")
        try:
            await send(writer, challenge=challenge)
            # A wrong entry leaves this exact window open. Limit guesses per
            # challenge and fail closed on a simultaneous window close.
            for attempt in range(3):
                answer = asyncio.create_task(receive(reader, 180))
                try:
                    await asyncio.wait({answer, self.prompt}, return_when=asyncio.FIRST_COMPLETED)
                    if self.prompt.done():
                        await send(writer, closed=self.prompt.result() == 2)
                        return
                    packet = answer.result()
                finally:
                    answer.cancel()
                    await asyncio.gather(answer, return_exceptions=True)
                expected = proof(code, "pc", cert, committed, challenge)
                if hmac.compare_digest(expected, hex_id(packet["proof"])):
                    break
                if attempt == 2:
                    self.pause_until = time.monotonic() + 30
                    await send(writer, cooldown=True)
                    return
                await send(writer, wrong=True)
            await send(writer, proof=proof(code, "frame", cert, committed, challenge))
            token = hex_id((await receive(reader, 6))["token"])
            if self.prompt.done() or not hmac.compare_digest(committed, digest(token.encode())):
                raise ValueError
            self.links.saved[key] = {"name": label(first.get("name", "PC")), "commitment": committed,
                                     "remove": digest(digest(("forget:" + token).encode()).encode())}
            self.links.save()
            self.links.publish()
            await send(writer, paired=True, device=self.headset)
        finally:
            self.prompt.cancel()
            await asyncio.gather(self.prompt, return_exceptions=True)
            self.prompt = None
            self.ui.state("linked " + self.active if self.session else "ready")

    async def enter_code(self, reader, writer, cert):
        token = secrets.token_hex(32)
        commitment = digest(token.encode())
        await send(writer, action="pair", commitment=commitment, name=label(socket.gethostname()))
        greeting = await receive(reader)
        if greeting.get("cooldown") is True:
            self.status = "cooldown"
            return None
        challenge = hex_id(greeting["challenge"])
        self.ui.state("code")
        while True:
            code = None
            closed = asyncio.create_task(receive(reader, 190))
            typed = asyncio.create_task(self.ui.wait(lambda s: s.startswith("pair ")))
            try:
                await asyncio.wait({typed, closed}, return_when=asyncio.FIRST_COMPLETED)
                if not closed.done():
                    code = typed.result()[5:]
                    if len(code) != 6 or not code.isascii() or not code.isdigit():
                        raise ValueError
                    await send(writer, proof=proof(code, "pc", cert, commitment, challenge))
                response = await closed
            finally:
                for task in (closed, typed):
                    task.cancel()
                await asyncio.gather(closed, typed, return_exceptions=True)
            if response.get("closed") is True:
                return None
            if response.get("cooldown") is True:
                self.status = "cooldown"
                return None
            if response.get("wrong") is True:
                self.ui.state("wrong")
                continue
            if code is None or not hmac.compare_digest(
                    proof(code, "frame", cert, commitment, challenge), hex_id(response["proof"])):
                raise ValueError
            await send(writer, token=token)
            reply = await receive(reader)
            if reply.get("paired") is not True:
                raise ValueError
            return commitment[:16], {"certificate": cert, "token": token, "initial": "ask",
                                     "device": hex_id(reply["device"])}

    async def pair(self, candidates):
        if not candidates:
            self.status = "missing"
            return
        if len(candidates) > 1:
            self.ui.state("candidates")
            for cert, (_, name) in candidates.items():
                self.ui.state(f"candidate {cert} {name} · {cert[:4]}")
            self.ui.state("choose")
            cert = (await self.ui.wait({"select " + c for c in candidates}))[7:]
        else:
            cert = next(iter(candidates))
        address, name = candidates[cert]
        self.status = "idle"
        while True:
            reader, writer, pin = await self.connect(address)
            try:
                if cert != pin:
                    raise ValueError
                paired = await self.enter_code(reader, writer, cert)
            finally:
                writer.close()
            if paired:
                break
            if self.status == "cooldown":
                return
            self.ui.state("reopen")
            await self.ui.wait({"retry"}, None)
        key, peer = paired
        peer["name"] = name
        self.links.saved[key] = peer
        self.links.save()
        self.links.publish()
        self.last_address = address
        self.status = "idle"

    def pending_copy(self):
        # A pending choice for a different PC/Frame must not block the
        # matched headset. Leave its choice available when disconnected.
        live = next((k for k, p in self.links.saved.items() if self.matches(p)), None)
        return next((k for k, p in self.links.saved.items()
                     if p["initial"] == "ask" and (not live or k == live)), None)

    def check_route(self):
        if not self.headset or self.active not in self.links.saved:
            raise ConnectionError
        if self.r.role == "frame" and (not self.host or stream_host() != self.host):
            raise ConnectionError

    def import_context(self, initial):
        return self.active, self.generation, initial, self.reload_id, self.r.stamps()

    async def import_data(self, packet, original, initial="auto"):
        self.check_route()
        incoming = version(packet["version"])
        if self.r.version() != original:
            raise ValueError
        # A missing profile will not validate on the next heartbeat. Key
        # the refusal by content (first-copy timestamps change on retry).
        signature = (self.import_context(initial), digest(encode(packet["data"])),
                     packet.get("setup_device") is True)
        if self.refused_import == signature:
            self.ui.state("invalid")
            return False
        self.refused_import = None
        self.serial += 1
        key = str(self.serial)
        # Most refusals last as long as an editor or composition is open.
        # Do not rewrite staging files and the recovery journal every poll.
        self.ui.state(f"check {self.generation} {key}")
        ready = await self.ui.wait({"accept " + key, "busy " + key}, 6)
        self.check_route()
        if ready != "accept " + key or self.r.version() != original:
            self.ui.state("finish")
            return False
        # Changed portable preferences can require a second import before
        # setup is acknowledged. Dictation belongs to the first saved copy
        # only. Leave the current PC mode alone on every subsequent attempt.
        setup_device = (self.r.role == "pc" and initial == "frame" and
                        self.active not in self.r.meta.get("completed", {}) and
                        packet.get("setup_device") is True)
        data = [preferences(packet["data"][0]), profiles(packet["data"][1])]
        setup_link = self.active if initial != "auto" else None
        retry = self.r.retry_data(data, incoming, setup_link)
        receipts = self.r.stage(retry, self.r.cache[0], key, setup_device)
        previous = self.r.meta.get("pending")
        started = self.r.begin_import(incoming, data, setup_link, self.active, retry, receipts)
        self.ui.state(f"apply {self.generation} {key}")
        reply = await self.ui.wait(lambda msg: msg in ("busy " + key, "invalid " + key,
                                                       "write-failed " + key) or
                                   msg.startswith("saved " + key + " "), 12)
        if started and not reply.startswith("saved"):
            self.r.rejected(reply.startswith("busy "), previous)
        if reply.startswith("busy"):
            self.ui.state("finish")
            return False
        if not reply.startswith("saved"):
            # A disk failure can be transient and needs journal recovery.
            # Only a validation refusal may suppress an unchanged import.
            if reply.startswith("invalid "):
                self.refused_import = signature
            self.ui.state("invalid")
            return False
        self.r.finish_import(incoming, data, reply.split()[2:], retry != data, setup_link,
                             setup_device)
        return True

    def offer_setup_download(self):
        if self.r.role == "pc" and self.links.saved[self.active].get("setup_download"):
            self.ui.state(f"setup-download {self.generation} {self.active}")

    def transfer(self, state):
        self.ui.state(f"transfer {self.generation} {state}")

    def switch_page(self):
        # Only the PC observes SteamVR Desktop selection. An outgoing page
        # sends its last visible snapshot before any guard-driven dismissal.
        writer = self.panel_writer
        if (not self.pages or not writer or writer.is_closing() or self.awaiting_panel or
                self.desktop == self.pc_owns):
            return
        self.page_id += 1
        if self.desktop:
            # Until arrival only Steam Frame knows the departing pose. Fold
            # further page changes into the desired destination, not a stale
            # return of the PC's previous panel.
            self.awaiting_panel = True
            write_packet(writer, page="pc", sequence=self.page_id)
        else:
            self.pc_owns = False
            write_packet(writer, page="frame", sequence=self.page_id, **panel_fields("panel", self.local_panel))
            self.transfer("away")

    async def finish_transfer(self, key, host, generation):
        # The PC can exit just before VR Link releases its socket. Never
        # interpret a sync toggle, unpair or transient TLS loss as a return.
        for _ in range(25):
            if key not in self.links.saved or generation != self.generation:
                break
            current = stream_host()
            if not current:
                self.transfer(self.remote_panel if self.pc_owns else "end")
                self.returning = None
                return
            if current != host:
                break
            await asyncio.sleep(.2)
        self.transfer("end")
        self.returning = None

    async def sample_panel(self, *, opening):
        # On initial attachment the PC has not acknowledged takeover yet.
        # Ask for a fresh viewer-relative sample without hiding Frame. A
        # page switch already has an authenticated, active owner.
        self.departure = asyncio.get_running_loop().create_future()
        self.sample_op = "sample" if opening else "depart"
        self.transfer("sample" if opening else "away")
        try:
            return await asyncio.wait_for(self.departure, .8 if opening else .35)
        except asyncio.TimeoutError:
            return self.local_panel
        finally:
            self.departure = self.sample_op = None

    async def frame_exchange(self, reader, writer, choice, desktop):
        # A brief transport loss leaves the PC in charge. Its last mirrored
        # panel is newer than the hidden Frame keyboard.
        resume = self.returning and self.returning[:2] == (self.active, self.host)
        restore_pc = bool(resume and self.pc_owns)
        if restore_pc:
            opening = self.remote_panel
        elif desktop:
            opening = await self.sample_panel(opening=True)
        else:
            opening = self.local_panel
        self.check_route()
        await send(writer, **panel_fields("opening", opening))
        if (await receive(reader, 5)).get("take") is not True:
            raise ValueError
        self.check_route()
        if self.returning:
            self.returning[2].cancel()
            self.returning = None
        self.pc_owns = desktop
        self.remote_panel = opening
        # The page may have changed while the link was down. Only a switch
        # from PC ownership needs the mirrored snapshot restored on Frame.
        if desktop:
            self.transfer("away")
        elif restore_pc:
            self.local_panel = opening
            self.transfer("home " + opening)
        else:
            self.transfer("stay")
        try:
            await self.panel_exchange(reader, writer, choice)
        finally:
            end = asyncio.create_task(self.finish_transfer(self.active, self.host, self.generation))
            self.returning = self.active, self.host, end

    async def panel_exchange(self, reader, writer, choice):
        queue = asyncio.Queue(8)
        pc = self.r.role == "pc"

        async def read_updates():
            # Read panel traffic in both directions while the slower settings
            # exchange is asleep or waiting for the user to finish an edit.
            while True:
                packet = await receive(reader, 40)
                if not pc and "page" in packet:
                    self.check_route()
                    sequence = packet["sequence"]
                    if type(sequence) is not int or sequence < 1:
                        raise ValueError
                    if packet["page"] == "pc":
                        self.pc_owns = True
                        self.remote_panel = await self.sample_panel(opening=False)
                        self.check_route()
                        await send(writer, sequence=sequence, **panel_fields("arrival", self.remote_panel))
                    elif packet["page"] == "frame":
                        self.pc_owns = False
                        self.local_panel = packet_panel(packet, "panel")
                        self.transfer("home " + self.local_panel)
                    else:
                        raise ValueError
                elif pc and "arrival" in packet:
                    self.check_route()
                    if self.awaiting_panel and self.page_id == packet["sequence"]:
                        self.local_panel = packet_panel(packet, "arrival")
                        self.awaiting_panel = False
                        self.pc_owns = True
                        if self.desktop:
                            self.transfer("home " + self.local_panel)
                        else:
                            self.switch_page()
                elif not pc and "panel" in packet:
                    if self.pc_owns:
                        self.remote_panel = packet_panel(packet, "panel")
                else:
                    if queue.full():
                        raise ValueError
                    queue.put_nowait(packet)

        tasks = [asyncio.create_task(read_updates()),
                 asyncio.create_task(self.exchange(queue, writer, choice))]
        try:
            done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            for task in done:
                task.result()
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)

    async def exchange(self, reader, writer, initial):
        # Pairing grants presentation. Settings, profiles, revision numbers
        # and model inventory all wait for an explicit first-copy decision.
        if initial == "ask":
            pc = self.r.role == "pc"
            self.ui.state(("direction " if pc else "linked ") + self.active)
            while initial == "ask":
                self.check_route()
                if pc:
                    initial = self.links.saved[self.active]["initial"]
                    await send(writer, decision=initial)
                    if (await receive(reader, 10)).get("confirmed") != initial:
                        raise ValueError
                    if initial == "ask":
                        await asyncio.sleep(1)
                else:
                    initial = (await receive(reader, 10))["decision"]
                    if initial not in ("ask", "pc", "frame"):
                        raise ValueError
                    await send(writer, confirmed=initial)
        # Offer numbers are private to this session. A refusal refers to
        # one sender snapshot and the receiver state that rejected it.
        offer, offered_marks, refused = 0, None, None
        self.refused_import = None
        while True:
            self.check_route()
            # A local configuration error must not take the authenticated
            # panel channel down. Leave the first-copy choice pending.
            try:
                if self.r.recovering() and initial in ("auto", self.r.role):
                    self.r.recover_source(self.links.saved, initial == self.r.role)
                here = self.r.summary()
                if offered_marks != self.r.cache[0]:
                    offered_marks = self.r.cache[0]
                    offer += 1
                here["offer"] = offer
                if (refused is not None and self.refused_import and
                        self.refused_import[0] == self.import_context(initial)):
                    here["refused"] = refused
                if self.r.recovering():
                    here["recovering"] = True
            except (OSError, ValueError, TypeError, KeyError, AttributeError):
                here = {"invalid": True}
            await send(writer, **here)
            there = await receive(reader, 35)
            self.check_route()
            if here.get("invalid") or there.get("invalid"):
                self.ui.state("invalid" if here.get("invalid") else "peer_busy")
                await asyncio.sleep(2)
                continue
            remote = version(there["version"])
            local = here["version"]
            source = initial
            if initial == "auto":
                # During recovery the advertised revision is frozen at the
                # last complete copy. Equality alone cannot confirm a link.
                if local == remote and (here.get("recovering") or there.get("recovering")):
                    self.ui.state("invalid" if here.get("recovering") else "peer_busy")
                    await asyncio.sleep(2)
                    continue
                # A subsequent heartbeat proves the peer retired setup.
                self.r.retire_copy(self.active)
            if source == "auto" and local != remote:
                source = self.r.role if local > remote else ("pc" if self.r.role == "frame" else "frame")
            success = True
            if source != "auto":
                sender, receiver = (here, there) if source == self.r.role else (there, here)
                if sender.get("recovering"):
                    self.ui.state("invalid" if source == self.r.role else "peer_busy")
                    await asyncio.sleep(2)
                    continue
                # Both peers decide from the same two summaries. With an
                # older peer one field is missing and normal transfer runs.
                if "offer" in sender and sender["offer"] == receiver.get("refused"):
                    self.ui.state("peer_busy" if source == self.r.role else "invalid")
                    await asyncio.sleep(2)
                    continue
            if source == self.r.role:
                # A deliberate first copy supersedes either prior clock.
                revision = local if initial == "auto" else [max(local[0], remote[0], time.time_ns()) + 1, source]
                if self.r.version() != local:
                    raise ValueError
                await send(writer, version=revision, **self.r.outgoing(initial))
                reply = await receive(reader, 24)
                success = reply.get("saved") is True
                if success and initial != "auto" and self.r.version() == local:
                    # Never stamp a replay as newer than the receiver's
                    # offline edits. Older peers only return the saved flag.
                    accepted = version(reply.get("applied", revision))
                    if accepted[1] != source or accepted > revision:
                        raise ValueError
                    self.r.version(accepted)
            elif source != "auto":
                packet = await receive(reader)
                # A previous receipt identifies a reverted offer, but an
                # intervening attempt may have written only one document.
                # Reconcile it before acknowledging or switching to auto.
                done = (self.r.completed_copy(self.active, source, packet["data"])
                        if initial != "auto" and not self.r.recovering() else None)
                if done:
                    await send(writer, saved=True, applied=done)
                else:
                    success = await self.import_data(packet, local, initial)
                    refused = there.get("offer") if self.refused_import else None
                    await send(writer, saved=success)
            self.check_route()
            if success:
                if initial != "auto" and self.r.role == "pc":
                    self.links.finish_setup(self.active, initial)
                initial = "auto"
                self.offer_setup_download()
                self.ui.state("linked " + self.active)
            elif source == self.r.role:
                self.ui.state("peer_busy")
            await asyncio.sleep(2)

    def on_play_host(self, address):
        return bool(self.headset and self.links.saved and self.play_pid and self.play_host and
                    (address is None or self.play_host == address))

    def companion_idle(self):
        return self.companion and not self.headset and not self.pairing and any(
            p.get("initial") == "auto" and p.get("device") for p in self.links.saved.values())

    async def companion_exchange(self, reader, writer, key):
        # This transport never negotiates panel ownership and cannot open
        # pairing. It is independent of the normal SteamVR settings exchange.
        pc = self.r.role == "pc"
        pid = self.play_pid
        address = writer.get_extra_info("peername")[0]

        def current():
            if key not in self.links.saved or self.active != key or writer.is_closing():
                return False
            if pc:
                return self.companion_idle() and self.links.saved[key].get("initial") == "auto"
            return (self.play_pid == pid and self.on_play_host(address) and
                    remote_play_host(pid) == address and not stream_host())

        if not current():
            return
        session = secrets.token_hex(8)
        self.play_writer, self.play_session = writer, session

        async def pulse():
            while current():
                await send(writer, alive=True)
                await asyncio.sleep(.5)
            raise ConnectionError

        async def consume():
            while True:
                packet = await receive(reader, 2)
                if packet == {"alive": True}:
                    self.ui.forward(f"play-alive {session}".encode())
                    continue
                body = packet.get("play")
                if not isinstance(body, str) or len(body.encode()) > PLAY_LIMIT:
                    raise ValueError
                self.ui.forward(f"play-data {session} ".encode() + body.encode())

        tasks = []
        try:
            self.ui.forward(f"play-start {self.generation} {session} {pid} {key}".encode())
            tasks = [asyncio.create_task(pulse()), asyncio.create_task(consume())]
            done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            for task in done:
                task.result()
        finally:
            self.play_writer = self.play_session = None
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
            self.ui.forward(f"play-end {session}".encode())

    async def serve_one(self, reader, writer, fingerprint):
        try:
            if not local_ip(writer.get_extra_info("peername")[0]):
                return
            first = await receive(reader, 6)
            action = first["action"]
            if action == "hello":
                await send(writer, name=label(socket.gethostname()),
                           gone=first.get("link") not in self.links.saved)
                return
            if action == "pair":
                await self.server_pair(reader, writer, fingerprint, first)
                return
            key = first["link"]
            peer = self.links.saved.get(key)
            if not peer:
                await send(writer, gone=True)
                return
            if action == "forget":
                if hmac.compare_digest(peer.get("remove", ""), digest(hex_id(first["receipt"]).encode())):
                    self.links.forget(key, remote=True)
                    if self.active == key and self.session:
                        self.session.cancel()
                    await send(writer, gone=True)
                return
            if action not in ("sync", "companion") or self.session or not self.headset:
                return
            if not hmac.compare_digest(peer["commitment"], digest(hex_id(first["token"]).encode())):
                return
            if action == "companion":
                address = writer.get_extra_info("peername")[0]
                if (not self.on_play_host(None) or remote_play_host(self.play_pid) != self.play_host
                        or stream_host()):
                    return
                if not self.on_play_host(address):
                    # A paired name may resolve via a VPN. Return only the
                    # headset's interface for this stream, never input or
                    # session access over the alternate path.
                    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
                        route.connect((self.play_host, PORT))
                        direct = route.getsockname()[0]
                    await send(writer, device=self.headset, play_route=direct)
                    return
                self.session = asyncio.current_task()
                self.active = key
                await send(writer, device=self.headset, companion=True)
                if (await receive(reader, 5)).get("accepted") is True:
                    await self.companion_exchange(reader, writer, key)
                return
            self.host = stream_host()
            if not self.host:
                return
            self.session = asyncio.current_task()
            self.active = key
            await send(writer, device=self.headset, host=self.host, panels=True, pending_copy=True, pages=True)
            selection = await receive(reader)
            choice = selection["direction"]
            if choice not in ("pc", "frame", "auto", "ask"):
                return
            if choice == "ask" and selection.get("panels") is not True:
                return
            if selection.get("panels") is True:
                await self.frame_exchange(reader, writer, choice, selection.get("desktop") is not False)
            else:
                await self.exchange(reader, writer, choice)
        except NETWORK_ERRORS:
            pass
        finally:
            writer.close()
            if self.session == asyncio.current_task():
                self.session = self.active = None
                self.ui.state("prompt" if self.prompt else "ready")

    async def frame(self):
        ctx, fingerprint = server_context(self.r.root)

        async def accept(reader, writer):
            await self.serve_one(reader, writer, fingerprint)

        server = await asyncio.start_server(accept, "0.0.0.0", PORT, ssl=ctx, ssl_handshake_timeout=5)
        transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(
            lambda: Discovery(playing=self.on_play_host), local_addr=("0.0.0.0", PORT))
        self.ui.state("ready")
        try:
            async with server:
                await server.serve_forever()
        finally:
            transport.close()

    async def playing_addresses(self):
        # An idle paired headset is silent. Do not open TLS to nearby
        # devices just because they run Full Keyboard on this network.
        loop = asyncio.get_running_loop()
        if loop.time() >= self.resolve_after:
            self.resolve_after = loop.time() + 60
            self.play_hints.clear()
            for name in ("steam-frame", "steam-frame.local"):
                try:
                    answers = await asyncio.wait_for(loop.getaddrinfo(
                        name, PORT, family=socket.AF_INET, type=socket.SOCK_STREAM), 1.2)
                    self.play_hints.update(a[4][0] for a in answers if local_ip(a[4][0]))
                    if self.play_hints:
                        break
                except (OSError, asyncio.TimeoutError):
                    pass
        queue = asyncio.Queue(16)
        udp, _ = await loop.create_datagram_endpoint(
            lambda: Discovery(queue, response=PLAY_REPLY),
            local_addr=("0.0.0.0", 0), allow_broadcast=True)
        try:
            udp.sendto(PLAY_QUERY, ("255.255.255.255", PORT))
            if self.last_address:
                udp.sendto(PLAY_QUERY, (self.last_address, PORT))
            await asyncio.sleep(.35)
            if queue.empty() and self.play_hints:
                for address in self.play_hints:
                    udp.sendto(PLAY_LOOKUP, (address, PORT))
                await asyncio.sleep(.35)
        finally:
            udp.close()
        hosts = set()
        while not queue.empty():
            hosts.add(queue.get_nowait())
        return hosts

    async def companion_scan(self):
        if not self.companion_idle():
            return
        hosts = await self.playing_addresses()
        if len(hosts) != 1 or not self.companion_idle():
            return
        address = hosts.pop()
        reader, writer, cert = await self.connect(address)
        try:
            match = [(k, p) for k, p in self.links.saved.items()
                     if p.get("certificate") == cert and p.get("initial") == "auto" and p.get("device")]
            if len(match) != 1:
                return
            key, peer = match[0]
            await send(writer, action="companion", link=key, token=peer["token"])
            reply = await receive(reader, 5)
            if "play_route" in reply and reply.get("device") == peer["device"]:
                direct = ipaddress.IPv4Address(reply["play_route"])
                if (not self.companion_idle() or not local_ip(str(direct)) or direct.is_multicast or
                        direct.is_unspecified or direct.is_loopback or direct.is_link_local or str(direct) == address):
                    return
                writer.close()
                address = str(direct)
                reader, writer, pin = await self.connect(address)
                if pin != cert or not self.companion_idle() or key not in self.links.saved:
                    return
                await send(writer, action="companion", link=key, token=peer["token"])
                reply = await receive(reader, 5)
            if (not self.companion_idle() or reply.get("device") != peer["device"] or
                    reply.get("companion") is not True):
                return
            self.active = key
            self.last_address = address
            await send(writer, accepted=True)
            await self.companion_exchange(reader, writer, key)
        finally:
            self.active = None
            writer.close()

    async def addresses(self):
        loop = asyncio.get_running_loop()
        queue = asyncio.Queue(16)
        transport, _ = await loop.create_datagram_endpoint(lambda: Discovery(queue),
            local_addr=("0.0.0.0", 0), allow_broadcast=True)
        hosts = set()
        try:
            transport.sendto(DISCOVERY, ("255.255.255.255", PORT))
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
        finally:
            transport.close()
        if self.last_address:
            hosts.add(self.last_address)
        return sorted(hosts, key=lambda a: a != self.last_address)

    async def connect(self, address):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        # First use requires the Frame-only code. Always check the stored
        # certificate pin before disclosing a credential or removal receipt.
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        ctx.minimum_version = ssl.TLSVersion.TLSv1_3
        reader, writer = await asyncio.wait_for(asyncio.open_connection(
            address, PORT, ssl=ctx, server_hostname="framekeyboard", ssl_handshake_timeout=3), 4)
        pin = digest(writer.get_extra_info("ssl_object").getpeercert(binary_form=True))
        return reader, writer, pin

    async def revoke(self, address, cert):
        for key, revocation in list(self.links.revoked.items()):
            if cert != revocation["certificate"]:
                continue
            reader, writer, pin = await self.connect(address)
            try:
                if pin != cert:
                    raise ValueError
                await send(writer, action="forget", link=key, receipt=revocation["receipt"])
                if (await receive(reader)).get("gone") is True:
                    del self.links.revoked[key]
                    self.links.save()
            finally:
                writer.close()

    def matches(self, peer):
        return self.headset and peer.get("device", self.headset) == self.headset

    async def resume(self, reader, writer, key, address):
        peer = self.links.saved[key]
        await send(writer, action="sync", link=key, token=peer["token"])
        reply = await receive(reader)
        if reply.get("gone") is True:
            self.links.forget(key, remote=True)
            self.status = "idle"
            return
        if reply.get("device") != self.headset or not local_interface(reply.get("host")):
            return
        if "device" not in peer:
            peer["device"] = self.headset
            self.links.save()
        self.active = key
        self.last_address = address
        panels = reply.get("panels") is True
        # Use the same immutable decision for negotiation and exchange,
        # even if a click arrives while the handshake is in flight.
        initial = peer["initial"]
        if initial == "ask" and not (panels and reply.get("pending_copy") is True):
            return
        self.pages = panels and reply.get("pages") is True
        self.page_id = 0
        self.awaiting_panel = False
        self.pc_owns = self.desktop or not self.pages
        await send(writer, direction=initial, panels=panels, desktop=self.pc_owns)
        if panels:
            opening = packet_panel(await receive(reader, 6), "opening")
            self.check_route()
            await send(writer, take=True)
            self.local_panel = opening
            self.panel_writer = writer
            self.transfer(opening if self.pc_owns else "away")
            self.switch_page()
        try:
            if self.pages:
                await self.panel_exchange(reader, writer, initial)
            else:
                await self.exchange(reader, writer, initial)
        finally:
            if panels:
                self.panel_writer = None
                self.transfer("end")

    async def scan(self):
        candidates = {}
        if self.pairing:
            self.ui.state("discover")
        elif self.headset and self.links.saved and not self.pending_copy():
            self.ui.state("looking")
        for address in await self.addresses():
            writer = None
            try:
                reader, writer, cert = await self.connect(address)
                await self.revoke(address, cert)
                known = next((key for key, peer in self.links.saved.items()
                              if peer["certificate"] == cert), None)
                if self.pairing and cert not in candidates:
                    # Frame may have unpaired while the PC was offline.
                    await send(writer, action="hello", link=known)
                    hello = await receive(reader, 4)
                    if known and hello.get("gone") is True:
                        self.links.forget(known, remote=True)
                        known = None
                    if not known:
                        candidates[cert] = (address, label(hello["name"]))
                elif not self.pairing and known and self.matches(self.links.saved[known]):
                    await self.resume(reader, writer, known, address)
            except NETWORK_ERRORS:
                pass
            finally:
                self.active = None
                if writer:
                    writer.close()
        if self.pairing:
            await self.pair(candidates)

    async def pc(self):
        # Idle unpaired PCs never discover or request a code. One task owns
        # the PC link at a time. Copy decisions are independent UI events.
        while True:
            self.changed.clear()
            while not self.ui.inbox.empty():
                self.ui.inbox.get_nowait()
            ask = self.pending_copy()
            live = any(self.matches(p) for p in self.links.saved.values())
            pairing = self.pairing
            if ask and not pairing:
                self.ui.state("direction " + ask)
            play = self.companion_idle()
            revoke = self.links.revoked and time.monotonic() >= self.retry_revocation
            if pairing or live or revoke:
                self.retry_revocation = time.monotonic() + 60
                self.job = asyncio.create_task(self.scan())
            elif play:
                self.job = asyncio.create_task(self.companion_scan())
            else:
                if not ask:
                    self.ui.state(self.status)
                if self.links.revoked:
                    try:
                        await asyncio.wait_for(self.changed.wait(), max(.1, self.retry_revocation - time.monotonic()))
                    except asyncio.TimeoutError:
                        pass
                else:
                    await self.changed.wait()
                continue
            try:
                await self.job
            except asyncio.CancelledError:
                if not self.changed.is_set():
                    raise
            except NETWORK_ERRORS:
                self.status = "failed" if pairing else "idle"
            finally:
                self.job = None
                self.active = None
            if self.changed.is_set():
                continue
            if pairing:
                self.pairing = False
                self.ui.state(self.status)
                continue
            ask = self.pending_copy()
            self.ui.state("direction " + ask if ask else "looking" if live else self.status)
            try:
                await asyncio.wait_for(self.changed.wait(), 4 if live or play else 60)
            except asyncio.TimeoutError:
                pass


async def main():
    os.umask(0o077)
    args = argparse.ArgumentParser()
    args.add_argument("role", choices=["pc", "frame"])
    args.add_argument("config", type=Path)
    args.add_argument("models", type=Path)
    args.add_argument("--offline", action="store_true")
    options = args.parse_args()
    sock = socket.socket(fileno=3)
    ui = Control(sock)
    replica = Replica(options.config, options.models, options.role)
    service = Service(replica, ui)
    if options.offline:
        await ui.listen()
        return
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
