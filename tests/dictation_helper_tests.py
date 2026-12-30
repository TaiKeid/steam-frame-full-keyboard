"""Dictation helper tests with synthetic audio, a fake recorder and a local fake server.

No microphone, network or real speech server is used; servers listen on
127.0.0.1 only and every file lives in a temporary directory.
"""
import collections
import contextlib
import gzip
import hashlib
import http.server
import importlib.util
import io
import json
import math
import os
from pathlib import Path
import queue
import random
import shutil
import socket
import ssl
import stat
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock
import wave

HELPER = Path(sys.argv.pop(1)).resolve()
spec = importlib.util.spec_from_file_location("dictation_helper", HELPER)
d = importlib.util.module_from_spec(spec)
spec.loader.exec_module(d)

FRAME = d.FRAME_SAMPLES


def zeros(seconds):
    return b"\0\0" * int(seconds * d.RATE)


def noise(seconds, db, seed=1):
    rng = random.Random(seed)
    sigma = 32768 * 10 ** (db / 20)
    samples = [max(-32768, min(32767, int(rng.gauss(0, sigma)))) for _ in range(int(seconds * d.RATE))]
    return b"".join(x.to_bytes(2, "little", signed=True) for x in samples)


def speech(seconds, db=-24, background=None, seed=2):
    """A syllable-like tone: 200 Hz bursts with short dips, plus optional background noise."""
    rng = random.Random(seed)
    amplitude = 32768 * 10 ** (db / 20) * math.sqrt(2)
    out = []
    for i in range(int(seconds * d.RATE)):
        t = i / d.RATE
        envelope = 1.0 if (t % 0.25) < 0.2 else 0.05  # dips between syllables
        value = amplitude * envelope * math.sin(2 * math.pi * 200 * t)
        if background is not None:
            value += rng.gauss(0, 32768 * 10 ** (background / 20))
        out.append(max(-32768, min(32767, int(value))))
    return b"".join(x.to_bytes(2, "little", signed=True) for x in out)


def run_detector(pcm):
    detector = d.PhraseDetector()
    events = []
    for offset in range(0, len(pcm) - d.FRAME_BYTES + 1, d.FRAME_BYTES):
        events.extend(detector.feed(pcm[offset:offset + d.FRAME_BYTES]))
    return detector, events


def phrases(events):
    return [e[1] for e in events if e[0] == "end"]


class Detection(unittest.TestCase):
    def test_speech_between_gate_zeros_is_one_phrase_with_preroll(self):
        _, events = run_detector(zeros(1) + speech(1.0) + zeros(1.5))
        ended = phrases(events)
        self.assertEqual([e[0] for e in events if e[0] in ("start", "end")], ["start", "end"])
        self.assertIsNotNone(ended[0])
        seconds = len(ended[0]) / (2 * d.RATE)
        self.assertGreater(seconds, 1.0)
        self.assertLess(seconds, 1.0 + 0.3 + d.TAIL_FRAMES / d.FRAMES_PER_SECOND + 0.05)

    def test_background_noise_while_the_gate_is_open_is_not_speech(self):
        # A dishwasher at -40 dBFS around speech at -24 dBFS, as on the Frame.
        pcm = zeros(0.5) + speech(1.5, background=-40) + noise(1.0, -40) + zeros(1)
        _, events = run_detector(pcm)
        ended = [p for p in phrases(events) if p]
        self.assertEqual(len(ended), 1)
        # The phrase ends during the open-gate noise, not only once the gate closes.
        self.assertLess(len(ended[0]) / (2 * d.RATE), 0.3 + 1.5 + 0.8)

    def test_steady_noise_without_speech_starts_no_lasting_phrase(self):
        _, events = run_detector(noise(6, -40))
        self.assertFalse([p for p in phrases(events) if p])

    def test_a_click_is_dropped(self):
        _, events = run_detector(zeros(0.5) + speech(0.1) + zeros(1))
        self.assertEqual(phrases(events), [None])

    def test_long_speech_is_split_without_shared_audio(self):
        pcm = speech(30)
        _, events = run_detector(pcm + zeros(1))
        ended = [p for p in phrases(events) if p]
        self.assertEqual(len(ended), 2)
        self.assertLessEqual(len(ended[0]), d.MAX_PHRASE_FRAMES * d.FRAME_BYTES)
        self.assertLessEqual(sum(len(p) for p in ended), len(pcm) + 0.3 * 2 * d.RATE)

    def test_sixty_seconds_without_speech_stops(self):
        _, events = run_detector(zeros(61))
        self.assertIn(("silence",), events)

    def test_pause_finishes_the_phrase_being_spoken(self):
        detector, _ = run_detector(zeros(0.5) + speech(1.0))
        self.assertIsNotNone(detector.finish())
        self.assertIsNone(detector.finish())

    def test_levels_are_flat_in_silence_and_rate_limited(self):
        _, events = run_detector(zeros(1) + speech(1))
        levels = [e[1] for e in events if e[0] == "level"]
        self.assertEqual(len(levels), 2 * d.FRAMES_PER_SECOND // d.LEVEL_EVERY)
        self.assertEqual(set(levels[:10]), {0})
        self.assertGreater(max(levels), 100)


class Cleanup(unittest.TestCase):
    def test_trims_annotations_and_controls(self):
        self.assertEqual(d.clean(" [BLANK_AUDIO] Hello\x07 (music) world ♪\n", "en", 3), ("Hello world", None))

    def test_collapses_runs_of_four_or_more(self):
        self.assertEqual(d.clean("no no no no no stop", "en", 5)[0], "no stop")
        self.assertEqual(d.clean("no no no stop", "en", 5)[0], "no no no stop")
        self.assertEqual(d.clean("ありがとうありがとうありがとうありがとう", "ja", 5)[0], "ありがとう")

    def test_rejects_empty_invalid_and_too_long(self):
        self.assertEqual(d.clean(" [BLANK_AUDIO] ", "en", 1), (None, "empty"))
        self.assertEqual(d.clean("bad \ud800", "en", 1), (None, "invalid"))
        self.assertEqual(d.clean(None, "en", 1), (None, "invalid"))
        self.assertEqual(d.clean(" ".join(f"w{i}" for i in range(40)), "en", 1)[1], "too-long")


class Targets(unittest.TestCase):
    def test_server_and_url_forms(self):
        own = d.Target(server="192.168.1.20")
        self.assertEqual((own.https, own.host, own.port), (None, "192.168.1.20", 8031))
        self.assertEqual(own.paths, ["/v1/audio/transcriptions", "/inference"])
        self.assertEqual(d.Target(server="[fd00::1]:9000").host, "fd00::1")
        for address, scheme, host, port, paths in [
                ("https://voice.local", True, "voice.local", 443, own.paths),
                ("http://desk/", False, "desk", 80, own.paths),
                ("desk:8031/inference", None, "desk", 8031, ["/inference"]),
                ("https://[fd00::1]:9000/openai/v1/", True, "fd00::1", 9000,
                 ["/openai/v1/audio/transcriptions"]),
                ("http://desk:8080/speech/run", False, "desk", 8080, ["/speech/run"])]:
            with self.subTest(address=address):
                target = d.Target(server=address)
                self.assertEqual((target.https, target.host, target.port, target.paths),
                                 (scheme, host, port, paths))
        for bad in ("http://", "https:///path", "ftp://desk", "desk:0", "https://desk:65536",
                    "http://user:pw@host", "desk/q?key=x", "host/#x", "a" * 257):
            with self.subTest(address=bad), self.assertRaises(d.Failure):
                d.Target(server=bad)
        for bad in [dict(), dict(server="a b"), dict(server="host:99999"), dict(server="a", language="EN")]:
            with self.subTest(bad=bad), self.assertRaises(d.Failure):
                d.Target(**bad)

    def test_ambiguous_numeric_hosts_never_reach_the_resolver(self):
        for host in ("127.0.0.010", "010.0.0.1", "192.168.001.8", "10.0.0.08", "127.1",
                     "0x7f000001", "127.0x0.0.1", "2130706433", "256.0.0.1", "10.0.0.1."):
            for address in (host, f"http://{host}:8031/v1", f"https://{host}/inference"):
                with self.subTest(address=address), self.assertRaises(d.Failure):
                    d.Target(server=address)
        for host in ("127.0.0.10", "010.speech.local", "10.0.0.1", "0xbox"):
            self.assertEqual(d.Target(server=host).host, host)

    def test_scoped_ipv6_addresses(self):
        for host in ("fe80::1%wlan0", "fe80::1%WiFi.2", "fe80::1%2", "::1"):
            for target in (d.Target(server=f"[{host}]:8031/v1"), d.Target(server=f"https://[{host}]:8031/v1")):
                self.assertEqual((target.host, target.port), (host, 8031))
        for host in ("fe80::1%", "fe80::1%a%b", "fe80::1%..", "fe80::1%a b",
                     "fe80::1%abcdefghijklmnop", "fe80::1%a@b", "abc%lo", "fe80:::1%lo"):
            for arg in (dict(server=f"[{host}]"), dict(server=f"https://[{host}]")):
                with self.subTest(arg=arg), self.assertRaises(d.Failure):
                    d.Target(**arg)
        first = d.Target(server="[fe80::1%WiFi]")
        other = d.Target(server="[fe80::1%wifi]")
        other.share_retry(first)
        self.assertIsNot(other.retry, first.retry)


class CaptureBoundaries(unittest.TestCase):
    """Real detector, phrase queue and dispatcher, without a microphone or server."""

    def setUp(self):
        h = self.helper = d.Helper.__new__(d.Helper)
        h.detector = d.PhraseDetector()
        h.direct = h.capturing = False
        h.current = h.target = h.inflight = None
        h.live_prompt, h.live_asked, h.live_frames = None, False, 0
        h.next_id = 1
        h.queue, h.jobs = collections.deque(), queue.Queue()
        h.results, h.download_events = queue.Queue(), queue.Queue()
        h.ca_file = None
        h.wake_read, h.wake_write = os.pipe()
        self.addCleanup(os.close, h.wake_read)
        self.addCleanup(os.close, h.wake_write)
        h.send, h.send_level = mock.Mock(), mock.Mock()
        h.start_recorder, h.stop_recorder = mock.Mock(), mock.Mock()
        h.engine = mock.Mock()
        h.engine.recognize.return_value = ("text", "local")
        h.pending_audio = b""

    def start(self, **config):
        self.helper.command(dict(op="configure", language="ru", **config))
        self.helper.set_capture(True)

    def feed(self, marker, count):
        data = marker.to_bytes(2, "little") * FRAME * count
        self.helper.feed_audio(data, d.server_down(self.helper.target))
        return data

    def next_job(self):
        h = self.helper
        h.pump()
        if h.jobs.empty():
            ident = h.queue[0].id if h.queue else h.current
            h.command(dict(op="prompt", id=ident, text=""))
            h.pump()
        return h.jobs.get_nowait()

    def test_capture_boundaries_discard_preroll_before_live_and_final_requests(self):
        for original in (dict(device="/model"), dict(server="old"), dict(server="new")):
            with self.subTest(original=original):
                h = self.helper
                self.start(**original)
                self.feed(20, 13)
                self.feed(4000, 1)
                self.assertIsNone(h.current)
                h.pending_audio = b"\x11"
                h.set_capture(False)
                self.assertFalse(h.pending_audio or h.detector.history or h.detector.run)
                self.start(server="new", live=True)
                # Retain normal pre-roll, but only from this capture.
                expected = self.feed(30, 3) + self.feed(3000, d.LIVE_FIRST_FRAMES)
                for final in (False, True):
                    if final:
                        h.set_capture(False)
                    target, pcm, _, _, is_final = self.next_job()
                    self.assertEqual(target.host, "new")
                    self.assertEqual(is_final, final)
                    self.assertTrue(pcm == expected, "only new capture samples reach the worker")
                    h.inflight = None
                h.queue.clear()

    def test_pause_seals_active_phrase_before_starting_another_capture(self):
        h = self.helper
        self.start(device="/model")
        first = self.feed(3000, 15)
        h.set_capture(False)
        self.start(server="new")
        second = self.feed(4000, 15)
        h.set_capture(False)
        self.assertEqual(len(h.queue), 2)
        self.assertFalse(h.queue[0].target.paths)
        self.assertEqual(h.queue[1].target.host, "new")
        self.assertTrue(h.queue[0].pcm == first and h.queue[1].pcm == second)

    def finish_job(self):
        h = self.helper
        h.run_job(self.next_job())
        h.finish_request()
        self.assertIsNone(h.inflight)

    def test_queued_speech_stays_local_after_expiry_and_recovery(self):
        h = self.helper
        with mock.patch.object(d.time, "monotonic", return_value=126) as clock, \
                mock.patch.object(d, "recognize_server", return_value=("text", "remote")) as server:
            self.start(server="desk", fallback=True, device="/model")
            h.target.retry.until = 130
            old = self.feed(3000, 15)
            clock.return_value = 129
            h.set_capture(False)
            self.start(server="desk", fallback=True, device="/model")
            self.feed(30, 2)  # Give the adaptive floor a quiet reference.
            self.feed(3100, 15)
            clock.return_value = 132
            self.finish_job()
            self.assertTrue(h.engine.recognize.call_args.args[3] == old)
            h.target.retry.until = 145
            self.feed(3200, 15)
            h.target.retry.until = 0  # The server recovered before the phrase ended.
            h.set_capture(False)
            self.finish_job()
            server.assert_not_called()
            self.assertEqual(h.engine.recognize.call_count, 2)
            finals = [c for c in h.send.call_args_list if c.args[0] == "text"]
            self.assertEqual([c.kwargs["id"] for c in finals], [1, 2])
            self.assertTrue(all(c.kwargs["device"] for c in finals))
            self.start(server="desk", fallback=True, device="/model")
            fresh = self.feed(3300, 15)
            h.set_capture(False)
            self.finish_job()
            server.assert_called_once()
            self.assertTrue(server.call_args.args[1] == fresh)

    def test_no_live_or_final_upload_when_backoff_overlaps_an_active_phrase(self):
        h = self.helper
        with mock.patch.object(d.time, "monotonic", return_value=110) as clock, \
                mock.patch.object(d, "recognize_server", return_value=("text", "remote")) as server:
            self.start(server="desk", fallback=True, device="/model", live=True)
            self.feed(30, 8)
            self.feed(3000, 10)
            h.target.retry.until = 130
            self.feed(3200, 10)
            clock.return_value = 132
            self.feed(3100, 60)
            h.pump_live()
            self.assertFalse(h.live_asked)
            self.assertTrue(h.jobs.empty())
            h.set_capture(False)
            self.finish_job()
            server.assert_not_called()
            h.engine.recognize.assert_called_once()

    def test_split_frame_and_preroll_cannot_cross_the_retry_boundary(self):
        h = self.helper
        with mock.patch.object(d.time, "monotonic", return_value=129) as clock, \
                mock.patch.object(d, "recognize_server", return_value=("text", "remote")) as server:
            self.start(server="desk", fallback=True, device="/model", live=True)
            h.target.retry.until = 130
            quiet = (20).to_bytes(2, "little") * FRAME
            h.feed_audio(quiet[:17], True)
            clock.return_value = 131
            h.feed_audio(quiet[17:], False)
            self.feed(30, 3)
            self.feed(3000, d.LIVE_FIRST_FRAMES)
            h.pump_live()
            self.assertFalse(h.live_asked)
            self.feed(0, d.END_FRAMES)
            self.finish_job()
            server.assert_not_called()
            self.assertTrue(h.engine.recognize.call_args.args[3].startswith(quiet))
            # A later phrase in the very same session may use live and final uploads.
            fresh = self.feed(30, 3) + self.feed(4000, d.LIVE_FIRST_FRAMES)
            self.finish_job()
            h.set_capture(False)
            self.finish_job()
            self.assertEqual(server.call_count, 2)
            self.assertTrue(all(c.args[1] == fresh for c in server.call_args_list))

    def test_recorder_backlog_on_expiry_is_drained_locally(self):
        h = self.helper
        h.recorder = mock.Mock()
        with mock.patch.object(d.time, "monotonic", return_value=129) as clock, \
                mock.patch.object(d, "recognize_server", return_value=("text", "remote")) as server:
            self.start(server="desk", fallback=True, device="/model")
            h.target.retry.until = 130
            quiet = (20).to_bytes(2, "little") * FRAME
            voice = (3000).to_bytes(2, "little") * FRAME * 15
            with mock.patch.object(os, "read", side_effect=[quiet, quiet * 50, voice]), \
                    mock.patch.object(d.select, "select", side_effect=[([1], [], []), ([], [], [])]):
                h.read_audio()
                clock.return_value = 131
                h.read_audio()
                h.read_audio()
            h.set_capture(False)
            self.finish_job()
            server.assert_not_called()
            h.engine.recognize.assert_called_once()


class Ownership(unittest.TestCase):
    def test_timeout_origin_survives_server_backoff_and_reconfiguration(self):
        helper = d.Helper.__new__(d.Helper)
        helper.results, helper.ca_file = queue.Queue(), None
        helper.wake_write = -1
        engine = mock.Mock()
        engine.recognize.return_value = ("error", "timeout")
        local = d.Target(device="/model", language="ru", engine=engine)
        remote = d.Target(server="remote")
        fallback = d.Target(server="remote", device="/model", fallback=True,
                            language="ru", engine=engine)
        fallback.retry.until = time.monotonic() + d.SERVER_RETRY
        with mock.patch.object(d, "recognize_server", return_value=("error", "timeout")) as server:
            for target in (local, fallback, remote):
                expected = "timeout" if target is remote else "device-timeout"
                helper.target = local if target is remote else remote
                conn = d.Connection()
                helper.run_job((target, PCM, "", conn, True))
                self.assertEqual(helper.results.get_nowait()[1], ("error", expected))
                helper.inflight = ("phrase", d.Phrase(1, PCM, target), conn)
                helper.started = time.monotonic() - helper.request_limit() - 2
                helper.fail = mock.Mock()
                helper.check_timeout()
                helper.fail.assert_called_once_with(expected)
            server.assert_called_once()

    def test_stale_partial_cannot_abort_new_capture_or_use_its_timeout(self):
        for fallback in (False, True):
            helper = d.Helper.__new__(d.Helper)
            helper.target = d.Target(server="old", device="/model", fallback=fallback)
            helper.live = helper.capturing = True
            helper.detector = mock.Mock(phrase=PCM * 4)
            helper.current, helper.live_prompt, helper.live_frames = 7, "", 0
            helper.current_local = False
            helper.jobs = queue.Queue()
            helper.fail = mock.Mock()
            helper.pump_live()
            _, phrase, connection = helper.inflight
            self.assertEqual(phrase.id, 7)
            self.assertEqual(helper.partial_failure_stops_capture(phrase), not fallback)
            helper.target = d.Target(device="/new", language="ja")
            self.assertFalse(helper.partial_failure_stops_capture(phrase))
            self.assertEqual(helper.request_limit(), d.REQUEST_TIMEOUT)
            helper.started -= d.REQUEST_TIMEOUT + 2
            helper.check_timeout()
            helper.fail.assert_not_called()
            self.assertTrue(connection.aborted)
            self.assertIsNone(helper.inflight)

    def test_a_queued_phrase_keeps_the_target_it_was_recorded_for(self):
        # Reload or Apply can restart capture with another server or model
        # while earlier phrases still wait their turn; they stay with theirs.
        helper = d.Helper.__new__(d.Helper)
        helper.engine = None
        helper.target = None
        helper.queue, helper.jobs, helper.inflight = collections.deque(), queue.Queue(), None
        helper.current, helper.live_prompt, helper.live_asked = 1, "", True
        helper.configure({"server": "old.invalid:8031", "language": "en"})
        old = helper.target
        audio = b"\0\0" * 4000
        helper.end_phrase(audio)
        helper.configure({"server": "http://new.invalid/v1", "model": "new-model", "language": "en"})
        helper.queue[0].prompt = ""
        helper.pump()
        target, pcm, prompt, connection, fallback = helper.jobs.get_nowait()
        self.assertEqual(pcm, audio)
        self.assertIs(target, old, "the phrase goes to the server it was recorded for")
        self.assertEqual(helper.request_limit(), d.REQUEST_TIMEOUT, "and is timed as a request to it")


class FakeServer:
    """Records each request; `reply` decides the response for every path."""

    def __init__(self, tls_context=None):
        self.requests = []
        self.reply = lambda path, fields: (200, json.dumps({"text": " hello\n"}).encode())
        self.delay = 0
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                length = int(self.headers["Content-Length"])
                body = self.rfile.read(length)
                fields = parse_multipart(self.headers["Content-Type"], body)
                outer.requests.append((self.path, dict(self.headers), fields))
                if outer.delay:
                    time.sleep(outer.delay)
                status, data = outer.reply(self.path, fields)
                self.send_response(status)
                if status == 302:
                    self.send_header("Location", "https://example.invalid/steal")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                with contextlib.suppress(OSError):
                    self.wfile.write(data)

            def log_message(self, *args):
                pass

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        if tls_context:
            self.server.socket = tls_context.wrap_socket(self.server.socket, server_side=True)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()


def parse_multipart(content_type, body):
    boundary = content_type.split("boundary=")[1].encode()
    fields = {}
    for part in body.split(b"--" + boundary)[1:-1]:
        head, _, value = part.strip(b"\r\n").partition(b"\r\n\r\n")
        name = head.split(b'name="')[1].split(b'"')[0].decode()
        if b"filename=" in head:
            fields["filename"] = head.split(b'filename="')[1].split(b'"')[0].decode()
        fields[name] = value
    return fields


def make_ca(directory):
    """A throwaway CA and a 127.0.0.1 certificate, or None without openssl."""
    if not shutil.which("openssl"):
        return None
    run = lambda *a: subprocess.run(["openssl", *a], cwd=directory, check=True, capture_output=True)
    run("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", "ca.key", "-out", "ca.pem",
        "-days", "1", "-subj", "/CN=Full Keyboard test CA",
        "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign")
    run("req", "-newkey", "rsa:2048", "-nodes", "-keyout", "server.key", "-out", "server.csr",
        "-subj", "/CN=127.0.0.1")
    # Strict X.509 checks in newer Python versions need these extensions.
    Path(directory, "ext").write_text("subjectAltName=IP:127.0.0.1,IP:fe80::1,IP:::1\nbasicConstraints=CA:FALSE\n"
                                      "keyUsage=critical,digitalSignature,keyEncipherment\n"
                                      "extendedKeyUsage=serverAuth\n"
                                      "authorityKeyIdentifier=keyid,issuer\nsubjectKeyIdentifier=hash\n")
    run("x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial",
        "-out", "server.pem", "-days", "1", "-extfile", "ext")
    return Path(directory)


PCM = speech(1.0)


class Requests(unittest.TestCase):
    def setUp(self):
        self.server = FakeServer()
        self.addCleanup(self.server.close)
        self.target = d.Target(server=f"127.0.0.1:{self.server.port}", language="en")

    def recognize(self, target=None, prompt="Earlier text.", ca_file=None):
        return d.recognize(target or self.target, PCM, prompt, d.Connection(), ca_file)

    def test_request_fields_and_upload(self):
        self.assertEqual(self.recognize(), ("text", "hello"))
        path, headers, fields = self.server.requests[0]
        self.assertEqual(path, "/v1/audio/transcriptions")
        self.assertEqual(fields["filename"], "phrase.wav")
        self.assertEqual((fields["language"], fields["prompt"], fields["temperature"], fields["response_format"]),
                         (b"en", b"Earlier text.", b"0", b"json"))
        self.assertNotIn("model", fields)
        with wave.open(io.BytesIO(fields["file"])) as wav:
            self.assertEqual((wav.getframerate(), wav.getnchannels(), wav.getsampwidth()), (16000, 1, 2))
        self.assertNotIn("Authorization", headers)

    def test_self_hosted_model_only_when_configured(self):
        target = d.Target(server=f"http://127.0.0.1:{self.server.port}/v1", model="whisper-large-v3-turbo")
        self.recognize(target)
        _, headers, fields = self.server.requests[0]
        self.assertEqual(fields["model"], b"whisper-large-v3-turbo")
        self.assertNotIn("Authorization", headers)

    def test_model_limit_matches_config_bytes(self):
        address = f"http://127.0.0.1:{self.server.port}"
        for model in ("a" * 128, "a" * 129, "é" * 128):
            with self.subTest(size=len(model.encode())):
                self.assertEqual(self.recognize(d.Target(server=address, model=model)), ("text", "hello"))
                self.assertEqual(self.server.requests[-1][2]["model"], model.encode())
        for model in ("é" * 128 + "a", "a" * 257, "bad\nname", "\ud800"):
            with self.assertRaises(d.Failure):
                d.Target(server=address, model=model)

    def test_automatic_protocol_and_explicit_addresses(self):
        address = f"127.0.0.1:{self.server.port}"
        connects = []
        original = d.http.client.HTTPSConnection.connect

        def track(client):
            connects.append(client.port)
            return original(client)

        with mock.patch.object(d.http.client.HTTPSConnection, "connect", track):
            for _ in range(2):
                self.assertEqual(self.recognize(), ("text", "hello"))
            self.assertEqual(connects, [self.server.port])
            self.assertIs(self.target.selected_https, False)
            plain = d.Target(server=f"http://{address}/custom/inference")
            self.assertEqual(self.recognize(plain), ("text", "hello"))
            self.assertEqual(connects, [self.server.port])
            self.assertEqual(self.server.requests[-1][0], "/custom/inference")
            secure = d.Target(server=f"https://{address}/v1")
            self.assertEqual(self.recognize(secure), ("error", "unreachable"))
            self.assertEqual(len(self.server.requests), 3)

    def test_plain_http_reply_on_different_openssl_versions(self):
        for reason in ("WRONG_VERSION_NUMBER", "RECORD_LAYER_FAILURE"):
            failure = ssl.SSLError()
            failure.reason = reason
            target = d.Target(server=f"127.0.0.1:{self.server.port}")
            with self.subTest(reason=reason), mock.patch.object(
                    d.http.client.HTTPSConnection, "connect", side_effect=failure):
                self.assertEqual(self.recognize(target), ("text", "hello"))
                self.assertIs(target.selected_https, False)

    def test_inference_fallback_is_remembered(self):
        self.server.reply = lambda path, f: ((200, b'{"text":"ok"}') if path == "/inference" else (404, b""))
        self.assertEqual(self.recognize(), ("text", "ok"))
        self.assertEqual(self.recognize(), ("text", "ok"))
        self.assertEqual([r[0] for r in self.server.requests],
                         ["/v1/audio/transcriptions", "/inference", "/inference"])

    def test_status_codes_and_bad_replies(self):
        cases = [((401, b""), ("error", "server-error")), ((403, b""), ("error", "server-error")),
                 ((429, b""), ("error", "rate-limited")), ((500, b"{}"), ("error", "server-error")),
                 ((302, b""), ("error", "server-error")), ((200, b"not json"), ("error", "bad-reply")),
                 ((200, b'{"no":"text"}'), ("error", "bad-reply")),
                 ((200, b'{"text":"' + b"a" * (70 * 1024) + b'"}'), ("error", "bad-reply")),
                 ((200, b'{"text":"\xff"}'), ("dropped", "invalid")),
                 ((200, b'{"text":" [BLANK_AUDIO]"}'), ("dropped", "empty"))]
        for reply, expected in cases:
            with self.subTest(reply=reply[0]):
                self.server.reply = lambda path, f, reply=reply: reply
                self.assertEqual(self.recognize(), expected)

    def test_redirects_are_not_followed(self):
        self.server.reply = lambda path, f: (302, b"")
        self.recognize()
        self.assertEqual(len(self.server.requests), 1)

    def test_unreachable_and_timeout(self):
        closed = socket.socket()
        closed.bind(("127.0.0.1", 0))
        port = closed.getsockname()[1]
        closed.close()
        self.assertEqual(self.recognize(d.Target(server=f"127.0.0.1:{port}")), ("error", "unreachable"))
        self.server.delay = 1.5
        previous, d.REQUEST_TIMEOUT = d.REQUEST_TIMEOUT, 0.5
        try:
            self.assertEqual(self.recognize(), ("error", "timeout"))
        finally:
            d.REQUEST_TIMEOUT = previous

    def test_a_host_that_never_answers_fails_fast(self):
        # A silently dropping host: connect() hangs until CONNECT_TIMEOUT,
        # not the whole request time, so the fallback can start.
        previous, d.CONNECT_TIMEOUT = d.CONNECT_TIMEOUT, 0.3
        self.addCleanup(setattr, d, "CONNECT_TIMEOUT", previous)
        started = time.monotonic()
        self.assertEqual(self.recognize(d.Target(server="10.255.255.1:8031")), ("error", "unreachable"))
        self.assertLess(time.monotonic() - started, 2.0)

    def test_refusal_retry_is_independent_of_protocol_selection(self):
        original = d.http.client.HTTPConnection.connect
        for refused, expected, uploads in [
                ({1}, ["https", "https", "http"], 1),
                ({2}, ["https", "http", "http"], 1),
                ({1, 3}, ["https", "https", "http"], 0)]:
            attempts = []

            def connect(client):
                attempts.append("https" if isinstance(client, d.http.client.HTTPSConnection) else "http")
                self.assertEqual(client.port, self.server.port)
                if len(attempts) in refused:
                    raise ConnectionRefusedError()
                return original(client)

            target = d.Target(server=f"127.0.0.1:{self.server.port}")
            before = len(self.server.requests)
            with self.subTest(refused=refused), mock.patch.object(
                    d.http.client.HTTPConnection, "connect", connect), mock.patch.object(d.time, "sleep") as sleep:
                result = self.recognize(target)
                self.assertEqual(attempts, expected)
                sleep.assert_called_once_with(0.2)
                self.assertEqual(len(self.server.requests) - before, uploads)
                self.assertEqual(result, ("text", "hello") if uploads else ("error", "unreachable"))

    def test_only_a_refused_connection_is_retried(self):
        # A refusal is retried once. A connect that timed out already
        # took CONNECT_TIMEOUT, so trying again would double the wait.
        for error, attempts in ((ConnectionRefusedError(), 2), (socket.timeout(), 1)):
            with mock.patch.object(d.http.client.HTTPConnection, "connect", side_effect=error) as connect:
                self.assertEqual(self.recognize(), ("error", "unreachable"))
            self.assertEqual(connect.call_count, attempts, type(error).__name__)

    def test_queued_shell_target_withholds_context_even_after_reconfigure(self):
        old = d.Target(server=f"127.0.0.1:{self.server.port}", language="ja", device_prompt="hint",
                       withhold_context=True)
        queued = d.Phrase(7, PCM, old)
        current = d.Target(device="/models/whisper", language="en")
        self.assertFalse(current.withhold_context)
        for partial in (True, False):
            d.recognize(queued.target, PCM, "draft", d.Connection(), None, fallback=not partial)
            self.assertEqual(self.server.requests[-1][2]["prompt"], b"hint")
        d.recognize(self.target, PCM, "draft", d.Connection(), None)
        self.assertEqual(self.server.requests[-1][2]["prompt"], b"draft")

    def test_resume_shares_only_the_unchanged_endpoints_retry_deadline(self):
        helper = d.Helper.__new__(d.Helper)
        helper.target = helper.inflight = None
        helper.engine = mock.Mock()
        helper.engine.recognize.return_value = ("text", "local")
        helper.current, helper.live_prompt, helper.live_frames = 7, "", 0
        helper.jobs, helper.capturing = queue.Queue(), True
        helper.detector = mock.Mock(phrase=PCM * 4)
        config = dict(server="desk", device="/models/fixture.bin", fallback=True, live=True,
                      language="ru", device_prompt="original")
        helper.configure(config)
        old = helper.target
        with mock.patch.object(d.time, "monotonic", return_value=100) as clock, \
                mock.patch.object(d, "recognize_server") as server:
            server.return_value = ("error", "unreachable")
            self.assertEqual(self.recognize(old), ("device-text", "local"))
            for seconds in (1, 5, d.SERVER_RETRY - 1):
                clock.return_value = 100 + seconds
                helper.configure(dict(config, server="DESK:8031", language="uk", device_prompt="new"))
                self.assertIsNot(helper.target, old)
                self.assertEqual(self.recognize(helper.target), ("device-text", "local"))
                helper.pump_live()
                self.assertTrue(helper.jobs.empty())
            self.assertEqual((old.language, old.device_prompt), ("ru", "original"))
            server.assert_called_once()
            clock.return_value = 100 + d.SERVER_RETRY
            server.return_value = ("text", "remote")
            self.assertEqual(self.recognize(helper.target), ("text", "remote"))
            self.assertEqual(server.call_count, 2)
            self.assertEqual(old.retry.until, 0)
            # A late failure affects a resumed target, but never another port.
            server.return_value = ("error", "timeout")
            self.recognize(old)
            self.assertTrue(d.server_down(helper.target))
            helper.configure(dict(config, server="desk:8032"))
            self.assertFalse(d.server_down(helper.target))
            helper.pump_live()
            self.assertEqual(helper.jobs.qsize(), 1)
            self.assertTrue(d.server_down(old))

    def test_retry_is_scoped_to_transport_host_port_and_path(self):
        old = d.Target(server="https://desk/v1", device="/model", fallback=True)
        old.retry.until = time.monotonic() + d.SERVER_RETRY
        for url in ("http://desk/v1", "https://other/v1", "https://desk:444/v1", "https://desk/v2"):
            target = d.Target(server=url, device="/model", fallback=True)
            target.share_retry(old)
            self.assertFalse(d.server_down(target))
        probe = d.Target(server="https://desk:443/v1/")
        probe.share_retry(old)
        with mock.patch.object(d, "recognize_server", return_value=("text", "ok")):
            self.assertEqual(self.recognize(probe), ("text", "ok"))
        self.assertFalse(d.server_down(old))

    def test_invalid_server_test_does_not_end_local_fallback(self):
        target = d.Target(server=f"http://127.0.0.1:{self.server.port}", device="/model", fallback=True)
        target.retry.until = time.monotonic() + d.SERVER_RETRY
        self.server.reply = lambda path, fields: (200, b"\xff")
        result = d.recognize(target, PCM, "", d.Connection(testing=True), None, fallback=False)
        self.assertEqual(result, ("error", "bad-reply"))
        self.assertTrue(d.server_down(target))
        self.server.reply = lambda path, fields: (200, b'{"text":""}')
        result = d.recognize(target, PCM, "", d.Connection(testing=True), None, fallback=False)
        self.assertEqual(result, ("dropped", "empty"))
        self.assertFalse(d.server_down(target))

    def test_the_fallback_skips_a_server_that_just_failed(self):
        # With the fallback, a server that is down is asked once, then skipped
        # for SERVER_RETRY, and asked again after that; a success clears it.
        replies = []
        class Device:
            def recognize(self, model, language, prompt, pcm, connection):
                return "text", "on device"
        target = d.Target(server="127.0.0.1:9", language="en", device="/models/fixture.bin",
                          fallback=True, engine=Device())
        previous, d.SERVER_RETRY = d.SERVER_RETRY, 0.3
        self.addCleanup(setattr, d, "SERVER_RETRY", previous)
        def server(*args):
            replies.append(1)
            return replies_left.pop(0)
        replies_left = [("error", "unreachable"), ("error", "timeout"), ("text", "server")]
        with mock.patch.object(d, "recognize_server", side_effect=server):
            for _ in range(3):
                self.assertEqual(self.recognize(target), ("device-text", "on device"))
            self.assertEqual(len(replies), 1, "phrases after the failure go straight to the device")
            self.assertTrue(d.server_down(target), "and live words pause meanwhile")
            time.sleep(0.35)
            self.assertFalse(d.server_down(target))
            self.assertEqual(self.recognize(target), ("device-text", "on device"))
            self.assertEqual(len(replies), 2, "after the wait the next phrase asks the server again")
            time.sleep(0.35)
            self.assertEqual(self.recognize(target), ("text", "server"))
            self.assertFalse(d.server_down(target), "a server that answers is used again at once")
        without = d.Target(server="127.0.0.1:9", language="en")
        with mock.patch.object(d, "recognize_server", return_value=("error", "unreachable")):
            self.recognize(without)
        self.assertFalse(d.server_down(without), "without the fallback nothing is skipped")

    def test_ipv6_zone_is_only_used_for_connecting(self):
        with tempfile.TemporaryDirectory() as directory:
            ca = make_ca(directory)
            if ca is None:
                self.skipTest("openssl is not installed")
            context = ssl.create_default_context(ssl.Purpose.CLIENT_AUTH)
            context.load_cert_chain(ca / "server.pem", ca / "server.key")
            server = FakeServer(context)
            self.addCleanup(server.close)
            original = socket.create_connection
            addresses = []

            def loopback(address, *args, **kwargs):
                addresses.append(address)
                return original(("127.0.0.1", server.port), *args, **kwargs)

            with mock.patch.object(socket, "create_connection", loopback):
                for target in (d.Target(server="[fe80::1%WiFi]:8031"),
                               d.Target(server="https://[fe80::1%WiFi]:8031/v1")):
                    self.assertEqual(self.recognize(target, ca_file=str(ca / "ca.pem")), ("text", "hello"))
                    self.assertTrue(target.selected_https)
                    self.assertEqual(server.requests[-1][1]["Host"], "[fe80::1]:8031")
                self.assertEqual(addresses, [("fe80::1%WiFi", 8031)] * 2)
                wrong = d.Target(server="https://[fe80::2%WiFi]:8031/v1")
                self.assertEqual(self.recognize(wrong, ca_file=str(ca / "ca.pem")), ("error", "unreachable"))
                self.assertEqual(len(server.requests), 2)

    def test_https_verifies_the_certificate_without_credentials(self):
        with tempfile.TemporaryDirectory() as directory:
            ca = make_ca(directory)
            if ca is None:
                self.skipTest("openssl is not installed")
            context = ssl.create_default_context(ssl.Purpose.CLIENT_AUTH)
            context.load_cert_chain(ca / "server.pem", ca / "server.key")
            server = FakeServer(context)
            self.addCleanup(server.close)
            for prefix in ("", "https://"):
                own = d.Target(server=f"{prefix}127.0.0.1:{server.port}/speech/v1")
                self.assertEqual(self.recognize(own, ca_file=str(ca / "ca.pem")),
                                 ("text", "hello"))
                self.assertIs(own.selected_https, True)
                path, headers, _ = server.requests[-1]
                self.assertEqual(path, "/speech/v1/audio/transcriptions")
                self.assertNotIn("Authorization", headers)
            # The system store does not trust the test CA, so nothing is sent.
            count = len(server.requests)
            explicit = d.Target(server=f"https://127.0.0.1:{server.port}/v1")
            self.assertEqual(self.recognize(explicit), ("error", "unreachable"))
            auto = d.Target(server=f"127.0.0.1:{server.port}")
            with mock.patch.object(d.http.client, "HTTPConnection", side_effect=AssertionError("downgrade")):
                self.assertEqual(self.recognize(auto), ("error", "unreachable"))
            self.assertEqual(len(server.requests), count)


class Downloads(unittest.TestCase):
    """Model downloads from a local HTTPS server with a test CA, redirecting
    once like Hugging Face's CDN."""

    def setUp(self):
        self.directory = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.directory, True)
        ca = make_ca(self.directory)
        if ca is None:
            self.skipTest("openssl is not installed")
        self.ca = str(ca / "ca.pem")
        self.content = os.urandom(3 << 20)
        self.served = {"ggml-small-q8_0.bin": self.content, "ggml-small.bin": self.content}
        self.nano = b"nano" * (1 << 19)
        self.served[d.NANO[0]] = self.nano
        self.addCleanup(setattr, d, "NANO", d.NANO)
        d.NANO = (d.NANO[0], len(self.nano), hashlib.sha256(self.nano).hexdigest())
        self.redirect = None
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                name = self.path.rsplit("/", 1)[-1]
                if "/resolve/" in self.path:
                    self.send_response(302)
                    self.send_header("Location", outer.redirect or f"https://127.0.0.1:{outer.port}/cdn/{name}")
                    self.end_headers()
                    return
                data = outer.served.get(name)
                if data is None:
                    self.send_response(404)
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                with contextlib.suppress(OSError):
                    self.wfile.write(data)

            def log_message(self, *args):
                pass

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        context = ssl.create_default_context(ssl.Purpose.CLIENT_AUTH)
        context.load_cert_chain(ca / "server.pem", ca / "server.key")
        server.socket = context.wrap_socket(server.socket, server_side=True)
        self.port = server.server_address[1]
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        digest = hashlib.sha256(self.content).hexdigest()
        self.addCleanup(setattr, d, "Q4_BYTES", d.Q4_BYTES)
        d.Q4_BYTES = len(self.content)
        self.models = dict(d.MODELS)
        d.MODELS["small-q8_0"] = ("ggml-small-q8_0.bin", len(self.content), digest)
        d.MODELS["small-q4_0"] = ("ggml-small.bin", len(self.content), digest)
        self.addCleanup(lambda: (d.MODELS.clear(), d.MODELS.update(self.models)))
        self.models_dir = self.directory / "models"

    def download(self, name, quantize=None, cancel=False):
        events = []
        job = d.Download(name, str(self.models_dir), quantize, self.ca,
                         lambda state, **values: events.append(dict(state=state, **values)),
                         origin=("127.0.0.1", self.port))
        if cancel:
            job.cancelled = True
        job.start()
        job.join(30)
        return events

    def test_one_download_verifies_both_models_with_one_progress_total(self):
        events = self.download("small-q8_0")
        self.assertEqual(events[-1], {"state": "ready"})
        progress = [e for e in events if e["state"] == "progress"]
        total = len(self.content) + len(self.nano)
        self.assertEqual({e["total"] for e in progress}, {total})
        self.assertEqual([e["done"] for e in progress], list(range(d.DOWNLOAD_CHUNK, total + 1, d.DOWNLOAD_CHUNK)))
        self.assertEqual([event["state"] for event in events].count("ready"), 1)
        self.assertEqual((self.models_dir / "ggml-small-q8_0.bin").read_bytes(), self.content)
        self.assertEqual(stat.S_IMODE(os.stat(self.models_dir).st_mode), 0o700)
        self.assertEqual((self.models_dir / d.NANO[0]).read_bytes(), self.nano)
        self.assertEqual({p.name for p in self.models_dir.iterdir()}, {"ggml-small-q8_0.bin", d.NANO[0]})
        self.assertEqual(self.download("small-q8_0"), [{"state": "ready"}])

    def test_repair_only_the_invalid_component(self):
        self.models_dir.mkdir()
        whisper = self.models_dir / d.model_file("small-q8_0")
        nano = self.models_dir / d.NANO[0]
        whisper.write_bytes(b"short")
        nano.touch()
        self.assertEqual(self.download("small-q8_0")[-1], {"state": "ready"})
        self.assertEqual(whisper.read_bytes(), self.content)
        self.assertEqual(nano.read_bytes(), self.nano)
        for path, data in [(whisper, self.content), (nano, self.nano)]:
            path.write_bytes(b"short")
            events = self.download("small-q8_0")
            self.assertEqual(events[-2]["total"], len(data))
            self.assertEqual(path.read_bytes(), data)

    def test_nano_failure_and_retry_reuse_whisper(self):
        self.served[d.NANO[0]] = self.nano[:-1] + b"x"
        self.assertEqual(self.download("small-q8_0")[-1], {"state": "failed", "reason": "checksum"})
        self.assertEqual([p.name for p in self.models_dir.iterdir()], ["ggml-small-q8_0.bin"])
        del self.served["ggml-small-q8_0.bin"]
        self.served[d.NANO[0]] = self.nano
        events = self.download("small-q8_0")
        self.assertEqual(events[-1], {"state": "ready"})
        self.assertEqual(events[-2]["total"], len(self.nano))
        self.assertEqual((self.models_dir / d.NANO[0]).read_bytes(), self.nano)

    def test_cancel_during_http_close(self):
        job = d.Download("small-q8_0", str(self.models_dir), None, self.ca, mock.Mock())
        sock = mock.Mock()
        sock.shutdown.side_effect = OSError("already closed")
        job.client = mock.Mock()
        type(job.client).sock = mock.PropertyMock(side_effect=[sock, None])
        job.cancel()
        sock.shutdown.assert_called_once_with(socket.SHUT_RDWR)
        self.assertTrue(job.cancelled)

    def test_cancelling_the_second_file_keeps_verified_whisper(self):
        events = []
        def report(state, **data):
            events.append((state, data))
            if state == "progress" and data["done"] > len(self.content):
                job.cancel()
        job = d.Download("small-q8_0", str(self.models_dir), None, self.ca, report,
                         origin=("127.0.0.1", self.port))
        job.start()
        job.join(10)
        self.assertFalse(job.is_alive())
        self.assertEqual(events[-1], ("failed", {"reason": "cancelled"}))
        self.assertEqual([p.name for p in self.models_dir.iterdir()], ["ggml-small-q8_0.bin"])

    def test_a_wrong_file_is_never_kept(self):
        # Replacing a random byte with a constant can leave it unchanged.
        self.served["ggml-small-q8_0.bin"] = self.content[:-1] + bytes([self.content[-1] ^ 1])
        self.assertEqual(self.download("small-q8_0")[-1], {"state": "failed", "reason": "checksum"})
        self.assertEqual(list(self.models_dir.iterdir()), [])

    def test_redirects_only_to_https_model_hosts(self):
        for location in (f"http://127.0.0.1:{self.port}/cdn/ggml-small-q8_0.bin",
                         "https://example.invalid/ggml-small-q8_0.bin"):
            self.redirect = location
            self.assertEqual(self.download("small-q8_0")[-1], {"state": "failed", "reason": "unreachable"})
        self.assertTrue(d.model_host("us.aws.cdn.hf.co") and d.model_host("cdn-lfs.huggingface.co"))
        self.assertFalse(d.model_host("huggingface.co.example.com") or d.model_host("evilhf.co"))

    def test_the_4_bit_model_is_made_from_the_f16_file(self):
        tool = self.directory / "whisper-quantize"
        tool.write_text(f"#!/bin/sh\n[ \"$3\" = q4_0 ] && cp \"$1\" \"$2\"\n")
        tool.chmod(0o755)
        events = self.download("small-q4_0", str(tool))
        self.assertEqual([e["state"] for e in events if e["state"] != "progress"], ["quantizing", "ready"])
        self.assertEqual({p.name for p in self.models_dir.iterdir()}, {"ggml-small-q4_0.bin", d.NANO[0]})
        tool.write_text("#!/bin/sh\nexit 1\n")
        (self.models_dir / "ggml-small-q4_0.bin").unlink()
        self.assertEqual(self.download("small-q4_0", str(tool))[-1], {"state": "failed", "reason": "quantize"})
        self.assertEqual(list(self.models_dir.iterdir()), [self.models_dir / d.NANO[0]])

    def test_a_failed_rename_still_ends_the_download(self):
        # Something in the model's place: the verified file cannot go there.
        (self.models_dir / "ggml-small-q8_0.bin").mkdir(parents=True)
        self.assertEqual(self.download("small-q8_0")[-1], {"state": "failed", "reason": "disk"})
        self.assertFalse((self.models_dir / "ggml-small-q8_0.bin.part").exists())

    def test_cancel_stops_the_4_bit_conversion(self):
        pid_file = self.directory / "quantizer.pid"
        tool = self.directory / "whisper-quantize"
        tool.write_text(f"#!/bin/sh\necho $$ > {pid_file}\nexec sleep 30\n")
        tool.chmod(0o755)
        events = []
        job = d.Download("small-q4_0", str(self.models_dir), str(tool), self.ca,
                         lambda state, **values: events.append(dict(state=state, **values)),
                         origin=("127.0.0.1", self.port))
        job.start()
        deadline = time.monotonic() + 20
        while not pid_file.exists() and time.monotonic() < deadline:
            time.sleep(0.02)
        pid = int(pid_file.read_text())
        job.cancel()
        job.join(5)
        self.assertFalse(job.is_alive())
        self.assertEqual(events[-1], {"state": "failed", "reason": "cancelled"})
        self.assertEqual(list(self.models_dir.iterdir()), [])
        with self.assertRaises(ProcessLookupError):
            os.kill(pid, 0)  # killed and reaped, not left running

    def test_cancel(self):
        self.assertEqual(self.download("small-q8_0", cancel=True)[-1], {"state": "failed", "reason": "cancelled"})
        self.assertFalse((self.models_dir / "ggml-small-q8_0.bin").exists())


RECORDER = r'''
import os, sys, time
path, mode = sys.argv[1], sys.argv[2]
with open(path, "rb") as f:
    data = f.read()
with open(os.environ["FK_RECORDER_PID"], "w") as f:
    f.write(str(os.getpid()))
try:
    if mode == "loop":  # someone who keeps talking, at twice real time
        while True:
            for offset in range(0, len(data), 3200):
                sys.stdout.buffer.write(data[offset:offset + 3200])
                sys.stdout.buffer.flush()
                time.sleep(0.05)
    sys.stdout.buffer.write(data)
    sys.stdout.buffer.flush()
    if mode == "exit":
        sys.exit(0)
    while True:  # an open microphone delivers gate zeros until stopped
        sys.stdout.buffer.write(b"\0" * 6400)
        sys.stdout.buffer.flush()
        time.sleep(0.05)
except BrokenPipeError:
    sys.exit(0)
'''


FAKE_ENGINE = r'''
import json, os, sys, time
# Stands in for framekeyboard-whisper: counts its starts, answers each request
# with how many samples it got.
args = dict(zip(sys.argv[1::2], sys.argv[2::2]))
with open(os.environ["FK_ENGINE_LOG"], "a") as log:
    log.write("start " + args["--model"] + "\n")
if not os.path.isfile(args["--model"]):
    print(json.dumps({"error": "model"}), flush=True)
    sys.exit(1)
startup = os.environ.get("FK_ENGINE_STARTUP")
if startup:
    with open(startup, "w") as marker:
        marker.write(str(os.getpid()))
    while os.path.exists(startup):
        time.sleep(0.01)
print(json.dumps({"ready": True}), flush=True)
while True:
    line = sys.stdin.buffer.readline()
    if not line:
        break
    header = json.loads(line)
    sys.stdin.buffer.read(header["samples"] * 2)
    if args["--model"].endswith(".gguf") and os.environ.get("FK_NANO_REPLY"):
        print(os.environ["FK_NANO_REPLY"], flush=True)
        continue
    with open(os.environ["FK_ENGINE_LOG"], "a") as log:
        log.write("prompt " + header["prompt"] + "\n")
    if os.environ.get("FK_ENGINE_BROKEN"):
        # A character cut in two, as Whisper's tokens can leave it.
        sys.stdout.buffer.write(b'{"text":" \xe6\x97\xa5\xe6\x9c"}\n')
        sys.stdout.flush()
        continue
    print(json.dumps({"text": " on device %d" % header["samples"]}), flush=True)
'''


def sparse_file(path, size):
    with open(path, "wb") as file:
        file.truncate(size)


def fake_engine(test):
    directory = Path(tempfile.mkdtemp())
    test.addCleanup(shutil.rmtree, directory, True)
    (directory / "engine.py").write_text(FAKE_ENGINE)
    wrapper = directory / "engine"
    wrapper.write_text(f"#!/bin/sh\nexec {sys.executable} -I {directory / 'engine.py'} \"$@\"\n")
    wrapper.chmod(0o755)
    model = directory / "ggml-small-q8_0.bin"
    sparse_file(model, d.MODELS["small-q8_0"][1])
    log = directory / "engine.log"
    os.environ["FK_ENGINE_LOG"] = str(log)
    return wrapper, model, log


class Device(unittest.TestCase):
    def test_missing_whisper_rejects_download_and_preserves_server(self):
        runner, model, _ = fake_engine(self)
        runner.chmod(0o600)
        for path in (None, str(runner)):
            helper = d.Helper.__new__(d.Helper)
            helper.engine = d.Engine(path)
            helper.target = None
            helper.send = mock.Mock()
            helper.start_download("small-q8_0", str(model.parent))
            helper.send.assert_called_once_with("download", state="failed", reason="device-failed")
            with self.assertRaisesRegex(d.Failure, "device-failed"):
                helper.configure({"device": str(model), "language": "en"})
            helper.configure({"server": "localhost", "device": str(model), "fallback": True})
            self.assertFalse(helper.target.fallback)
            self.assertTrue(helper.target.paths)

    def test_remote_session_does_not_extend_local_engine_lifetime(self):
        runner, model, _ = fake_engine(self)
        helper = d.Helper.__new__(d.Helper)
        helper.engine = d.Engine(str(runner))
        self.addCleanup(helper.engine.close)
        helper.jobs, helper.results = queue.Queue(), queue.Queue()
        helper.capturing = True
        helper.target = d.Target(server="remote")
        helper.engine.recognize(str(model), "ja", "", PCM, d.Connection())
        child = helper.engine.process
        with mock.patch.object(d, "DEVICE_IDLE", 0.2):
            worker = threading.Thread(target=helper.work, daemon=True)
            worker.start()
            try:
                child.wait(timeout=3)
                self.assertTrue(helper.capturing)
            finally:
                helper.jobs.put(None)
                worker.join(2)
        self.assertFalse(worker.is_alive())
        self.assertIsNone(helper.engine.process)

    def test_unavailable_nano_keeps_whisper_warm_until_retry(self):
        runner, model, log = fake_engine(self)
        engine = d.Engine(str(runner))
        self.addCleanup(engine.close)
        target = d.Target(device=str(model), language="ja", engine=engine)
        sparse_file(target.nano, d.NANO[1])
        def phrase():
            self.assertEqual(d.recognize_device(target, PCM, "", d.Connection())[0], "text")
            return engine.process
        self.assertIs(phrase(), phrase(), "no Nano runner")
        nano = Path(engine.nano_path)
        nano.write_text("#!/bin/sh\nexit 1\n")
        nano.chmod(0o755)
        self.assertIs(phrase(), phrase(), "failed launch uses a cooldown")
        self.assertEqual(log.read_text().count("start "), 2)
        nano.unlink()
        nano.symlink_to(runner)
        engine.nano_retry_at = time.monotonic() - 1
        phrase()
        self.assertEqual(engine.model, target.nano)

    def test_post_ready_failures_back_off_but_empty_clips_do_not(self):
        runner, model, log = fake_engine(self)
        engine = d.Engine(str(runner))
        self.addCleanup(engine.close)
        Path(engine.nano_path).symlink_to(runner)
        target = d.Target(device=str(model), language="ja", engine=engine)
        sparse_file(target.nano, d.NANO[1])

        def phrase(reply):
            with mock.patch.dict(os.environ, FK_NANO_REPLY=json.dumps(reply)):
                result = d.recognize_device(target, PCM, "", d.Connection())
            self.assertEqual(result[0], "text")
            return engine.process

        failure = {"error": "failed"}
        phrase(failure)
        phrase({"text": ""})
        phrase({"text": ""})
        phrase(failure)
        self.assertEqual(engine.nano_retry_at, 0)
        warm = phrase(failure)
        starts = log.read_text().count("start ")
        self.assertIs(phrase(failure), warm)
        self.assertIs(phrase(failure), warm)
        self.assertEqual(log.read_text().count("start "), starts)
        engine.nano_retry_at = time.monotonic() - 1
        phrase({"text": "recovered"})
        self.assertEqual(engine.model, target.nano)
        self.assertEqual(engine.nano_request_errors, 0)

    def test_bundled_profiles_route_by_spoken_language_and_output_script(self):
        supported = set("ar de el en es fr it ja ko nl pl pt vi".split())
        counts = collections.Counter()
        for file in (HELPER.parent.parent / "languages").glob("*.json"):
            profile = json.loads(file.read_text()).get("dictation")
            if not profile:
                continue
            language = profile["language"]
            target = d.Target(language=language, script=profile.get("script"), device="/models/whisper")
            expected = language in supported or file.stem == "zh-cn-pinyin"
            self.assertEqual(bool(target.nano), expected, file.name)
            counts[expected] += 1
        self.assertEqual(counts, {True: 31, False: 45})
        self.assertIsNone(d.Target(language="zh", device="/models/whisper").nano)

    def test_switching_engines_reaps_the_previous_process_and_keeps_script(self):
        runner, model, log = fake_engine(self)
        (runner.parent / "framekeyboard-cohere").symlink_to(runner)
        nano = model.parent / d.NANO[0]
        engine = d.Engine(str(runner))
        self.addCleanup(engine.close)
        def recognize(script, prompt):
            target = d.Target(language="zh", script=script, device=str(model), engine=engine,
                              device_prompt=prompt)
            result = d.recognize(target, PCM, prompt, d.Connection(), None)
            self.assertEqual(result[0], "text")
            return engine.process
        old = recognize("Hans", "simplified")
        self.assertEqual(engine.model, str(model))
        sparse_file(nano, d.NANO[1])
        first = recognize("Hans", "simplified")
        self.assertIsNotNone(old.poll())
        self.assertEqual(engine.model, str(nano))
        self.assertIs(first, recognize("Hans", "simplified"))
        # The first phrase used Whisper before Nano was installed.
        self.assertEqual(log.read_text().count("prompt simplified"), 1)
        self.assertEqual(log.read_text().count("prompt \n"), 2)
        second = recognize("Hant", "traditional")
        self.assertIsNotNone(first.poll())
        self.assertEqual(engine.model, str(model))
        self.assertIn("prompt traditional", log.read_text())
        recognize("Hans", "simplified")
        self.assertIsNotNone(second.poll())
        self.assertEqual(engine.model, str(nano))

    def test_nano_retry_only_for_recoverable_failure_or_empty_speech(self):
        with tempfile.TemporaryDirectory() as directory:
            engine = mock.Mock()
            target = d.Target(device=str(Path(directory) / "whisper"), language="ja", engine=engine)
            sparse_file(target.nano, d.NANO[1])
            for result in [("text", ""), ("error", "device-failed"), ("error", "model-missing")]:
                engine.reset_mock()
                engine.recognize.side_effect = [result, ("text", "recovered")]
                conn = d.Connection()
                self.assertEqual(d.recognize(target, PCM, "hint", conn, None), ("text", "recovered"))
                self.assertEqual(engine.recognize.call_args_list, [
                    mock.call(target.nano, "ja", "", PCM, conn),
                    mock.call(target.device, "ja", "hint", PCM, conn)])
            engine.reset_mock()
            self.assertEqual(d.recognize(target, zeros(1), "", d.Connection(), None),
                             ("dropped", "empty"))
            engine.recognize.assert_not_called()
            for result, pcm in [(("text", "valid"), PCM),
                                (("text", "[music]"), PCM), (("error", "timeout"), PCM),
                                (("error", "cancelled"), PCM)]:
                engine.reset_mock()
                engine.recognize.side_effect = [result]
                d.recognize(target, pcm, "hint", d.Connection(), None)
                engine.recognize.assert_called_once()

    def test_network_fallback_uses_the_same_local_router_only_for_final_phrases(self):
        with tempfile.TemporaryDirectory() as directory:
            engine = mock.Mock()
            engine.recognize.return_value = ("text", "local")
            target = d.Target(server="127.0.0.1", device=str(Path(directory) / "whisper"),
                              language="ja", engine=engine, fallback=True)
            sparse_file(target.nano, d.NANO[1])
            with mock.patch.object(d, "recognize_server", return_value=("error", "timeout")):
                d.recognize(target, PCM, "", d.Connection(), None, fallback=False)
                engine.recognize.assert_not_called()
                result = d.recognize(target, PCM, "", d.Connection(), None)
                self.assertEqual(result, ("device-text", "local"))
                self.assertEqual(engine.recognize.call_args.args[0], target.nano)

    def test_engine_loads_once_and_unloads_when_idle(self):
        engine, model, log = fake_engine(self)
        e = d.Engine(str(engine))
        self.addCleanup(e.close)
        self.assertEqual(e.recognize(str(model), "en", "Before.", PCM, d.Connection()), ("text", " on device %d" % (len(PCM) // 2)))
        self.assertEqual(e.recognize(str(model), "en", "", PCM, d.Connection())[0], "text")
        self.assertEqual(log.read_text().count("start"), 1)
        process = e.process
        e.unload_if_idle(time.monotonic())
        self.assertIs(e.process, process)
        e.unload_if_idle(time.monotonic() + d.DEVICE_IDLE + 1)
        self.assertIsNone(e.process)
        self.assertIsNotNone(process.poll())

    def test_missing_model_and_engine(self):
        engine, model, _ = fake_engine(self)
        self.assertEqual(d.Engine(str(engine)).recognize(str(model) + ".gone", "en", "", PCM, d.Connection()),
                         ("error", "model-missing"))
        self.assertEqual(d.Engine(None).recognize(str(model), "en", "", PCM, d.Connection()),
                         ("error", "device-failed"))

    def test_startup_eof_does_not_mask_the_next_child_timeout(self):
        runner, model, _ = fake_engine(self)
        engine = d.Engine(str(runner))
        self.addCleanup(engine.close)
        target = d.Target(device=str(model), language="ja", engine=engine)
        sparse_file(target.nano, d.NANO[1])
        nano = Path(engine.nano_path)
        nano.write_text("#!/bin/sh\nexit 1\n")
        nano.chmod(0o755)
        runner.write_text("#!/bin/sh\nexec sleep 10\n")
        with mock.patch.object(d, "DEVICE_START_TIMEOUT", 0.35):
            self.assertEqual(d.recognize_device(target, PCM, "", d.Connection()), ("error", "timeout"))
        self.assertIsNone(engine.process)

    def test_nano_startup_timeout_does_not_launch_whisper(self):
        runner, model, log = fake_engine(self)
        engine = d.Engine(str(runner))
        self.addCleanup(engine.close)
        target = d.Target(device=str(model), language="ja", engine=engine)
        sparse_file(target.nano, d.NANO[1])
        nano = Path(engine.nano_path)
        nano.write_text("#!/bin/sh\nexec sleep 10\n")
        nano.chmod(0o755)
        with mock.patch.object(d, "DEVICE_START_TIMEOUT", 0.2):
            self.assertEqual(d.recognize_device(target, PCM, "", d.Connection()), ("error", "timeout"))
        self.assertIsNone(engine.process)
        self.assertFalse(log.exists())

    def test_nano_and_whisper_share_one_deadline(self):
        with tempfile.TemporaryDirectory() as directory:
            target = d.Target(device=directory + "/model", language="en", engine=mock.Mock())
            sparse_file(target.nano, d.NANO[1])
            target.engine.recognize.return_value = ("text", "")
            with mock.patch.object(d.time, "monotonic", side_effect=[0, d.DEVICE_TIMEOUT + 1]):
                self.assertEqual(d.recognize_device(target, PCM, "", d.Connection()), ("error", "timeout"))
            target.engine.recognize.assert_called_once()

    def test_a_slow_engine_times_out_and_a_dead_one_failed(self):
        engine, model, _ = fake_engine(self)
        slow = engine.parent / "slow"
        slow.write_text("#!/bin/sh\necho '{\"ready\":true}'\nexec sleep 3\n")
        slow.chmod(0o755)
        dead = engine.parent / "dead"
        dead.write_text("#!/bin/sh\necho '{\"ready\":true}'\nread line\nexit 1\n")
        dead.chmod(0o755)
        limit = d.DEVICE_TIMEOUT
        d.DEVICE_TIMEOUT = 0.5
        self.addCleanup(setattr, d, "DEVICE_TIMEOUT", limit)
        for path, reason in ((slow, "timeout"), (dead, "device-failed")):
            e = d.Engine(str(path))
            self.addCleanup(e.close)
            # Exceed even a 64 KiB pipe. A blocking write would wait for
            # the slow child's exit and misclassify it as a dead engine.
            self.assertEqual(e.recognize(str(model), "en", "", PCM * 8, d.Connection()), ("error", reason))
            self.assertIsNone(e.process)

    def test_partial_audio_writes_reach_the_engine(self):
        runner, model, _ = fake_engine(self)
        engine = d.Engine(str(runner))
        self.addCleanup(engine.close)
        write = os.write
        with mock.patch.object(d.os, "write", side_effect=lambda fd, data: write(fd, data[:1024])):
            self.assertEqual(engine.recognize(str(model), "en", "", PCM, d.Connection())[0], "text")

    def test_cancel_kills_the_engine(self):
        engine, model, _ = fake_engine(self)
        e = d.Engine(str(engine))
        self.addCleanup(e.close)
        e.recognize(str(model), "en", "", PCM, d.Connection())
        connection = d.Connection()
        connection.abort()
        self.assertEqual(e.recognize(str(model), "en", "", PCM, connection), ("error", "cancelled"))

    def test_an_aborted_cold_request_never_starts_the_engine(self):
        engine, model, log = fake_engine(self)
        e = d.Engine(str(engine))
        self.addCleanup(e.close)
        connection = d.Connection()
        connection.abort()
        self.assertEqual(e.recognize(str(model), "en", "", PCM, connection), ("error", "cancelled"))
        self.assertIsNone(e.process)
        self.assertFalse(log.exists(), "a cancelled request must not load a model")

    def test_cancel_during_cold_start_reaps_the_engine_and_allows_a_fresh_request(self):
        engine, model, _ = fake_engine(self)
        e = d.Engine(str(engine))
        self.addCleanup(e.close)
        connection = d.Connection()
        startup = engine.parent / "starting"
        results = []
        worker = threading.Thread(target=lambda: results.append(
            e.recognize(str(model), "en", "", PCM, connection)))
        with mock.patch.dict(os.environ, {"FK_ENGINE_STARTUP": str(startup)}):
            worker.start()
            try:
                deadline = time.monotonic() + 3
                while not startup.exists() and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertTrue(startup.exists(), "the fake engine reached model startup")
                process = e.process
                self.assertIsNotNone(process)
                connection.abort()
                worker.join(1)
                self.assertFalse(worker.is_alive(), "Cancel interrupts the model readiness wait")
                self.assertEqual(results, [("error", "cancelled")])
                self.assertIsNotNone(process.poll(), "the cancelled engine was reaped")
                self.assertIsNone(e.process)
            finally:
                # A failing regression must not leave its worker or child behind.
                startup.unlink(missing_ok=True)
                if worker.is_alive() and e.process:
                    e.process.kill()
                worker.join(5)
        self.assertFalse(worker.is_alive())
        self.assertEqual(e.recognize(str(model), "en", "", PCM, d.Connection())[0], "text")

    def test_cancel_between_spawn_and_attachment_does_not_leave_a_child(self):
        class CancelAtAttach(d.Connection):
            def attach_process(self, process):
                self.spawned = process
                self.abort()
                super().attach_process(process)

        engine, model, _ = fake_engine(self)
        e = d.Engine(str(engine))
        self.addCleanup(e.close)
        connection = CancelAtAttach()
        self.assertEqual(e.recognize(str(model), "en", "", PCM, connection), ("error", "cancelled"))
        self.assertIsNotNone(connection.spawned.poll(), "the spawn/attach race reaps its child")
        self.assertIsNone(e.process)


class Process:
    """The real helper on a private socket, with a fake recorder streaming `audio`."""

    def __init__(self, test, audio, mode="stay", ca=None, engine=None, pipewire=None, game_check=None):
        self.directory = Path(tempfile.mkdtemp())
        test.addCleanup(shutil.rmtree, self.directory, True)
        (self.directory / "audio.raw").write_bytes(audio)
        script = self.directory / "recorder.py"
        script.write_text(RECORDER)
        wrapper = self.directory / "recorder"
        wrapper.write_text(f"#!/bin/sh\nexec {sys.executable} -I {script} {self.directory / 'audio.raw'} {mode}\n")
        wrapper.chmod(0o755)
        self.pid_file = self.directory / "recorder.pid"
        self.sock, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        args = [sys.executable, "-I", str(HELPER), "--fd", str(child.fileno())] + \
               ([] if pipewire else ["--recorder", str(wrapper)]) + (["--ca-file", ca] if ca else []) + \
               (["--engine", str(engine)] if engine else []) + \
               (["--game-check", str(game_check)] if game_check is not None else [])
        env = dict(os.environ, FK_RECORDER_PID=str(self.pid_file))
        if pipewire:
            env.update(self.fake_pipewire(pipewire, script, mode))
        self.process = subprocess.Popen(args, pass_fds=(child.fileno(),), stdin=subprocess.DEVNULL,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        child.close()
        self.sock.settimeout(10)
        test.addCleanup(self.close)

    def fake_pipewire(self, pipewire, script, mode):
        """pw-dump, pw-link and pw-record on a private PATH, and a manager
        socket stand-in. `pipewire`: the listing, whether pw-link succeeds,
        and whether a linked recorder delivers audio."""
        tools = self.directory / "bin"
        tools.mkdir()
        runtime = self.directory / "run"
        runtime.mkdir()
        (runtime / "pipewire-0-manager").touch()
        (self.directory / "dump.json").write_text(json.dumps(pipewire["dump"]))
        self.tool_log = self.directory / "tools.log"
        log = f'printf "%s\\n" "$0 $*" >> {self.tool_log}\n'
        scripts = {
            "pw-dump": f"cat {self.directory / 'dump.json'}",
            "pw-link": f"exit {0 if pipewire.get('link', True) else 1}",
            # A linked recorder that delivers nothing stands for a lost link.
            "pw-record": (f'case "$*" in *autoconnect*) [ {int(pipewire.get("audio", True))} = 1 ] || '
                          f'exec sleep 30;; esac\n'
                          f"exec {sys.executable} -I {script} {self.directory / 'audio.raw'} {mode}"),
        }
        for name, body in scripts.items():
            (tools / name).write_text(f"#!/bin/sh\n{log}{body}\n")
            (tools / name).chmod(0o755)
        return {"PATH": f"{tools}:{os.environ['PATH']}", "XDG_RUNTIME_DIR": str(runtime)}

    def tools(self):
        return self.tool_log.read_text().splitlines() if self.tool_log.exists() else []

    def send(self, **message):
        self.sock.send(json.dumps(message).encode())

    def receive(self, op, timeout=10, keep_alive=True):
        """The next packet with this op, skipping levels; keeps the helper alive meanwhile."""
        skipped = ("level",) if op == "phrase" else ("level", "phrase")
        deadline = time.monotonic() + timeout
        alive = time.monotonic()
        while time.monotonic() < deadline:
            # As the keyboard does, even while packets keep coming.
            if keep_alive and time.monotonic() - alive > 0.5:
                self.send(op="alive")
                alive = time.monotonic()
            self.sock.settimeout(0.3)
            try:
                data = self.sock.recv(65536)
            except socket.timeout:
                continue
            if not data:
                raise EOFError
            message = json.loads(data)
            if message["op"] == op:
                return message
            if message["op"] not in skipped:
                self.seen.append(message)
        raise TimeoutError(op)

    seen = []

    def recorder_alive(self):
        if not self.pid_file.exists():
            return False
        pid = int(self.pid_file.read_text())
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        # A zombie child of the helper has exited too.
        with contextlib.suppress(OSError):
            if Path(f"/proc/{pid}/stat").read_text().split(") ")[1].startswith("Z"):
                return False
        return True

    def close(self):
        with contextlib.suppress(OSError):
            self.sock.close()
        try:
            self.output = self.process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.output = self.process.communicate()


TWO_PHRASES = zeros(0.5) + speech(1.0) + zeros(1.0) + speech(1.0, seed=3) + zeros(1.0)


def pipewire_dump(filtered=True, targets=1, running=True):
    """A pw-dump listing shaped like the Frame's: the microphone, SteamOS's
    noise-suppression filter aimed at it, the default loopback, and a speaker
    filter that must not count."""
    def node(ident, **props):
        return {"id": ident, "type": "PipeWire:Interface:Node", "info": {"props": props}}

    def port(ident, node_id, name, direction="out", **props):
        return {"id": ident, "type": "PipeWire:Interface:Port",
                "info": {"props": {"node.id": node_id, "port.name": name, "port.direction": direction, **props}}}
    rule = '{ media.class = Audio/Source, alsa.card_name = "SM8250 LPASS", device.profile.description = "Mic" }'
    dump = [
        node(73, **{"node.name": "alsa_input.mic", "media.class": "Audio/Source",
                    "alsa.card_name": "SM8250 LPASS", "device.profile.description": "Mic"}),
        port(200, 73, "capture_FR"), port(201, 73, "capture_FL"), port(202, 73, "monitor_FL", **{"port.monitor": True}),
        node(65, **{"node.name": "ns_capture", "node.link-group": "ns", "node.passive": True}),
        node(66, **{"node.name": "ns_source", "node.link-group": "ns", "media.class": "Audio/Source",
                    "filter.smart": True, "filter.smart.disabled": not filtered, "filter.smart.target": rule}),
        node(70, **{"node.name": "alsa_loopback_device.mic", "node.link-group": "loopback",
                    "media.class": "Audio/Source"}),
        node(63, **{"node.name": "echo_cancel_sink", "node.link-group": "ec", "media.class": "Audio/Sink",
                    "filter.smart": True, "filter.smart.target": "{ media.class = Audio/Sink }"}),
        {"id": 300, "type": "PipeWire:Interface:Link",
         "info": {"output-node-id": 73, "input-node-id": 65 if filtered else 70}},
    ]
    if running:
        next(o for o in dump if o["id"] == 66)["info"]["state"] = "running"
    if targets == 2:
        dump.append(node(74, **{"node.name": "alsa_input.mic2", "media.class": "Audio/Source",
                                "alsa.card_name": "SM8250 LPASS", "device.profile.description": "Mic"}))
    return dump


class Microphone(unittest.TestCase):
    def test_filter_targets_are_parsed(self):
        self.assertEqual(d.spa_rules('{ media.class = Audio/Source, alsa.card_name = "SM8250 LPASS" }'),
                         {"media.class": "Audio/Source", "alsa.card_name": "SM8250 LPASS"})
        for text in (None, "", "{ }", "media.class = Audio/Source", 7):
            self.assertIsNone(d.spa_rules(text))

    def test_the_microphone_behind_the_filters_is_found(self):
        self.assertEqual(d.filtered_microphone(pipewire_dump()),
                         ("alsa_input.mic", ["capture_FL", "capture_FR"], True))
        self.assertEqual(d.filtered_microphone(pipewire_dump(filtered=False))[2], False)
        self.assertEqual(d.filtered_microphone(pipewire_dump(running=False))[2], False,
                         "filters linked with nothing recording through them are not on")

    def test_nothing_is_bypassed_without_one_clear_target(self):
        self.assertIsNone(d.filtered_microphone(pipewire_dump(targets=2)))
        self.assertIsNone(d.filtered_microphone([o for o in pipewire_dump() if o["id"] != 66]))
        self.assertIsNone(d.filtered_microphone([o for o in pipewire_dump() if o["id"] not in (200, 201)]))
        for listing in ([], {}, None, [1, "x", {"type": "PipeWire:Interface:Node"}]):
            self.assertIsNone(d.filtered_microphone(listing))


class Helper(unittest.TestCase):
    def setUp(self):
        self.server = FakeServer()
        self.addCleanup(self.server.close)
        Process.seen = []

    def start(self, audio=TWO_PHRASES, **kwargs):
        helper = Process(self, audio, **kwargs)
        helper.send(op="configure", server=f"127.0.0.1:{self.server.port}", language="en")
        return helper

    def test_phrases_are_recognized_one_at_a_time_with_the_keyboards_context(self):
        replies = iter(["first", "second"])
        self.server.reply = lambda path, f: (200, json.dumps({"text": next(replies)}).encode())
        self.server.delay = 0.3
        helper = self.start()
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("ready")["id"], 1)
        helper.send(op="prompt", id=1, text="Before.")
        self.assertEqual(helper.receive("text"), {"op": "text", "id": 1, "text": "first"})
        # The second phrase ended long ago, but waits for the first text.
        self.assertEqual(helper.receive("ready")["id"], 2)
        helper.send(op="prompt", id=2, text="Before. first")
        self.assertEqual(helper.receive("text")["text"], "second")
        self.assertEqual([r[2]["prompt"] for r in self.server.requests], [b"Before.", b"Before. first"])

    def test_pause_recognizes_the_phrase_being_spoken_and_releases_the_microphone(self):
        helper = self.start(speech(1.0), mode="loop")
        helper.send(op="capture", on=True)
        helper.receive("phrase")
        time.sleep(0.3)
        self.assertTrue(helper.recorder_alive())
        helper.send(op="capture", on=False)
        ready = helper.receive("ready")
        self.assertFalse(helper.recorder_alive())
        helper.send(op="prompt", id=ready["id"], text="")
        self.assertEqual(helper.receive("text")["text"], "hello")

    def test_capture_links_to_the_microphone_in_front_of_the_filters(self):
        helper = self.start(pipewire={"dump": pipewire_dump()})
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("microphone"), {"op": "microphone", "unfiltered": True})
        ready = helper.receive("ready")
        helper.send(op="prompt", id=ready["id"], text="")
        self.assertEqual(helper.receive("text")["text"], "hello")
        record = [line for line in helper.tools() if line.split()[0].endswith("pw-record")]
        links = [line.split()[1:] for line in helper.tools() if line.split()[0].endswith("pw-link")]
        self.assertEqual(len(record), 1)
        self.assertIn("node.autoconnect = false", record[0])
        self.assertNotIn("--media-role", record[0])
        node = f"framekeyboard-dictation-{helper.process.pid}:input_MONO"
        self.assertEqual(links, [["alsa_input.mic:capture_FL", node], ["alsa_input.mic:capture_FR", node]])

    def test_without_a_game_there_is_no_notice(self):
        helper = self.start(pipewire={"dump": pipewire_dump(filtered=False)})
        helper.send(op="capture", on=True)
        helper.receive("ready")
        self.assertNotIn("microphone", [m["op"] for m in Process.seen])
        self.assertIn("node.autoconnect = false", " ".join(helper.tools()))

    def test_a_game_started_during_capture_is_noticed_at_the_next_phrase(self):
        helper = self.start(pipewire={"dump": pipewire_dump(filtered=False)}, mode="loop", game_check=0.5)
        helper.send(op="capture", on=True)
        helper.receive("phrase")
        (helper.directory / "dump.json").write_text(json.dumps(pipewire_dump()))
        self.assertEqual(helper.receive("microphone"), {"op": "microphone", "unfiltered": True})
        helper.send(op="capture", on=False)
        helper.receive("paused")
        self.assertEqual([m["op"] for m in Process.seen].count("microphone"), 0)

    def test_a_session_ending_during_capture_is_noticed_at_the_next_phrase(self):
        helper = self.start(pipewire={"dump": pipewire_dump()}, mode="loop", game_check=0.5)
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("microphone"), {"op": "microphone", "unfiltered": True})
        helper.receive("phrase")
        (helper.directory / "dump.json").write_text(json.dumps(pipewire_dump(filtered=False)))
        self.assertEqual(helper.receive("microphone"), {"op": "microphone", "unfiltered": False})

    def test_a_failed_look_leaves_the_message_alone(self):
        helper = self.start(pipewire={"dump": pipewire_dump()}, mode="loop", game_check=0.5)
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("microphone"), {"op": "microphone", "unfiltered": True})
        (helper.directory / "dump.json").write_text("not a listing")
        for _ in range(3):
            helper.receive("phrase")
        helper.send(op="capture", on=False)
        helper.receive("paused")
        self.assertEqual([m["op"] for m in Process.seen].count("microphone"), 0)

    def test_without_a_game_the_graph_is_not_read_for_every_phrase(self):
        helper = self.start(pipewire={"dump": pipewire_dump(filtered=False)}, mode="loop")
        helper.send(op="capture", on=True)
        for _ in range(4):
            helper.receive("phrase")
        dumps = [line for line in helper.tools() if line.split()[0].endswith("pw-dump")]
        self.assertEqual(len(dumps), 1, "only capture start looks, then once every 20 s")

    def test_a_refused_link_records_the_default_source(self):
        helper = self.start(pipewire={"dump": pipewire_dump(), "link": False})
        helper.send(op="capture", on=True)
        ready = helper.receive("ready")
        helper.send(op="prompt", id=ready["id"], text="")
        self.assertEqual(helper.receive("text")["text"], "hello")
        record = [line for line in helper.tools() if line.split()[0].endswith("pw-record")]
        self.assertEqual(len(record), 2)
        self.assertIn("--media-role Communication", record[1])
        self.assertNotIn("microphone", [m["op"] for m in Process.seen])

    def test_a_silent_link_is_replaced_by_the_default_source(self):
        helper = self.start(pipewire={"dump": pipewire_dump(), "audio": False})
        helper.send(op="capture", on=True)
        helper.receive("microphone")
        ready = helper.receive("ready")
        helper.send(op="prompt", id=ready["id"], text="")
        self.assertEqual(helper.receive("text")["text"], "hello")
        record = [line for line in helper.tools() if line.split()[0].endswith("pw-record")]
        self.assertEqual(len(record), 2)
        self.assertIn("--media-role Communication", record[1])

    def test_live_words_recognize_the_phrase_as_it_grows(self):
        helper = Process(self, speech(1.0), mode="loop")
        helper.send(op="configure", server=f"127.0.0.1:{self.server.port}", language="en", live=True)
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("phrase")["id"], 1)
        # The prompt is asked for once, while the phrase is still being spoken.
        self.assertEqual(helper.receive("ready")["id"], 1)
        self.assertTrue(helper.recorder_alive())
        helper.send(op="prompt", id=1, text="Before.")
        self.assertEqual(helper.receive("partial"), {"op": "partial", "id": 1, "text": "hello"})
        helper.receive("partial")
        helper.send(op="capture", on=False)
        self.assertEqual(helper.receive("text"), {"op": "text", "id": 1, "text": "hello"})
        self.assertNotIn("ready", [m["op"] for m in helper.seen])
        # Every request, partial or final, carries the same prompt; each
        # partial uploads the phrase so far, so later ones are longer.
        prompts = [r[2]["prompt"] for r in self.server.requests]
        sizes = [len(r[2]["file"]) for r in self.server.requests]
        self.assertGreaterEqual(len(prompts), 3)
        self.assertEqual(set(prompts), {b"Before."})
        self.assertEqual(sizes, sorted(sizes))
        self.assertGreater(sizes[1], sizes[0])

    def test_without_live_words_nothing_is_recognized_early(self):
        helper = self.start(speech(1.0), mode="loop")
        helper.send(op="capture", on=True)
        helper.receive("phrase")
        # Keep the full observation window without racing the real 2 s
        # stalled-keyboard watchdog. The app sends heartbeats while recording.
        for _ in range(4):
            time.sleep(0.5)
            helper.send(op="alive")
        self.assertEqual(self.server.requests, [])
        helper.send(op="capture", on=False)
        helper.receive("paused")
        self.assertNotIn("ready", [m["op"] for m in helper.seen])
        ready = helper.receive("ready")
        helper.send(op="prompt", id=ready["id"], text="")
        helper.receive("text")
        self.assertEqual(len(self.server.requests), 1)
        self.assertNotIn("partial", [m["op"] for m in helper.seen])

    def test_on_device_phrases_use_the_engine_with_the_keyboards_prompt(self):
        engine, model, log = fake_engine(self)
        helper = Process(self, TWO_PHRASES, engine=engine)
        helper.send(op="configure", device=str(model), language="en")
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("ready")["id"], 1)
        helper.send(op="prompt", id=1, text="Before.")
        first = helper.receive("text")
        self.assertTrue(first["text"].startswith("on device") and "device" not in first)
        ready = helper.receive("ready")
        helper.send(op="prompt", id=ready["id"], text="Before. first")
        helper.receive("text")
        self.assertEqual(self.server.requests, [])
        self.assertEqual(log.read_text().count("start"), 1)
        self.assertIn("prompt Before.\n", log.read_text())

    def test_delayed_prompt_uses_the_original_target(self):
        helper = object.__new__(d.Helper)
        helper.send = mock.Mock()
        helper.inflight = None
        target = d.Target(server="old", language="zh", script="Hant",
                          device_prompt="original", withhold_context=True)
        helper.queue = [d.Phrase(7, PCM, target)]
        helper.target = d.Target(server="new", language="en")
        helper.pump()
        helper.send.assert_called_once_with("ready", id=7, hint="original", restricted=True,
                                            unspaced=True, turkic=False)

    def test_chinese_script_reaches_the_offline_worker(self):
        engine, model, log = fake_engine(self)
        sparse_file(model.parent / d.NANO[0], d.NANO[1])
        (engine.parent / "framekeyboard-cohere").symlink_to(engine)
        for script, expected in [("Hans", d.NANO[0]), ("Hant", model.name)]:
            helper = Process(self, TWO_PHRASES, engine=engine)
            helper.send(op="configure", device=str(model), language="zh", script=script)
            helper.send(op="capture", on=True)
            helper.send(op="prompt", id=helper.receive("ready")["id"], text="")
            self.assertEqual(helper.receive("text")["id"], 1)
            self.assertIn("start " + str(model.parent / expected), log.read_text())
            helper.send(op="cancel")
            helper.receive("cancelled")
        self.assertEqual(self.server.requests, [])

    def test_a_character_the_engine_cut_in_two_is_dropped(self):
        engine, model, log = fake_engine(self)
        os.environ["FK_ENGINE_BROKEN"] = "1"
        self.addCleanup(os.environ.pop, "FK_ENGINE_BROKEN", None)
        helper = Process(self, TWO_PHRASES, engine=engine)
        helper.send(op="configure", device=str(model), language="ja")
        helper.send(op="capture", on=True)
        helper.receive("ready")
        helper.send(op="prompt", id=1, text="")
        self.assertEqual(helper.receive("text")["text"], "日")

    def test_fallback_recognizes_on_device_when_the_server_cannot(self):
        engine, model, _ = fake_engine(self)
        helper = Process(self, speech(1.0) + zeros(1.0), engine=engine)
        with socket.socket() as closed:
            closed.bind(("127.0.0.1", 0))
            port = closed.getsockname()[1]
        helper.send(op="configure", server=f"127.0.0.1:{port}", language="en", device=str(model),
                    fallback=True, route_id=12)
        self.assertEqual(helper.receive("route"), {"op": "route", "id": 12, "until": 0.0})
        helper.send(op="capture", on=True)
        helper.send(op="prompt", id=helper.receive("ready")["id"], text="")
        route = helper.receive("route")
        self.assertEqual(route["id"], 12)
        self.assertGreater(route["until"], time.monotonic())
        text = helper.receive("text")
        self.assertTrue(text["text"].startswith("on device") and text["device"] is True)
        helper.send(op="capture", on=False)
        helper.receive("paused")
        helper.send(op="configure", server=f"127.0.0.1:{port}", language="ja", device=str(model),
                    fallback=True, route_id=13)
        self.assertEqual(helper.receive("route"), {"op": "route", "id": 13, "until": route["until"]})
        helper.send(op="configure", server=f"127.0.0.1:{self.server.port}", language="en",
                    device=str(model), fallback=True, route_id=14)
        self.assertEqual(helper.receive("route"), {"op": "route", "id": 14, "until": 0.0})

    def test_without_fallback_an_unreachable_server_is_an_error(self):
        engine, model, log = fake_engine(self)
        helper = Process(self, speech(1.0) + zeros(1.0), engine=engine)
        with socket.socket() as closed:
            closed.bind(("127.0.0.1", 0))
            port = closed.getsockname()[1]
        helper.send(op="configure", server=f"127.0.0.1:{port}", language="en", device=str(model))
        helper.send(op="capture", on=True)
        helper.send(op="prompt", id=helper.receive("ready")["id"], text="")
        self.assertEqual(helper.receive("error")["reason"], "unreachable")
        self.assertFalse(log.exists())

    def test_every_pause_is_confirmed(self):
        helper = self.start(speech(1.0), mode="loop")
        helper.send(op="capture", on=False)
        helper.receive("paused")  # even when nothing was listening
        helper.send(op="capture", on=True)
        phrase = helper.receive("phrase")
        time.sleep(0.3)
        helper.send(op="capture", on=False)
        helper.receive("paused")  # after the phrase it ends was announced
        self.assertEqual(helper.receive("ready")["id"], phrase["id"])

    def test_cancel_drops_pending_phrases(self):
        self.server.delay = 2
        helper = self.start()
        helper.send(op="capture", on=True)
        helper.send(op="prompt", id=helper.receive("ready")["id"], text="")
        time.sleep(0.3)
        helper.send(op="cancel")
        helper.receive("cancelled")  # ends everything that belongs to the canceled phrases
        with self.assertRaises(TimeoutError):
            helper.receive("text", timeout=3)
        self.assertFalse(helper.recorder_alive())

    def test_cancel_capture_preserves_a_pending_server_test(self):
        started, release = threading.Event(), threading.Event()

        def wait_for_cancel(path, fields):
            started.set()
            release.wait(5)
            return 200, b'{"text":""}'

        self.server.reply = wait_for_cancel
        helper = self.start(zeros(2), mode="loop")
        helper.send(op="test")
        try:
            self.assertTrue(started.wait(3))
            helper.send(op="capture", on=True)
            helper.send(op="cancel")
            helper.receive("cancelled")
            self.assertFalse(helper.recorder_alive())
        finally:
            release.set()
        self.assertTrue(helper.receive("test", timeout=3)["ok"])
        helper.send(op="test")
        self.assertTrue(helper.receive("test", timeout=3)["ok"])
        self.assertEqual(len(self.server.requests), 2)
        self.assertFalse(any(m["op"] in ("test", "text", "partial") for m in helper.seen))

    def test_recorder_end_is_reported(self):
        helper = self.start(zeros(0.2), mode="exit")
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("error")["reason"], "capture-stopped")

    def test_capture_needs_configuration(self):
        helper = Process(self, zeros(1))
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("error")["reason"], "not-configured")
        helper.send(op="test")
        self.assertEqual(helper.receive("test"), {"op": "test", "ok": False, "reason": "not-configured"})

    def test_invalid_or_retired_target_cannot_reuse_a_previous_server(self):
        helper = self.start(zeros(2), mode="loop")
        address = f"http://127.0.0.1:{self.server.port}/v1"
        for target in (dict(server="https://desk:80310/v1"), dict(server="https://[::1/v1"),
                       dict(url=address), dict(server=address, url=address)):
            with self.subTest(target=target):
                helper.send(op="configure", server=address)
                helper.send(op="test", **target)
                self.assertEqual(helper.receive("test"), {"op": "test", "ok": False, "reason": "not-configured"})
                helper.send(op="configure", **target)
                helper.send(op="capture", on=True)
                self.assertEqual(helper.receive("error")["reason"], "not-configured")
                self.assertEqual(helper.receive("error")["reason"], "not-configured")
                self.assertFalse(helper.pid_file.exists())
                helper.send(op="test")
                self.assertEqual(helper.receive("test")["reason"], "not-configured")
        self.assertEqual(len(self.server.requests), 0)
        helper.send(op="configure", server=address)
        helper.send(op="test")
        self.assertTrue(helper.receive("test")["ok"])
        self.assertEqual(len(self.server.requests), 1)

    def test_server_test_requires_a_decodable_transcription(self):
        helper = self.start()
        for data in (gzip.compress(b"<html></html>"), b"RIFF\xff\xfe\x80\x00WAVE",
                     b'{"text":"\xff"}', b'{"text":"\\ud800"}', b'{"text":null}'):
            with self.subTest(size=len(data)):
                self.server.reply = lambda path, fields: (200, data)
                helper.send(op="test")
                self.assertEqual(helper.receive("test"), {"op": "test", "ok": False, "reason": "bad-reply"})
        self.server.reply = lambda path, fields: (200, b'{"text":""}')
        helper.send(op="test")
        self.assertEqual(helper.receive("test"), {"op": "test", "ok": True})

    def test_test_sends_half_a_second_of_silence(self):
        self.server.reply = lambda path, f: (200, b'{"text":" you"}')
        helper = self.start()
        helper.send(op="test")
        self.assertEqual(helper.receive("test"), {"op": "test", "ok": True})
        with wave.open(io.BytesIO(self.server.requests[0][2]["file"])) as wav:
            self.assertEqual(wav.getnframes(), 8000)

    def test_an_unapplied_address_is_tested_without_moving_waiting_phrases(self):
        other = FakeServer()
        self.addCleanup(other.close)
        self.server.delay = 0.5  # the first phrase is still being recognized
        helper = self.start()
        helper.send(op="capture", on=True)
        first = helper.receive("ready")
        helper.send(op="prompt", id=first["id"], text="")
        helper.send(op="capture", on=False)
        second = helper.receive("ready", timeout=10)
        helper.send(op="test", server=f"127.0.0.1:{other.port}", language="en")
        self.assertEqual(helper.receive("test"), {"op": "test", "ok": True})
        helper.send(op="prompt", id=second["id"], text="")
        helper.receive("text")
        self.assertEqual(len(other.requests), 1, "only the test went to the tested address")
        self.assertEqual(len(self.server.requests), 2, "both phrases went to the configured server")

    def test_a_prompt_answered_during_a_test_still_recognizes_its_phrase(self):
        # The keyboard's Test pauses capture and tests at once: the phrase it
        # ends asks for its prompt while the test is already in flight.
        other = FakeServer()
        self.addCleanup(other.close)
        other.delay = 0.5
        helper = self.start(speech(1.0), mode="loop")
        helper.send(op="capture", on=True)
        helper.receive("phrase")
        time.sleep(0.3)
        helper.send(op="capture", on=False)
        helper.send(op="test", server=f"127.0.0.1:{other.port}", language="en")
        ready = helper.receive("ready")
        helper.send(op="prompt", id=ready["id"], text="")
        self.assertEqual(helper.receive("test"), {"op": "test", "ok": True})
        self.assertEqual(helper.receive("text")["text"], "hello",
                         "the phrase's prompt is kept and it is recognized after the test")
        self.assertEqual(len(other.requests), 1, "only the test went to the tested address")
        self.assertEqual(len(self.server.requests), 1, "the phrase went to the configured server")

    def test_server_failure_stops_capture(self):
        self.server.reply = lambda path, f: (429, b"")
        helper = self.start()
        helper.send(op="capture", on=True)
        helper.send(op="prompt", id=helper.receive("ready")["id"], text="")
        self.assertEqual(helper.receive("error")["reason"], "rate-limited")
        self.assertFalse(helper.recorder_alive())

    def test_backlog_is_bounded(self):
        self.server.delay = 5
        bursts = zeros(0.5) + b"".join(speech(0.5, seed=i) + zeros(0.8) for i in range(10))
        helper = self.start(bursts)
        helper.send(op="capture", on=True)
        helper.send(op="prompt", id=helper.receive("ready")["id"], text="")
        self.assertEqual(helper.receive("error")["reason"], "backlog-full")

    def test_an_idle_helper_sleeps_and_needs_no_keep_alive(self):
        helper = self.start()
        time.sleep(0.5)

        def switches():
            total = 0
            for task in Path(f"/proc/{helper.process.pid}/task").iterdir():
                for line in (task / "status").read_text().splitlines():
                    if line.startswith(("voluntary_ctxt_switches", "nonvoluntary_ctxt_switches")):
                        total += int(line.split()[1])
            return total
        before = switches()
        time.sleep(3)  # no keep-alive meanwhile
        self.assertLess(switches() - before, 4, "idle, the helper does not wake")
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("ready")["id"], 1)

    def test_levels_are_dropped_while_the_keyboard_is_not_reading(self):
        helper = self.start(speech(1.0), mode="loop")
        helper.send(op="capture", on=True)
        helper.receive("phrase")
        # Alive packets keep coming, but nothing is read for 8 s while the
        # recorder streams speech at twice real time.
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            helper.send(op="alive")
            time.sleep(0.2)
        self.assertIsNone(helper.process.poll(), "the helper is still running")
        helper.send(op="capture", on=False)
        helper.receive("paused", timeout=20)

    def test_a_stalled_keyboard_stops_capture(self):
        helper = self.start(zeros(1))
        helper.send(op="capture", on=True)
        self.assertEqual(helper.receive("error", timeout=6, keep_alive=False)["reason"], "keyboard-stalled")
        self.assertFalse(helper.recorder_alive())

    def test_end_of_file_stops_the_helper_and_recorder(self):
        helper = self.start(zeros(1))
        helper.send(op="capture", on=True)
        deadline = time.monotonic() + 5
        while not helper.recorder_alive() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertTrue(helper.recorder_alive())
        helper.close()
        self.assertEqual(helper.process.returncode, 0)
        self.assertFalse(helper.recorder_alive())

    def test_a_killed_helper_leaves_no_recorder(self):
        helper = self.start(zeros(1))
        helper.send(op="capture", on=True)
        deadline = time.monotonic() + 5
        while not helper.recorder_alive() and time.monotonic() < deadline:
            time.sleep(0.05)
        helper.process.kill()
        helper.process.wait()
        deadline = time.monotonic() + 3
        while helper.recorder_alive() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertFalse(helper.recorder_alive())

    def test_invalid_commands_are_reported(self):
        helper = self.start()
        helper.sock.send(b"not json")
        self.assertEqual(helper.receive("error")["reason"], "invalid-command")
        helper.send(op="unknown")
        self.assertEqual(helper.receive("error")["reason"], "invalid-command")

    def test_nothing_is_printed_and_core_dumps_are_off(self):
        marker = "zebra marker 4217"
        self.server.reply = lambda path, f: (200, json.dumps({"text": marker}).encode())
        helper = self.start()
        helper.send(op="capture", on=True)
        ready = helper.receive("ready")
        limits = Path(f"/proc/{helper.process.pid}/limits").read_text()
        self.assertRegex(limits, r"Max core file size\s+0\s+0")
        helper.send(op="prompt", id=ready["id"], text="secret context 9931")
        self.assertEqual(helper.receive("text")["text"], marker)
        helper.close()
        self.assertEqual(helper.output, (b"", b""))

    def test_server_checks_never_send_credentials(self):
        with tempfile.TemporaryDirectory() as directory:
            ca = make_ca(directory)
            if ca is None:
                self.skipTest("openssl is not installed")
            context = ssl.create_default_context(ssl.Purpose.CLIENT_AUTH)
            context.load_cert_chain(ca / "server.pem", ca / "server.key")
            secure = FakeServer(context)
            self.addCleanup(secure.close)
            helper = Process(self, zeros(1), ca=str(ca / "ca.pem"))
            helper.send(op="configure", server=f"https://127.0.0.1:{secure.port}/v1")
            helper.send(op="test")
            self.assertTrue(helper.receive("test")["ok"])
            self.assertNotIn("Authorization", secure.requests[0][1])
            helper.send(op="configure", server=f"127.0.0.1:{self.server.port}")
            helper.send(op="test")
            self.assertTrue(helper.receive("test")["ok"])
            self.assertNotIn("Authorization", self.server.requests[0][1])


if __name__ == "__main__":
    unittest.main()
