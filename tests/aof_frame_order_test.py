#!/usr/bin/env python3
"""Serverless controls for the live framing schedule; a missing witness must be red."""
import tempfile
import unittest
import io
from pathlib import Path
from unittest.mock import patch

import aof_frame_order as battery


class Clock:
    now = 0.0

    def monotonic(self):
        self.now += 0.01
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class Schedule:
    def __init__(self, directory, *, pause=True, group=True, large=True, fired=False,
                 group_reply=2, write_reply=b"OK"):
        self.marker = Path(directory) / "debug-aof-rewrite-stage"
        self.state = Path(directory) / "debug-aof-frame-state"
        self.pause, self.group, self.large, self.fired = pause, group, large, fired
        self.group_reply, self.write_reply = group_reply, write_reply
        self.pending, self.posted = 0, 100
        self.released = False
        self.commands = []

    def cmd(self, *args):
        self.commands.append(args[:3])
        if args == ("INFO", "Persistence"):
            values = {"aof_rewrites": int(self.released),
                      "aof_groups_committed": int(self.released),
                      "aof_records_written": 4 * self.released,
                      "aof_control_frames_deferred": int(self.released and self.fired)}
            return "\r\n".join("%s:%d" % row for row in values.items()).encode()
        if args == ("DEBUG", "AOF-REWRITE-PAUSE", "after-manifest"):
            return b"OK"
        if args == ("BGREWRITEAOF",):
            if self.pause:
                self.state.write_text("5 0 100\n")
                self.marker.write_text("after-manifest\n")
            return b"Background append only file rewriting started"
        if args == ("DEBUG", "AOF-REWRITE-PAUSE", "off"):
            self.released, self.pending = True, 0
            self.state.unlink(missing_ok=True)
            return b"OK"
        if args[0] == "EVAL":
            if self.group:
                self.pending, self.posted = 3, 103
                self.state.write_text("5 3 103\n")
            return self.group_reply
        if args[0] == "GET":
            return b"directed-window-l"
        if args[0] == "STRLEN":
            return battery.LARGE_BYTES
        raise AssertionError("unexpected command %r" % (args,))

    def send(self, *args):
        self.commands.append(args[:2])
        # The first large record comes before the pause; it only moves the writer's scan.
        if self.large and self.marker.exists():
            self.pending, self.posted = 4, 104
            self.state.write_text("5 4 104\n")

    def read(self):
        if not self.released and self.marker.exists():
            raise AssertionError("large SET was read before writer release")
        if not self.released:
            return b"OK"
        return self.write_reply


class Held:
    """The server of the held window: an owner stops at its key until the file is there that lets it go."""

    def __init__(self, directory, *, holds=True, behind=True, fired=True):
        self.hold = str(Path(directory) / "hold")
        self.holds, self.behind, self.fired = holds, behind, fired
        self.written, self.commands, self.replies = 0, [], []

    def released(self):
        return Path(self.hold + ".release").exists()

    def send(self, *args, hold=0):
        if hold:
            return  # send_rest
        self.commands.append(args[:2])
        self.replies.append(3 if args[0] == "EVAL" else b"OK")
        self.written += 2 * (args[0] == "EVAL")
        if args[0] == "EVAL" and self.holds:
            Path(self.hold + ".entered").touch()

    def send_rest(self):
        self.send("SET", "b1")

    def read(self):
        reply = self.replies.pop()  # of the later command: each has a connection of its own
        if reply == 3 and not self.released():
            raise AssertionError("the held group was read before the owner was let go")
        return reply

    def cmd(self, *args):
        self.commands.append(args[:2])
        if args == ("INFO", "Persistence"):
            return ("aof_records_written:%d\r\naof_groups_committed:%d\r\naof_control_frames_deferred:%d" % (
                self.written, 2 * self.released(), self.released() and self.fired)).encode()
        if args[0] == "SET":  # in the file at once, unless it stands behind the group
            self.written += self.behind or args[2] != "behind"
            return b"OK"
        if args[0] == "EVAL":
            self.written += 1
            return 2
        if args[0] == "MGET":
            return [b"first"] * 3 + [b"second"] * 2
        return battery.LARGE_BYTES  # STRLEN


class FramingScheduleTests(unittest.TestCase):
    def setUp(self):
        self.directory = self.enterContext(tempfile.TemporaryDirectory())
        clock = Clock()
        self.enterContext(patch.object(battery.time, "monotonic", clock.monotonic))
        self.enterContext(patch.object(battery.time, "sleep", clock.sleep))
        self.enterContext(patch.object(battery, "DEADLINE_S", 0.5))
        self.enterContext(patch.object(battery.socket, "create_connection",
                                       side_effect=AssertionError("unit opened a socket")))

    def run_schedule(self, **options):
        schedule = Schedule(self.directory, **options)
        return schedule, lambda: battery.directed_window(
            schedule, schedule, ["low", "middle", "high"], self.directory, 5)

    def test_success_requires_every_witness_and_releases_before_read(self):
        schedule, run = self.run_schedule()
        groups, _ = run()
        self.assertEqual(groups, 1)
        self.assertTrue(schedule.released)
        self.assertFalse(schedule.marker.exists())
        verbs = [row[0] for row in schedule.commands]
        self.assertLess(verbs.index("EVAL"), len(verbs) - 1 - verbs[::-1].index("SET"))
        self.assertEqual(sum(row[0] == "EVAL" for row in schedule.commands), 1)

    def test_each_absent_arming_witness_fails_and_disarms(self):
        for option, message in (("pause", "writer pause"), ("group", "group fragments"),
                                ("large", "LargeBegin")):
            with self.subTest(option=option):
                schedule, run = self.run_schedule(**{option: False})
                with self.assertRaisesRegex(AssertionError, message):
                    run()
                self.assertTrue(schedule.released)
                self.assertFalse(schedule.marker.exists())

    def test_a_marker_that_waits_for_the_record_behind_it_is_red(self):
        _, run = self.run_schedule(fired=True)
        with self.assertRaisesRegex(AssertionError, "waited for the large record behind it"):
            run()

    def held_window(self, **options):
        server = Held(self.directory, **options)
        places = [(0, ["a0", "a1"], "a"), (1, ["b0", "b1"], "b"), (2, ["c0", "c1"], "c")]
        return server, lambda: battery.held_window(server, server, server, "late", places, server.hold)

    def test_held_window_has_its_order_and_wants_a_deferral(self):
        server, run = self.held_window()
        self.assertEqual(run()[0], 1)
        writes = [row for row in server.commands if row[0] in ("EVAL", "SET")]
        self.assertEqual([row[0] for row in writes], ["EVAL"] * 2 + ["SET"] * 5)
        self.assertEqual([row[1] for row in writes[2:]], ["a", "b", "c", "b1", "b"])
        _, run = self.held_window(fired=False)
        with self.assertRaisesRegex(AssertionError, "never held out"):
            run()

    def test_held_window_lets_the_owner_go_whatever_is_missing(self):
        for option, message in (("holds", "an owner held"), ("behind", "the large record kept back")):
            with self.subTest(option=option):
                Path(self.directory, "hold.entered").unlink(missing_ok=True)
                server, run = self.held_window(**{option: False})
                with self.assertRaisesRegex(AssertionError, message):
                    run()
                self.assertTrue(server.released())

    def test_the_file_tells_a_marker_that_was_held_out(self):
        def record(kind, names=()):
            body = b"".join(n.to_bytes(4, "little") for n in (len(names), *sum(names, ()))) if names else b""
            head = bytearray(battery.aof_frames.RECORD_HEADER_BYTES)
            head[:5] = battery.aof_frames.RECORD_TAG.to_bytes(4, "little") + bytes([kind])
            head[16:24] = len(body).to_bytes(8, "little")
            return bytes(head) + body

        def file(*rows):
            return [battery.aof_frames.Frame(i, 0, sid, seq, flags, 0, payload)
                    for i, (sid, seq, flags, payload) in enumerate(rows)]

        ctrl, part, begin, end = battery.aof_frames.CONTROL_SID, record(5), (7, 0, 1, b""), (7, 1, 2, b"")
        marker = (ctrl, 0, 0, record(7, ((3, 0), (4, 0))))
        one, two = (3, 0, 0, part), (4, 0, 0, part)
        for rows, count in (((one, two, begin, end, marker), 1), ((one, two, marker, begin, end), 0),
                            ((one, begin, end, two, marker), 0), ((one, two, begin, marker, end), 0)):
            self.assertEqual(len(battery.aof_frames.held_out(file(*rows))), count)

    def test_bad_replies_fail_without_rearming(self):
        for options, message in (({"group_reply": 1}, "group did not return"),
                                 ({"write_reply": b"NO"}, "large SET did not complete")):
            with self.subTest(options=options):
                schedule, run = self.run_schedule(**options)
                with self.assertRaisesRegex(AssertionError, message):
                    run()
                self.assertEqual(sum(row[0] == "EVAL" for row in schedule.commands), 1)
                self.assertTrue(schedule.released)

    def test_frame_state_rejects_missing_and_malformed_fields(self):
        self.assertIsNone(battery.frame_state(self.directory))
        for state in ("", "5 0", "5 0 extra", "5 -1 1", "5 True 1", "5 0 1 2"):
            with self.subTest(state=state):
                (Path(self.directory) / "debug-aof-frame-state").write_text(state)
                with self.assertRaisesRegex(AssertionError, "invalid debug-aof-frame-state"):
                    battery.frame_state(self.directory)
        (Path(self.directory) / "debug-aof-frame-state").write_text("5 4 104\n")
        self.assertEqual(battery.frame_state(self.directory), [5, 4, 104])

    def test_owners_are_in_the_order_of_the_scan_and_exclude_the_writer(self):
        with patch.object(battery._lib, "shards_of", return_value=[(0, 7), (1, 5), (2, 6), (3, 6), (4, 2)]):
            self.assertEqual(battery.ordered_owners(None, ["high", "writer", "middle", "same", "low"], 5),
                             ["low", "middle", "high"])
        with patch.object(battery._lib, "shards_of", return_value=[(0, 6), (1, 5), (2, 7)]):
            with self.assertRaisesRegex(AssertionError, "three shard owners"):
                battery.ordered_owners(None, ["a", "writer", "b"], 5)

    def test_stale_marker_is_not_a_successful_arm(self):
        schedule, run = self.run_schedule()
        schedule.marker.write_text("after-manifest\n")
        with self.assertRaisesRegex(AssertionError, "stale AOF rewrite marker"):
            run()
        self.assertEqual(schedule.commands, [])

    def test_control_avoids_writer_and_full_channel_producer(self):
        created = []
        class Client:
            def __init__(self, *args):
                self.tid = [5, 7, 2][len(created)]
                self.closed = False
                created.append(self)
            def cmd(self, *args):
                return self.tid
            def close(self):
                self.closed = True
        with patch.object(battery, "Resp", Client):
            chosen = battery.usable_connection("unused", 0, {5, 7})
        self.assertEqual(chosen.tid, 2)
        self.assertEqual([client.closed for client in created], [True, True, False])

    def test_failed_unlink_still_disarms_and_preserves_original_failure(self):
        schedule, _ = self.run_schedule()
        with patch.object(Path, "unlink", side_effect=OSError("unlink failure")):
            with self.assertRaisesRegex(OSError, "unlink failure"):
                battery.release_pause(schedule, schedule.marker)
            self.assertTrue(schedule.released)
            with patch.object(battery.sys, "stderr", io.StringIO()):
                with self.assertRaisesRegex(AssertionError, "original witness failure"):
                    try:
                        raise AssertionError("original witness failure")
                    finally:
                        battery.release_pause(schedule, schedule.marker)


if __name__ == "__main__":
    unittest.main()
