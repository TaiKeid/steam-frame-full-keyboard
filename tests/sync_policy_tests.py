"""File, consent and model policy tests. Uses only temporary profiles."""
import asyncio
import importlib.util
from pathlib import Path
import tempfile
import unittest

source = Path(__file__).resolve().parents[1] / "sync/keyboard_sync.py"
spec = importlib.util.spec_from_file_location("keyboard_sync", source)
sync = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sync)


class Events:
    def __init__(self):
        self.messages = []

    def state(self, value):
        self.messages.append(value)

    async def wait(self, options, timeout=0):
        return next(value for value in options if value.startswith("reject "))


class TestPolicy(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        self.replica = sync.Replica(root / "profile", root / "models", "pc")
        self.replica.models.mkdir()
        self.events = Events()
        self.service = sync.Service(self.replica, self.events)

    def test_no_secret_or_run_actions(self):
        data = {"schema_version": 1, "active": {"layout": "en-us-full", "theme": "graphite",
                "language": "en-us"}, "dictation_server": "local-only", "start_with_steamos": True,
                "replace_native_keyboard": True, "unknown": 1, "vibration": False}
        result = sync.preferences(data)
        self.assertEqual(set(result), {"active", "favorites", "schema_version", "vibration"})
        macro = {"kind": "macro", "steps": [{"keys": [{"key": "KeyA"}]}, {"wait_ms": 200}],
                 "repeat": {"mode": "once"}}
        local = {"kind": "run", "script": "local.sh"}
        raw = {"schema_version": 1, "profiles": [{"id": "p", "name": "Test", "buttons": [
            {"label": "Local", "action": local}, {"label": "Macro", "action": macro},
            {"label": "Local", "action": {"kind": "run", "command": "local"}}]}]}
        clean = sync.profiles(raw)
        self.assertEqual(clean["profiles"][0]["buttons"], [{"label": "Macro", "action": macro}])
        self.assertEqual(sync.profiles(clean), clean)

    def test_import_does_not_echo(self):
        r = self.replica
        r.version()
        rev = [20, "frame"]
        r.version(rev)
        self.assertEqual(sync.Replica(r.config, r.models, r.role).version(), rev)
        doc, _ = r.local()
        sync.write(r.files[0], {**doc, "vibration": False})
        self.assertGreater(r.version(), rev)
        revision = r.version()
        sync.write(r.files[0], {**doc, "vibration": False, "dictation_server": "private"})
        self.assertEqual(r.version(), revision)

    def test_model_inventory_is_additive(self):
        name = "small-q8_0"
        self.service.models([name, "nano"])
        self.assertEqual(self.events.messages, ["model " + name])
        path = self.replica.models / ("ggml-" + name + ".bin")
        with path.open("wb") as f:
            f.truncate(sync.MODELS[name])
        self.service.models([])
        self.assertTrue(path.exists())
        self.service.models([name])
        path.unlink()
        self.service.models([name])
        self.assertEqual(len(self.events.messages), 1)
        with self.assertRaises(ValueError):
            self.service.models(["unknown"])

    def test_frame_window_and_disconnect(self):
        async def exercise():
            async def wait_for_card(*_):
                await asyncio.Event().wait()

            self.events.wait = wait_for_card

            async def accept(code):
                return "accept " + code

            self.service.window = accept
            await self.service.approve("0000000000")
            self.assertEqual(self.events.messages[-1], "waiting")

            stopped = asyncio.Event()

            async def pending(_):
                try:
                    await asyncio.Event().wait()
                finally:
                    stopped.set()

            self.service.window = pending
            reader = asyncio.StreamReader()
            reader.feed_eof()
            with self.assertRaises(ConnectionError):
                await self.service.approve("0000000000", reader)
            self.assertTrue(stopped.is_set())
            self.assertFalse(self.replica.peer.exists())

        asyncio.run(exercise())

    def test_decline_does_not_pair(self):
        with self.assertRaises(ValueError):
            asyncio.run(self.service.approve("0000000000"))
        self.assertFalse(self.replica.peer.exists())
        self.assertFalse(self.replica.files[0].exists())


if __name__ == "__main__":
    unittest.main()
