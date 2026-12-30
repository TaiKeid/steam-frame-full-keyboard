"""File, consent and model policy tests. Uses only temporary profiles."""
import asyncio
import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import AsyncMock, Mock, mock_open, patch

source = Path(__file__).resolve().parents[1] / "sync/keyboard_sync.py"
spec = importlib.util.spec_from_file_location("keyboard_sync", source)
sync = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sync)


class Events:
    def __init__(self):
        self.messages = []

    def state(self, value):
        self.messages.append(value)


class TestPolicy(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        self.replica = sync.Replica(root / "profile", root / "models", "pc")
        self.replica.models.mkdir()
        self.events = Events()
        self.service = sync.Service(self.replica, self.events)
        self.events.messages.clear()

    def test_panel_backward_compatibility(self):
        bar = "1 0 0 0 0 1 0 -.2 0 0 1 .23"
        viewer = "1 .95 .1 h 1 0 0 .1 0 1 0 -.3 0 0 1 0"
        for field in ("opening", "arrival", "panel"):
            for legacy in ("0", viewer, "1 .95 .1 d " + bar):
                self.assertEqual(sync.panel_fields(field, legacy), {field: legacy})
                self.assertEqual(sync.packet_panel({field: legacy}, field), legacy)
            both = viewer + " d " + bar
            packet = sync.panel_fields(field, both)
            self.assertEqual(packet[field], viewer)
            self.assertEqual(sync.packet_panel(packet, field), both)
            for invalid in (123, "bad", "0" * 512):
                with self.assertRaises(ValueError):
                    sync.packet_panel({field: viewer, "bar_offset": invalid}, field)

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
        del macro["repeat"]
        self.assertEqual(sync.profiles(raw), clean, "missing repeat defaults to Once")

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

    def test_run_labels_cross_devices_without_launch_data(self):
        root = self.replica.config.parent
        frame, first, second = [sync.Replica(root / name, root / "models", role)
                                for name, role in (("hmd", "frame"), ("a", "pc"), ("b", "pc"))]
        action = {"kind": "run", "script": "not-shared.sh"}
        profile = {"id": "one", "name": "Tools", "buttons": [{"label": "Private", "action": action}]}
        sync.write(frame.files[1], {"schema_version": 1, "profiles": [profile]})
        portable = frame.local()
        public = portable[1]["profiles"][0]
        self.assertEqual(public["buttons"], [])
        self.assertEqual(public["remote_buttons"][0]["label"], "Private")
        self.assertEqual(public["remote_buttons"][0]["device"], "Steam Frame")
        self.assertNotIn("action", public["remote_buttons"][0])
        self.assertNotIn(b"not-shared", sync.encode(portable))
        self.assertEqual(public["remote_runs"], [frame.run_tag("one")])
        self.assertNotEqual(first.run_tag("one"), second.run_tag("one"))
        first.stage(portable, first.stamps(), "1")
        staged = sync.read(first.root / "incoming/shortcuts.json", {})
        self.assertEqual(staged["profiles"][0], public)
        sync.write(first.files[1], staged)
        # Receiving our own marker back does not give us a remote warning.
        frame.stage(first.local(), frame.stamps(), "2")
        arrival = frame.root / "incoming"
        self.assertEqual(sync.read(arrival / "shortcuts.json", {})["profiles"][0]["remote_runs"], [])
        self.assertEqual(sync.read(arrival / "request.json", {})["returned"], ["one"])
        removed = {"schema_version": 1, "profiles": [], "removed_runs": public["remote_runs"]}
        for replica in (frame, second):
            sync.write(replica.files[1], {"schema_version": 1, "profiles": [profile]})
            replica.stage([portable[0], removed], replica.stamps(), "3")
            deleted = sync.read(replica.root / "incoming/request.json", {})["deleted"]
            self.assertEqual(deleted, ["one"] if replica is frame else [])

    def test_legacy_profile_guid_survives_an_interrupted_first_return(self):
        root = self.replica.config.parent
        frame = sync.Replica(root / "hmd", root / "models", "frame")
        second = sync.Replica(root / "second", root / "models", "pc")
        other = sync.Replica(root / "other", root / "models", "frame")
        bars = {"schema_version": 1, "profiles": [
            {"id": "p1", "name": "First", "buttons": []},
            {"id": "p2", "name": "Second", "buttons": []},
            {"id": "personal", "name": "Custom", "buttons": []}]}
        sync.write(frame.files[1], bars)
        sync.write(other.files[1], bars)

        def receive(source, pc):
            config, portable = source.local()
            self.assertEqual(sync.profiles(portable), portable)
            pc.stage([config, portable], pc.stamps(), "1")
            staged = sync.read(pc.root / "incoming/shortcuts.json", {})
            self.assertNotEqual(sync.profile_metadata(staged), sync.profile_metadata(portable))
            self.assertNotIn("migration_id", staged["profiles"][0])
            self.assertEqual(staged["profiles"][0]["legacy_id"], "p1")
            self.assertEqual(staged["profiles"][0]["created_on"], "frame")
            ids = [p["id"] for p in staged["profiles"]]
            self.assertEqual(ids[2], "personal")
            self.assertNotEqual(ids[0], ids[1])
            return ids

        first = receive(frame, self.replica)
        # No reply from the first PC. Restart and rename before switching PCs.
        bars["profiles"][0]["name"] = "Renamed"
        sync.write(frame.files[1], bars)
        frame = sync.Replica(frame.config, frame.models, "frame")
        self.assertEqual(receive(frame, second), first)
        other_id = receive(other, second)[0]
        self.assertNotEqual(other_id, first[0])
        other.stage(frame.local(), other.stamps(), "2")
        request = sync.read(other.root / "incoming/request.json", {})
        self.assertEqual(request["migrations"]["p1"], other_id)
        # The same host can own Run buttons on both bars independently.
        for r in (other, second):
            tags = [sync.run_owner({"legacy_id": "p1", "id": identity}, r.run_tag)
                    for identity in (first[0], other_id)]
            self.assertNotEqual(*tags)
        self.assertEqual(sync.run_owner({"legacy_id": "p1", "id": other_id}, other.run_tag),
                         other.run_tag("p1"))

    def test_owner_corrects_stale_run_description_once(self):
        owner = self.replica
        peer = sync.Replica(owner.config.parent / "other", owner.models, "frame")
        button = {"label": "Old", "run_id": "a" * 32,
                  "action": {"kind": "run", "script": "private.sh"}}
        bars = {"schema_version": 1, "profiles": [{"id": "tools", "name": "Tools", "buttons": [button]}]}
        sync.write(owner.files[1], bars)
        sync.write(peer.files[1], owner.local()[1])
        peer.version(owner.version())
        for change in ("label", "device"):
            if change == "label":
                button["label"] = "New"
            else:
                owner.device = "PC · renamed"
            sync.write(owner.files[1], bars)
            stale = peer.local()
            revision = [owner.version()[0] + 10, "frame"]
            owner.finish_import(revision, stale, ["clean", *owner.stamps()])
            self.assertGreater(owner.version(), revision)
            corrected = owner.local()
            self.assertNotIn(b"private.sh", sync.encode(corrected))
            sync.write(peer.files[1], corrected[1])
            peer.finish_import(owner.version(), corrected, ["clean", *peer.stamps()])
            self.assertEqual(peer.local(), corrected)
            self.assertEqual(peer.version(), owner.version())

    def test_interrupted_import_is_never_a_local_edit(self):
        for failed in (0, 1):
            r = self.replica
            original = r.version()
            incoming = [original[0] + 1, "frame"]
            config, bars = r.local()
            docs = [{**config, "vibration": bool(failed)},
                    {**bars, "profiles": [{"id": "p", "name": "Local", "buttons": []}]}]
            self.assertTrue(r.begin_import(incoming, docs))
            sync.write(r.files[1 - failed], docs[1 - failed])
            r.rejected(False)
            restarted = sync.Replica(r.config, r.models, r.role)
            self.assertTrue(restarted.recovering())
            self.assertEqual(restarted.version(), original)
            sync.write(r.files[failed], docs[failed])
            restarted.version(incoming)
            self.assertFalse(restarted.recovering())
            self.assertEqual(restarted.version(), incoming)
            self.replica = restarted

    def test_busy_import_does_not_mask_local_edits(self):
        r = self.replica
        original = r.version()
        r.begin_import([original[0] + 1, "frame"], r.local())
        sync.write(r.files[0], {**r.local()[0], "vibration": False})
        r.rejected(True)
        self.assertGreater(r.version(), original)

    def test_import_receipt_does_not_swallow_edits(self):
        r = self.replica
        for when in ("clean", "before", "after"):
            original = r.version()
            incoming = [original[0] + 100, "frame"]
            expected = [{**r.local()[0], "vibration": True}, r.local()[1]]
            r.begin_import(incoming, expected)
            sync.write(r.files[0], expected[0])
            marks = r.stamps()
            if when != "clean":
                sync.write(r.files[0], {**expected[0], "vibration": False})
            if when == "before":
                marks = r.stamps()
            r.finish_import(incoming, expected, ["edited" if when == "before" else "clean", *marks])
            if when == "clean":
                self.assertEqual(r.version(), incoming)
            else:
                self.assertGreater(r.version(), incoming)
            self.assertFalse(r.recovering())

    def test_lost_receipt_preserves_new_edits_but_repairs_the_other_file(self):
        for changed in (0, 1):
            for written in (None, 0, 1):
                root = self.replica.config.parent / f"case-{changed}-{written}"
                r = sync.Replica(root, root / "models", "pc")
                before = r.version()
                revision = [before[0] + 1, "frame"]
                config, bars = r.local()
                remote = [{**config, "vibration": True},
                          {**bars, "profiles": [{"id": "p", "name": "Other", "buttons": []}]}]
                r.begin_import(revision, remote)
                if written is not None:
                    sync.write(r.files[written], remote[written])
                # No reply. A later user save changes one document.
                edit = [{**config, "hide_numpad": True},
                        {**bars, "profiles": [{"id": "q", "name": "Local", "buttons": []}]}][changed]
                sync.write(r.files[changed], edit)
                r = sync.Replica(root, root / "models", "pc")
                self.assertEqual(r.version(), before)
                repaired = r.retry_data(remote, revision)
                self.assertEqual(repaired[changed], edit)
                self.assertEqual(repaired[1 - changed], remote[1 - changed])
                for path, doc in zip(r.files, repaired):
                    sync.write(path, doc)
                r.finish_import(revision, remote, ["clean", *r.stamps()], repaired != remote)
                self.assertGreater(r.version(), revision)
                self.assertFalse(r.recovering())

    def test_sending_after_unpair_recovers_only_complete_documents(self):
        for written in ((), (0,), (1,), (0, 1)):
            for edited in (None, 0, 1):
                root = self.replica.config.parent / f"recover-{written}-{edited}"
                pc = sync.Replica(root, root / "models", "pc")
                original = pc.version()
                incoming = [original[0] + 1, "frame"]
                config, bars = pc.local()
                docs = [{**config, "vibration": False},
                        {**bars, "profiles": [{"id": "a", "name": "A", "buttons": []}]}]
                pc.begin_import(incoming, docs, link="old")
                for index in written:
                    sync.write(pc.files[index], docs[index])
                pc.recover_source({"old": {}}, False)
                self.assertTrue(pc.recovering(), "original peer should complete its own retry")
                if edited is not None:
                    change = [{**docs[0], "hide_numpad": True},
                              {**docs[1], "profiles": [{"id": "b", "name": "B", "buttons": []}]}]
                    sync.write(pc.files[edited], change[edited])
                pc = sync.Replica(root, pc.models, "pc")
                pc.recover_source({"new": {}}, True)
                available = set(written)
                if edited is not None:
                    available.add(edited)
                self.assertEqual(pc.recovering(), len(available) == 1)
                if len(available) < 2:
                    self.assertEqual(pc.version(), original)
                elif edited is None:
                    self.assertEqual(pc.version(), incoming)
                else:
                    self.assertGreater(pc.version(), incoming)
                    self.assertEqual(pc.outgoing("pc")["data"][edited], change[edited])
                self.assertEqual(sync.Replica(root, pc.models, "pc").recovering(), pc.recovering())

    def test_default_expansion_still_requires_a_matching_config_rewrite(self):
        for changed in (True, False):
            root = self.replica.config.parent / f"defaults-{changed}"
            pc = sync.Replica(root, root / "models", "pc")
            config, bars = pc.local()
            saved = {**config, "hide_numpad": True, "vibration": True}
            sync.write(pc.files[0], saved)
            offer = [{**config, "vibration": not changed},
                     {**bars, "profiles": [{"id": "a", "name": "New", "buttons": []}]}]
            receipts = pc.stage(offer, pc.stamps(), "1")
            pc.begin_import([pc.version()[0] + 1, "frame"], offer, link="old", receipts=receipts)
            sync.write(pc.files[1], offer[1])
            pc.recover_source({"new": {}}, True)
            self.assertTrue(pc.recovering(), "an untouched config must not count as a rewrite")
            # A device-only edit rewrites the file but leaves the omitted
            # nondefault value untouched. An older receipt is not evidence.
            sync.write(pc.files[0], {**saved, "keep_open": True})
            (pc.root / "incoming/config.saved").write_text("f" * 32)
            pc = sync.Replica(root, pc.models, "pc")
            pc.recover_source({"new": {}}, True)
            self.assertTrue(pc.recovering(), "a local-only rewrite certified a failed import")

    def test_unwritten_shortcuts_cannot_use_a_previous_merge_receipt(self):
        pc = self.replica
        config, bars = pc.local()
        button = {"label": "Local", "run_id": "b" * 32, "action": {"kind": "run", "script": "local.sh"}}
        sync.write(pc.files[1], {**bars, "profiles": [{"id": "private", "name": "Local",
                                                       "buttons": [button]}]})
        original = pc.version()
        offer = [{**config, "vibration": False}, bars]
        old = pc.stage(offer, pc.stamps(), "1")
        (pc.root / "incoming/shortcuts.saved").write_text(old["shortcuts"])
        current = pc.stage(offer, pc.stamps(), "2")
        pc.begin_import([original[0] + 1, "frame"], offer, link="old", receipts=current)
        sync.write(pc.files[0], offer[0])
        pc.recover_source({"other": {}}, True)
        self.assertTrue(pc.recovering(), "used another import's shortcut receipt")

    def test_changed_offer_cannot_export_two_different_revisions(self):
        for failed in (0, 1):
            root = self.replica.config.parent / f"retry-{failed}"
            pc = sync.Replica(root, root / "models", "pc")
            svc = sync.Service(pc, Events())
            svc.headset = svc.active = "old"
            svc.links.saved = {"old": {"name": "First"}}
            original = pc.version()
            config, bars = pc.local()
            first = [{**config, "vibration": False},
                     {**bars, "profiles": [{"id": "a", "name": "First", "buttons": []}]}]
            second = [{**config, "vibration": True},
                      {**bars, "profiles": [{"id": "b", "name": "Second", "buttons": []}]}]
            pc.begin_import([original[0] + 1, "frame"], first, link="old")
            for path, doc in zip(pc.files, first):
                sync.write(path, doc)
            # The first app reply never arrived. Refusing a subsequent
            # offer before any write must keep the earlier journal intact.
            previous = pc.meta["pending"]
            packet = {"version": [max(pc.stamps()) + 1, "frame"], "data": second}
            svc.ui.wait = AsyncMock(side_effect=["accept 1", "busy 1"])
            self.assertFalse(asyncio.run(svc.import_data(packet, original)))
            self.assertEqual(pc.meta["pending"], previous)

            async def partial(choices, timeout):
                if isinstance(choices, set):
                    return "accept 2"
                sync.write(pc.files[1 - failed], second[1 - failed])
                return "write-failed 2"

            svc.ui.wait = partial
            self.assertFalse(asyncio.run(svc.import_data(packet, original)))
            pc = sync.Replica(root, pc.models, "pc")
            self.assertEqual(pc.meta["pending"]["revision"], packet["version"])
            pc.recover_source({"new": {}}, True)
            self.assertTrue(pc.recovering())
            self.assertEqual(pc.version(), original)
            # Another restart with no further writes is still incomplete.
            pc.begin_import(packet["version"], second, link="old")
            pc.recover_source({"new": {}}, True)
            self.assertTrue(pc.recovering())
            sync.write(pc.files[failed], second[failed])
            pc.recover_source({"new": {}}, True)
            self.assertFalse(pc.recovering())
            self.assertEqual(pc.local(), second)

    def test_retry_keeps_a_preserved_local_document_after_another_interruption(self):
        pc = self.replica
        revision = [pc.version()[0] + 1, "frame"]
        config, bars = pc.local()
        incoming = [{**config, "vibration": False}, bars]
        pc.begin_import(revision, incoming, "old")
        sync.write(pc.files[1], {**bars, "profiles": [{"id": "b", "name": "Mine", "buttons": []}]})
        retry = pc.retry_data(incoming, revision, "old")
        pc.begin_import(revision, incoming, "old", "old", retry)
        restarted = sync.Replica(pc.config, pc.models, "pc")
        self.assertEqual(restarted.retry_data(incoming, revision, "old")[1], pc.local()[1])

    def test_setup_retry_keeps_edits_across_new_first_copy_timestamps(self):
        for source, receiver in (("pc", "frame"), ("frame", "pc")):
            root = self.replica.config.parent / receiver
            r = sync.Replica(root, root / "models", receiver)
            original = r.version()
            config, bars = r.local()
            incoming = [{**config, "vibration": False}, bars]
            r.begin_import([original[0] + 1, source], incoming, "first")
            sync.write(r.files[0], incoming[0])
            # The app lost the receipt. An offline shortcut edit follows.
            edit = {**bars, "profiles": [{"id": "tools", "name": "New", "buttons": []}]}
            sync.write(r.files[1], edit)
            r = sync.Replica(root, root / "models", receiver)
            revision = [max(r.stamps()) + 100, source]
            self.assertEqual(r.retry_data(incoming, revision, "first"), [incoming[0], edit])
            self.assertEqual(r.retry_data(incoming, revision, "other"), incoming)
            changed = [config, bars]
            self.assertEqual(r.retry_data(changed, revision, "first"), changed)

    def test_reverted_setup_repairs_a_partial_retry_before_acknowledging(self):
        async def exercise(failed, edit):
            root = self.replica.config.parent / f"reverted-{failed}-{edit}"
            pc = sync.Replica(root, root / "models", "pc")
            config, bars = pc.local()
            first = [{**config, "vibration": True},
                     {**bars, "profiles": [{"id": "first", "name": "A", "buttons": []}]}]
            other = [{**config, "vibration": False},
                     {**bars, "profiles": [{"id": "second", "name": "B", "buttons": []}]}]
            for path, doc in zip(pc.files, first):
                sync.write(path, doc)
            version = pc.version()[0] + 1
            pc.finish_import([version, "frame"], first, ["clean", *pc.stamps()],
                             setup_link="pair", setup_device=True)
            pc.begin_import([version + 1, "frame"], other, "pair", "pair")
            sync.write(pc.files[1 - failed], other[1 - failed])
            if edit:
                edited = [{**first[0], "hide_numpad": True},
                          {**bars, "profiles": [{"id": "mine", "name": "Mine", "buttons": []}]}]
                sync.write(pc.files[failed], edited[failed])
            pc = sync.Replica(root, pc.models, "pc")
            expected = list(first)
            if edit:
                expected[failed] = pc.local()[failed]
            svc = sync.Service(pc, Events())
            svc.active = svc.headset = "pair"
            svc.links.saved = {"pair": {"name": "Test", "initial": "frame"}}

            async def save(options, timeout):
                if isinstance(options, set):
                    return "accept 1"
                folder = pc.root / "incoming"
                self.assertFalse(sync.read(folder / "request.json", {})["setup_device"])
                for path in pc.files:
                    sync.write(path, sync.read(folder / path.name, None))
                return "saved 1 clean " + " ".join(map(str, pc.stamps()))

            svc.ui.wait = save
            inbox = asyncio.Queue()
            inbox.put_nowait({"version": [version + 2, "frame"]})
            inbox.put_nowait({"version": [version + 3, "frame"], "data": first})
            outbox = asyncio.Queue()

            async def send(queue, **packet):
                await queue.put(packet)

            with patch.object(sync, "send", send):
                task = asyncio.create_task(svc.exchange(inbox, outbox, "frame"))
                try:
                    await asyncio.wait_for(outbox.get(), 1)
                    self.assertTrue((await asyncio.wait_for(outbox.get(), 1))["saved"])
                    self.assertFalse(pc.recovering())
                    self.assertEqual(pc.local(), expected)
                    self.assertEqual(svc.links.saved["pair"]["initial"], "auto")
                    self.assertTrue(svc.links.saved["pair"]["setup_download"])
                    last = pc.version()
                    sync.write(pc.files[0], {**expected[0], "curved_keyboard": True})
                    self.assertGreater(pc.version(), last)
                finally:
                    task.cancel()
                    await asyncio.gather(task, return_exceptions=True)

        for failed in (0, 1):
            for edit in (False, True):
                asyncio.run(exercise(failed, edit))

    def test_lost_network_ack_does_not_repeat_setup_or_advance_source(self):
        root = self.replica.config.parent
        pc = self.replica
        frame = sync.Replica(root / "frame", root / "speech", "frame")
        original = pc.local()
        offered = [pc.version()[0] + 1, "pc"]
        # Both documents were saved but the sender never got its reply.
        frame.finish_import(offered, original, ["clean", *frame.stamps()], setup_link="pair")
        sync.write(frame.files[0], {**original[0], "hide_numpad": True})
        sync.write(frame.files[1], {**original[1], "profiles": [
            {"id": "mine", "name": "Offline", "buttons": []}]})
        newer = frame.version()
        frame = sync.Replica(frame.config, frame.models, "frame")
        self.assertGreater(newer, offered)
        self.assertIsNone(frame.completed_copy("other", "pc", original))
        self.assertIsNone(frame.completed_copy("pair", "frame", original))
        self.assertIsNone(frame.completed_copy("pair", "pc", frame.local()))

        async def reconnect():
            source, receiver = sync.Service(pc, Events()), sync.Service(frame, Events())
            for svc in (source, receiver):
                svc.headset = svc.active = svc.host = "pair"
                svc.links.saved = {"pair": {"name": "test", "initial": "pc"}}
            to_pc, to_frame = asyncio.Queue(), asyncio.Queue()
            async def deliver(queue, **packet):
                await queue.put(packet)
            with patch.object(sync, "stream_host", return_value="pair"), patch.object(sync, "send", deliver):
                tasks = [asyncio.create_task(source.exchange(to_pc, to_frame, "pc")),
                         asyncio.create_task(receiver.exchange(to_frame, to_pc, "pc"))]
                try:
                    for _ in range(50):
                        await asyncio.sleep(0)
                        if source.links.saved["pair"]["initial"] == "auto":
                            break
                    self.assertEqual(source.links.saved["pair"]["initial"], "auto")
                    self.assertEqual(receiver.serial, 0, "already saved documents were restaged")
                finally:
                    for task in tasks:
                        task.cancel()
                    await asyncio.gather(*tasks, return_exceptions=True)

        asyncio.run(reconnect())
        self.assertEqual(pc.version(), offered)
        self.assertEqual(frame.version(), newer)
        self.assertTrue(frame.local()[0]["hide_numpad"])
        self.assertEqual(frame.local()[1]["profiles"][0]["id"], "mine")
        frame.retire_copy("pair")
        self.assertIsNone(frame.completed_copy("pair", "pc", original))

    def test_speech_is_local_except_for_explicit_setup(self):
        for role in ("pc", "frame"):
            root = self.replica.config.parent
            r = sync.Replica(root / role, root / "models", role)
            base = r.local()[0]
            revision = r.version()
            for mode in ("off", "server", "device"):
                sync.write(r.files[0], {**base, "dictation": mode, "dictation_send_gap_ms": 40,
                                       "dictation_direct": True, "dictation_fallback": True,
                                       "dictation_device_model": "small-q4_0"})
                self.assertEqual(r.summary(), {"version": revision})
                for initial in ("pc", "frame", "auto"):
                    packet = r.outgoing(initial)
                    self.assertFalse(any(k.startswith("dictation") for k in packet["data"][0]))
                    self.assertEqual(bool(packet.get("setup_device")),
                                     role == initial == "frame" and mode == "device")

    def test_setup_download_requires_acceptance(self):
        svc = self.service
        svc.headset = svc.active = "one"
        svc.links.saved = {"one": {"name": "First", "initial": "frame"}, "two": {"name": "Second"}}
        svc.links.save()
        r = self.replica
        packet = {"version": [r.version()[0] + 1, "frame"], "data": r.local(),
                  "setup_device": True}
        svc.ui.wait = AsyncMock(side_effect=["accept 1", "saved 1 clean 0 0"])
        self.assertTrue(asyncio.run(svc.import_data(packet, r.version(), "frame")))
        # A failed queue write must leave the direction retryable. Restart
        # after the receipt is saved and replay without another import.
        with patch.object(svc.links, "save", side_effect=OSError):
            with self.assertRaises(OSError):
                svc.links.finish_setup("one", "frame")
        self.assertEqual(svc.links.saved["one"]["initial"], "frame")
        r = sync.Replica(r.config, r.models, "pc")
        svc = sync.Service(r, self.events)
        svc.active = "one"
        self.assertEqual(r.completed_copy("one", "frame", packet["data"]), packet["version"])
        svc.links.finish_setup("one", "frame")
        self.assertEqual(sync.Links(r, self.events).saved["one"]["initial"], "auto")
        r.retire_copy("one")
        svc.offer_setup_download()
        self.assertEqual(self.events.messages[-1], "setup-download 0 one")
        # Simulate a disconnect before the UI can start the job.
        svc = sync.Service(r, self.events)
        svc.active = "two"
        self.events.messages.clear()
        svc.offer_setup_download()
        self.assertFalse(self.events.messages)
        svc.active = "one"
        svc.offer_setup_download()
        self.assertEqual(self.events.messages, ["setup-download 0 one"])
        svc.command("download-accepted 0 one")
        self.assertNotIn("setup_download", sync.Links(r, self.events).saved["one"])

    def test_changed_setup_retry_keeps_first_speech_choice_and_current_pc_mode(self):
        for first in (True, False):
            root = self.replica.config.parent / f"speech-{first}"
            pc = sync.Replica(root, root / "models", "pc")
            original = pc.local()
            revision = [pc.version()[0] + 1, "frame"]
            pc.finish_import(revision, original, ["clean", *pc.stamps()], setup_link="pair",
                             setup_device=first)
            # Restart before retiring setup. A change to a portable setting
            # bypasses the same-content acknowledgment path.
            pc = sync.Replica(root, pc.models, "pc")
            svc = sync.Service(pc, Events())
            svc.headset = svc.active = "pair"
            svc.links.saved = {"pair": {"name": "Test", "initial": "frame"}}
            changed = [{**original[0], "hide_numpad": True}, original[1]]
            self.assertIsNone(pc.completed_copy("pair", "frame", changed))
            packet = {"version": [revision[0] + 1, "frame"], "data": changed,
                      "setup_device": not first}
            svc.ui.wait = AsyncMock(side_effect=["accept 1", "saved 1 clean 0 0"])
            self.assertTrue(asyncio.run(svc.import_data(packet, pc.version(), "frame")))
            staged = pc.root / "incoming"
            self.assertTrue(sync.read(staged / "config.json", {})["hide_numpad"])
            self.assertFalse(sync.read(staged / "request.json", {})["setup_device"])
            self.assertEqual(pc.completed_copy("pair", "frame", changed), packet["version"])
            svc.links.finish_setup("pair", "frame")
            self.assertEqual(svc.links.saved["pair"].get("setup_download", False), first)

    def test_setup_download_only_for_the_original_local_dictation_choice(self):
        r = self.replica
        for name, source, on_device in (("off", "frame", False), ("server", "frame", False),
                                        ("outgoing", "pc", False), ("enabled", "frame", True)):
            links = self.service.links
            links.saved[name] = {"name": name, "initial": source}
            if source == "frame":
                r.finish_import([r.version()[0] + 1, source], r.local(), ["clean", *r.stamps()],
                                setup_link=name, setup_device=on_device)
            links.finish_setup(name, source)
            self.assertEqual(links.saved[name].get("setup_download", False), on_device)

    def test_unchanged_invalid_offers_stay_out_of_heartbeats(self):
        async def exercise(initial, legacy=False):
            root = self.replica.config.parent / f"offers-{initial}-{legacy}"
            pc = sync.Replica(root / "pc", root / "models", "pc")
            frame = sync.Replica(root / "frame", root / "models", "frame")
            receiver, sender = sync.Service(pc, Events()), sync.Service(frame, Events())
            for svc in (sender, receiver):
                svc.headset = svc.host = svc.active = "pair"
                svc.links.saved = {"pair": {"name": "Test", "initial": initial}}
            cfg = frame.local()[0]
            sync.write(frame.files[0], {**cfg, "active": {**cfg["active"], "theme": "missing"}})
            to_pc, to_frame, waiting = asyncio.Queue(), asyncio.Queue(), asyncio.Queue()
            offers = []
            reply = "invalid"

            async def transfer(queue, **packet):
                if "data" in packet:
                    offers.append(packet)
                if legacy and queue is to_pc:
                    packet.pop("offer", None)
                await queue.put(packet)

            async def answer(options, timeout):
                action = "accept" if isinstance(options, set) else reply
                return f"{action} {receiver.serial}"

            async def pause(delay):
                self.assertEqual(delay, 2)
                wake = asyncio.get_running_loop().create_future()
                waiting.put_nowait(wake)
                await wake

            gates = []

            async def heartbeat(count):
                for gate in gates:
                    gate.set_result(None)
                gates.clear()
                for _ in range(2):
                    gates.append(await asyncio.wait_for(waiting.get(), 1))
                self.assertEqual(len(offers), count)

            receiver.ui.wait = answer
            with (patch.object(sync, "stream_host", return_value="pair"),
                  patch.object(sync, "send", transfer), patch.object(asyncio, "sleep", pause)):
                tasks = [asyncio.create_task(sender.exchange(to_frame, to_pc, initial)),
                         asyncio.create_task(receiver.exchange(to_pc, to_frame, initial))]
                try:
                    await heartbeat(1)
                    if legacy:
                        await heartbeat(2)
                        self.assertEqual(receiver.serial, 1)
                        return
                    for _ in range(5):
                        await heartbeat(1)
                    self.assertEqual(receiver.serial, 1)
                    receiver.command("profiles-reloaded")
                    await heartbeat(2)
                    await heartbeat(2)
                    sync.write(pc.files[0], {**pc.local()[0], "keep_open": True})
                    await heartbeat(3)
                    await heartbeat(3)
                    # Busy and transient write errors must still retry.
                    reply = "busy"
                    sync.write(frame.files[0], {**frame.local()[0], "vibration": False})
                    await heartbeat(4)
                    reply = "write-failed"
                    await heartbeat(5)
                    await heartbeat(6)
                    self.assertEqual(receiver.serial, 6)
                finally:
                    for task in tasks:
                        task.cancel()
                    await asyncio.gather(*tasks, return_exceptions=True)

        asyncio.run(exercise("auto"))
        asyncio.run(exercise("frame"))
        asyncio.run(exercise("auto", legacy=True))

    def test_invalid_import_waits_for_changed_profiles(self):
        svc = self.service
        svc.headset = svc.active = "one"
        svc.links.saved = {"one": {"name": "First"}}
        r = self.replica
        original = r.version()
        config, bars = r.local()
        data = [{**config, "active": {**config["active"], "theme": "missing"}}, bars]
        packet = {"version": [original[0] + 1, "frame"], "data": data}
        svc.ui.wait = AsyncMock(side_effect=[s for i in range(1, 5)
                                             for s in (f"accept {i}", f"invalid {i}")])
        attempt = lambda: asyncio.run(svc.import_data(packet, original, "frame"))
        self.assertFalse(attempt())
        with patch.object(sync.os, "replace") as replace, patch.object(sync.os, "fsync") as fsync:
            for _ in range(3):
                packet["version"][0] += 1
                self.assertFalse(attempt())
            replace.assert_not_called()
            fsync.assert_not_called()
        self.assertEqual(svc.serial, 1)
        data[0]["active"]["theme"] = "another"
        self.assertFalse(attempt())
        svc.command("profiles-reloaded")
        self.assertFalse(attempt())
        sync.write(r.files[0], config)
        self.assertFalse(attempt())
        self.assertEqual(svc.serial, 4)

    def test_busy_drafts_never_stage_or_flush(self):
        svc = self.service
        svc.headset = svc.active = "one"
        svc.links.saved = {"one": {"name": "First"}}
        r = self.replica
        original = r.version()
        packet = {"version": [original[0] + 1, "frame"], "data": r.local()}
        svc.ui.wait = AsyncMock(side_effect=["busy 1", "busy 2", "busy 3"])
        with patch.object(sync.os, "replace") as replace, patch.object(sync.os, "fsync") as fsync:
            for _ in range(3):
                self.assertFalse(asyncio.run(svc.import_data(packet, original)))
            replace.assert_not_called()
            fsync.assert_not_called()
        self.assertFalse(r.recovering())

    def test_independent_saved_links(self):
        links = self.service.links
        for i in ("a", "b"):
            links.saved[i] = {"token": i * 64, "certificate": i * 64, "device": i * 64, "name": i}
        links.save()
        self.service.headset = "b" * 64
        self.assertFalse(self.service.matches(links.saved["a"]))
        self.assertTrue(self.service.matches(links.saved["b"]))
        self.service.active = "b"
        with patch.object(self.service, "job") as job:
            self.service.command("forget a")
            job.cancel.assert_not_called()
            self.assertFalse(self.service.changed.is_set())
            self.assertIn("a", links.revoked)
        restored = sync.Links(self.replica, self.events)
        self.assertEqual(list(restored.saved), ["b"])
        self.assertNotIn("token", restored.revoked["a"])
        self.assertEqual(restored.saved["b"], links.saved["b"])

    def test_stream_host_requires_unambiguous_connected_endpoint(self):
        line = "  1: 0100007F:28A0 0200007F:28A0 01 00000000:00000000\n"
        mapped = line.replace("0200007F", "0000000000000000FFFF00000200007F")
        for data, result in [(line, "127.0.0.2"), (mapped, "127.0.0.2"), (line.replace("28A0", "28A1"), None),
                             (line.replace(" 01 ", " 07 "), None),
                             (line + line.replace("0200007F", "0300007F"), None)]:
            with patch("builtins.open", side_effect=lambda *a, **kw: mock_open(read_data=data)()):
                self.assertEqual(sync.stream_host(), result)

    def test_flatscreen_requires_one_address_and_a_connected_stream_client(self):
        play = [b"streaming_client", b"--appid", b"202355"]
        host = b"192.168.1.23"
        self.assertEqual(sync.play_address(play + [b"--server", host + b":27036"]), host.decode())
        self.assertEqual(sync.play_address(play + [b"--server=" + host, b"192.168.1.9"]), host.decode())
        for args in ([], [host], play, play + [host], play + [b"--server", b"127.0.0.1"],
                     play + [b"--server", b"0.0.0.0"], play + [b"--server", host + b":0"],
                     play + [b"--server", host, b"--server", host], play + [b"--host", host],
                     play + [b"--appid", b"1", b"--server", host]):
            self.assertIsNone(sync.play_address(args))
        r = self.replica
        svc = sync.Service(sync.Replica(r.config.parent / "frame", r.models, "frame"), Events())
        svc.headset = "a" * 64
        svc.links.saved = {"saved": {}}
        discovery = sync.Discovery(playing=svc.on_play_host)
        transport = Mock()
        discovery.connection_made(transport)
        addr = (host.decode(), 123)
        discovery.datagram_received(sync.PLAY_QUERY, addr)
        discovery.datagram_received(sync.PLAY_LOOKUP, addr)
        transport.sendto.assert_not_called()
        with patch.object(sync, "remote_play_host", return_value=host.decode()):
            svc.command("play-pid 22")
            discovery.datagram_received(sync.PLAY_QUERY, ("192.168.1.9", 123))
            transport.sendto.assert_not_called()
            discovery.datagram_received(sync.PLAY_QUERY, addr)
            transport.sendto.assert_called_once_with(sync.PLAY_REPLY, addr)
            alternate = ("100.70.0.5", 123)
            discovery.datagram_received(sync.PLAY_LOOKUP, alternate)
            transport.sendto.assert_called_with(sync.PLAY_REPLY, alternate)
            svc.command("play-pid 0")
            discovery.datagram_received(sync.PLAY_QUERY, addr)
            discovery.datagram_received(sync.PLAY_LOOKUP, alternate)
            self.assertEqual(transport.sendto.call_count, 2)

    def test_play_discovery_retries_hostname_when_broadcast_is_silent(self):
        async def exercise():
            pc = self.service
            loop = asyncio.get_running_loop()
            alternate = "100.70.0.5"
            pc.play_hints = {alternate}
            pc.resolve_after = loop.time() + 5
            sent = []
            async def open_udp(factory, **kwargs):
                protocol = factory()
                def sendto(payload, dest):
                    sent.append(payload)
                    if payload == sync.PLAY_LOOKUP and dest == (alternate, sync.PORT):
                        protocol.datagram_received(sync.PLAY_REPLY, dest)
                return Mock(sendto=sendto), protocol
            with patch.object(loop, "create_datagram_endpoint", open_udp), patch.object(asyncio, "sleep", AsyncMock()):
                self.assertEqual(await pc.playing_addresses(), {alternate})
                self.assertEqual(sent, [sync.PLAY_QUERY, sync.PLAY_LOOKUP])
        asyncio.run(exercise())

    def test_play_route_rechecks_pair_before_activation(self):
        async def exercise(pin, device, valid_address=True):
            pc = self.service
            pc.companion = True
            pc.links.saved = {"key": {"initial": "auto", "certificate": "test-pin",
                                      "token": "mock", "device": "test-device"}}
            pc.playing_addresses = AsyncMock(return_value={"100.71.0.1"})
            a, b = asyncio.Queue(), asyncio.Queue()
            direct = "192.168.1.8" if valid_address else "127.0.0.1"
            a.put_nowait({"device": "test-device", "play_route": direct})
            b.put_nowait({"device": device, "companion": True})
            first, second = Mock(), Mock()
            pc.connect = AsyncMock(side_effect=[(a, first, "test-pin"), (b, second, pin)])
            pc.companion_exchange = AsyncMock()
            with patch.object(sync, "send", AsyncMock()) as send:
                await pc.companion_scan()
                if valid_address and pin == "test-pin" and device == "test-device":
                    pc.companion_exchange.assert_awaited_once_with(b, second, "key")
                    self.assertEqual(pc.last_address, direct)
                else:
                    pc.companion_exchange.assert_not_called()
                self.assertEqual(pc.connect.await_count, 2 if valid_address else 1)
                if not valid_address or pin != "test-pin":
                    self.assertEqual(send.await_count, 1)
            first.close.assert_called_once()
            self.assertIsNone(pc.active)
        asyncio.run(exercise("test-pin", "test-device"))
        asyncio.run(exercise("different", "test-device"))
        asyncio.run(exercise("test-pin", "different"))
        asyncio.run(exercise("test-pin", "test-device", False))

    def test_companion_is_session_only_and_separate_from_steamvr(self):
        async def exercise():
            pc = self.service
            root = pc.r.config.parent
            frame = sync.Service(sync.Replica(root / "headset", root / "models", "frame"), Events())
            frame.headset = "d" * 64
            ctx, cert = sync.server_context(frame.r.root)
            sent, arrived = asyncio.Queue(), asyncio.Queue()
            pc.ui.forward = arrived.put_nowait
            frame.ui.forward = sent.put_nowait
            pc.playing_addresses = AsyncMock(return_value=set())
            pc.connect = AsyncMock()
            await pc.companion_scan()
            pc.playing_addresses.assert_not_called()
            pc.command("companion on")
            await pc.companion_scan()
            pc.playing_addresses.assert_not_called()
            token = sync.secrets.token_hex(32)
            commitment = sync.digest(token.encode())
            key = commitment[:16]
            pc.links.saved[key] = {"initial": "ask", "device": frame.headset,
                                   "token": token, "certificate": cert, "name": "Test"}
            frame.links.saved[key] = {"commitment": commitment, "name": "PC"}
            await pc.companion_scan()
            pc.playing_addresses.assert_not_called()
            pc.links.saved[key]["initial"] = "auto"
            pc.headset = frame.headset
            await pc.companion_scan()
            pc.playing_addresses.assert_not_called()
            pc.headset = None
            await pc.companion_scan()
            pc.playing_addresses.return_value = {"127.0.0.1", "127.0.0.2"}
            await pc.companion_scan()
            pc.connect.assert_not_called()

            async def accept(reader, writer):
                await frame.serve_one(reader, writer, cert)
            server = await asyncio.start_server(accept, "127.0.0.1", 0, ssl=ctx)
            pc.playing_addresses.side_effect = lambda: {"127.0.0.1"}
            pc.connect = sync.Service.connect.__get__(pc)
            frame.play_pid = 100
            frame.play_host = "127.0.0.2"
            with patch.object(sync, "PORT", server.sockets[0].getsockname()[1]), \
                 patch.object(sync, "remote_play_host", return_value="127.0.0.1"), \
                 patch.object(sync, "stream_host", return_value=None):
                async with server:
                    with self.assertRaises(asyncio.IncompleteReadError):
                        await pc.companion_scan()
                    self.assertIsNone(pc.play_session)
                    frame.play_host = "127.0.0.1"
                    pc.job = asyncio.create_task(pc.companion_scan())
                    start_pc = (await arrived.get()).decode().split()
                    start_frame = (await sent.get()).decode().split()
                    self.assertEqual(start_pc[0], "play-start")
                    self.assertEqual(start_frame[3], "100")
                    frame.command("play-send retired stale")
                    frame.command("play-send " + start_frame[2] + " sample")
                    while True:
                        packet = await arrived.get()
                        if packet.startswith(b"play-data"):
                            self.assertEqual(packet.decode(), "play-data " + start_pc[2] + " sample")
                            break
                    pc.command("play-send " + start_pc[2] + " reply")
                    while True:
                        packet = await sent.get()
                        if packet.startswith(b"play-data"):
                            self.assertEqual(packet.decode(), "play-data " + start_frame[2] + " reply")
                            break
                    frame.command("play-pid 0")
                    await asyncio.gather(pc.job, return_exceptions=True)
                    self.assertIsNone(pc.play_session)
                    self.assertIsNone(pc.active)
                    self.assertFalse(any("transfer " in s for s in pc.ui.messages + frame.ui.messages))
                    self.assertFalse(pc.r.record.exists())
        asyncio.run(asyncio.wait_for(exercise(), 6))

    def test_resume_to_gamescope(self):
        async def exercise(was_pc, panel):
            root = self.replica.config.parent
            svc = sync.Service(sync.Replica(root / "frame", root / "models", "frame"), self.events)
            svc.links.saved = {"one": {}}
            svc.active = "one"
            svc.headset = svc.host = "mock"
            svc.pc_owns = was_pc
            svc.remote_panel = panel
            svc.returning = ("one", "mock", asyncio.create_task(asyncio.sleep(5)))
            svc.panel_exchange = AsyncMock()
            reader = asyncio.Queue()
            reader.put_nowait({"take": True})
            await svc.frame_exchange(reader, Mock(drain=AsyncMock()), "auto", False)
            svc.returning[2].cancel()
            expected = "home " + panel if was_pc else "stay"
            self.assertEqual(self.events.messages[-1], "transfer 0 " + expected)

        with patch.object(sync, "stream_host", return_value="mock"):
            for prior in (True, False):
                for panel in ("1 1.25 0.14", "0 1.25 0.14"):
                    asyncio.run(exercise(prior, panel))

    def test_stream_gate(self):
        self.service.links.saved = {"one": {}}
        self.service.active = "one"
        with self.assertRaises(ConnectionError):
            self.service.check_route()
        self.service.headset = "a" * 64
        self.service.check_route()
        self.replica.role = "frame"
        self.service.host = None
        with self.assertRaises(ConnectionError):
            self.service.check_route()

    def test_cancel_window_on_disconnect(self):
        async def exercise():
            stopped = asyncio.Event()

            async def pending(_):
                try:
                    await asyncio.Event().wait()
                finally:
                    stopped.set()

            self.service.window = pending
            self.service.headset = "a" * 64
            reader = asyncio.StreamReader()
            reader.feed_eof()

            class Writer:
                def write(self, _):
                    pass

                async def drain(self):
                    pass

            with self.assertRaises(asyncio.IncompleteReadError):
                await self.service.server_pair(reader, Writer(), "a" * 64, {"commitment": "b" * 64})
            self.assertTrue(stopped.is_set())
            self.assertFalse(self.service.links.saved)

        asyncio.run(exercise())

    def test_two_headsets_and_two_pcs(self):
        async def exercise():
            root = self.replica.config.parent
            opened, connected = [], asyncio.Queue()

            async def frame(name):
                profile = sync.Replica(root / name, root / "models", "frame")
                worker = sync.Service(profile, Events())
                worker.headset = name * 64
                ctx, pin = sync.server_context(profile.root)

                async def display(_):
                    opened.append(name)
                    await asyncio.Event().wait()

                async def accept(reader, writer):
                    await worker.serve_one(reader, writer, pin)

                async def observe(*_):
                    connected.put_nowait(name)
                worker.window = display
                worker.exchange = observe
                server = await asyncio.start_server(accept, "127.0.0.1", 0, ssl=ctx)
                return server, worker, pin

            first, a, pin_a = await frame("a")
            second, b, pin_b = await frame("b")
            ports = [s.sockets[0].getsockname()[1] for s in (first, second)]

            async def addresses():
                return ports

            async def connect(port):
                with patch.object(sync, "PORT", port):
                    return await sync.Service.connect(self.service, "127.0.0.1")

            async def answer(options, *args):
                if callable(options):
                    return "pair 012345"
                self.assertIn("select " + pin_a, options)
                return "select " + pin_a

            async def observe(*_):
                pass

            async def link(pc):
                pc.addresses = addresses
                pc.connect = connect
                pc.ui.wait = answer
                pc.exchange = observe
                pc.pairing = True
                await pc.scan()
                pc.pairing = False
                for peer in pc.links.saved.values():
                    peer["initial"] = "auto"

            async with first, second:
                pc = self.service
                await link(pc)
                self.assertEqual(opened, ["a"])
                await link(pc)
                self.assertEqual(opened, ["a", "b"])
                self.assertEqual(len(pc.links.saved), 2)
                other = sync.Service(sync.Replica(root / "other", root / "models", "pc"), Events())
                await link(other)
                self.assertEqual(len(a.links.saved), 2)
                self.assertEqual(len(b.links.saved), 1)
                self.assertTrue(connected.empty())
                for hmd in ("b", "a"):
                    pc.headset = hmd * 64
                    await pc.scan()
                    self.assertEqual(await connected.get(), hmd)
                self.assertTrue(connected.empty())
                key = next(k for k, peer in pc.links.saved.items() if peer["certificate"] == pin_b)
                b.links.forget(key)
                pc.headset = None
                await link(pc)
                self.assertEqual(opened, ["a", "b", "a", "b"])
                self.assertNotIn(key, pc.links.saved)
                self.assertEqual(len(pc.links.saved), 2)
                self.assertEqual(len(b.links.saved), 1)

        with patch.object(sync.secrets, "randbelow", return_value=12345), \
             patch.object(sync, "stream_host", return_value="127.0.0.1"):
            asyncio.run(asyncio.wait_for(exercise(), 10))


if __name__ == "__main__":
    unittest.main()
