"""A native tail must follow the takeover history, never the observed module state."""

import unittest
from unittest.mock import Mock, patch

import redis

from . import outage_native, outage_probe
from .outage_probe import KEYS, control, issue, verify_recovery


def fixture(module="json", *, wait=True, promoted=True, keep=2):
    keys = KEYS[module]
    count = 2 * len(keys)
    source = dict(role="master", master_replid="old", port=21001, node_id="one", run_id="p1",
                  master_repl_offset=0, connected_slaves=1, slave0=dict(port=21002, state="online", offset=0))
    peer = dict(role="slave", master_replid="old", port=21002, node_id="two", run_id="p2",
                slave_repl_offset=0, master_port=21001, master_link_status="up")
    end = 3 * count * 10
    if promoted:
        primary = dict(peer, role="master", master_replid="new", master_replid2="old", master_repl_offset=end,
                       second_repl_offset=keep * count * 10 + 1, connected_slaves=1,
                       slave0=dict(port=21001, state="online"))
        replica = dict(source, role="slave", master_replid="new", slave_repl_offset=end, master_port=21002,
                       master_link_status="up")
    else:
        primary = dict(source, master_repl_offset=end)
        replica = dict(peer, slave_repl_offset=end)

    def read(node, seq):
        data = dict(port=node["port"], replication=node, expired_keys=0, evicted_keys=0)
        for key in keys:
            data[key] = dict(bloom=list(range(seq + 1, 4)), bitmap=seq, hash=seq, json=seq)[module]
            if key.startswith("cms:"):
                data[key] = 3 * seq
            if key.startswith(("json:", "hidx:")):
                data[key + ".fields"] = ["_v"]
            if key.startswith("rb:"):
                data[key + ".members"] = list(range(1, seq + 1))
            data[control(key)] = seq
            data[key + ".pttl"] = data[control(key) + ".pttl"] = -1
        return data

    rows = []
    for seq in range(1, 4):
        pos = [dict(source, master_repl_offset=10 * ((seq - 1) * count + i)) for i in range(count + 1)]
        writes = dict(json=[b"OK", seq], hash=[int(seq == 1), seq], bitmap=[1, seq], bloom=[1, seq, [seq * 3], seq])
        client = Mock()
        ack = [int(seq < 3)] if wait or seq == 1 else []
        client.parse_response.side_effect = [12, *writes[module], pos[-1], *ack, 12]
        row = issue(client, keys, seq, bool(ack))
        row.update(positions=pos, send_mono_ns=[seq * 100 - 25, seq * 100 - 24],
                   reply_mono_ns=[seq * 100 + i for i in range(count)])
        rows.append(row)
    evidence = dict(before=[source, peer], after=[primary, replica],
                    clock=dict(inject=150, pause=151, down=160, resume=190, recovered=250))
    return dict(batches=rows, wait=wait, no_promotion=False, before=[read(source, 1), read(peer, 1)],
                after=[read(primary, keep), read(replica, keep)], native=evidence)


class NativeTailTests(unittest.TestCase):
    def test_only_complete_proven_tail_can_be_classified_without_erasing_strict_errors(self):
        for module in KEYS:
            for wait in (True, False):
                with self.subTest(module=module, wait=wait):
                    result = fixture(module, wait=wait)
                    verify_recovery(KEYS[module], result)
                    rpo = result["native"]["rpo"]
                    self.assertEqual(rpo["classification"], "native_tail")
                    self.assertEqual(rpo["retained_batches"], 2)
                    lost = 2 * len(KEYS[module])
                    self.assertEqual(rpo["lost_commands"], lost)
                    self.assertEqual(rpo["window_lost_commands"], lost)
                    self.assertEqual(rpo["first_lost_delta_ns"], 150)
                    self.assertEqual(rpo["last_lost_delta_ns"], 150 + lost - 1)
                    self.assertEqual(rpo["pre_loss_ns"], 0)
                    self.assertEqual(result["wait_prefix"], 2 if wait else 1)
                    for sample in result["after"]:
                        self.assertTrue(sample["strict_errors"])
                        self.assertEqual(sample["wait_prefix_errors"], [])
                    del result["native"]
                    with self.assertRaises(AssertionError):
                        verify_recovery(KEYS[module], result)

    def test_wait_zero_does_not_predict_loss(self):
        for promoted in (True, False):
            result = fixture(promoted=promoted, keep=3)
            verify_recovery(KEYS["json"], result)
            self.assertEqual(result["native"]["rpo"]["classification"], "retained")
            self.assertEqual(result["native"]["rpo"]["lost_commands"], 0)
            self.assertEqual(result["wait_prefix"], 2)

    def test_successful_replies_alone_do_not_prove_a_write_in_the_outage(self):
        for wait in (True, False):
            for sent in ([150, 159], [159, 161], [160, 250], [249, 251], [250, 251], [251, 252]):
                with self.subTest(wait=wait, sent=sent):
                    result = fixture(promoted=False, keep=3, wait=wait)
                    # All writes reply after recovery, even when queued before it.
                    result["batches"][1].update(send_mono_ns=sent, reply_mono_ns=[260, 261])
                    with self.assertRaisesRegex(AssertionError, "outage"):
                        verify_recovery(KEYS["json"], result)
                    self.assertNotIn("rpo", result["native"])
                    self.assertEqual(result["native"]["window_batches"], [])
                    self.assertTrue(all(not sample["strict_errors"] for sample in result["after"]))

    def test_send_in_window_counts_even_if_replies_arrive_after_recovery(self):
        for sent in ([160, 161], [190, 191], [248, 249]):
            with self.subTest(sent=sent):
                result = fixture()
                result["batches"][1].update(send_mono_ns=sent, reply_mono_ns=[260, 261])
                verify_recovery(KEYS["json"], result)
                self.assertEqual(result["native"]["window_batches"], [2])
                self.assertEqual(result["native"]["rpo"]["retained_batches"], 2)

    def test_missing_or_non_monotonic_send_and_recovery_times_block_the_probe(self):
        for sent in ([], [161], [162, 161], [100, 161], [161, 201], [True, 162]):
            result = fixture()
            result["batches"][1]["send_mono_ns"] = sent
            with self.assertRaises(AssertionError):
                verify_recovery(KEYS["json"], result)
        for recovered in (None, 189, False):
            result = fixture()
            result["native"]["clock"]["recovered"] = recovered
            with self.assertRaises(AssertionError):
                verify_recovery(KEYS["json"], result)

    def test_capture_brackets_socket_send_after_packing_and_before_reading(self):
        client = Mock()
        now = 10

        def delayed_pack(commands):
            nonlocal now
            now = 20
            return b"packed"

        def delayed_send(packed):
            nonlocal now
            self.assertEqual(packed, b"packed")
            now = 30

        def delayed_read(*args):
            nonlocal now
            now = 40
            raise redis.TimeoutError("late")

        client.connection.pack_commands.side_effect = delayed_pack
        client.connection.send_packed_command.side_effect = delayed_send
        client.parse_response.side_effect = delayed_read
        with patch("ci.soak_full.outage_trace.time.monotonic_ns", side_effect=lambda: now):
            row = issue(client, KEYS["json"], 2, True, native=True)
        self.assertEqual(row["send_mono_ns"], [20, 30])
        self.assertIn("unknown", row)
        self.assertEqual(row["reply_mono_ns"], [])
        client.connection.send_packed_command.assert_called_once()

    def test_failed_send_has_no_completion_or_reply_evidence(self):
        client = Mock()
        client.connection.send_packed_command.side_effect = redis.ConnectionError("lost socket")
        row = issue(client, KEYS["json"], 2, True, native=True)
        self.assertEqual(len(row["send_mono_ns"]), 1)
        self.assertEqual(row["reply_mono_ns"], [])
        self.assertEqual(row["outcomes"], ["unknown", "unknown"])
        self.assertIn("unknown", row)
        client.parse_response.assert_not_called()

    def test_recovery_clock_precedes_waiting_for_the_writer(self):
        result = fixture()
        seed = result["batches"][0]
        result.update(batches=[], events=[])
        topo = Mock()
        topo.shards = [Mock(), Mock()]
        topo.shards[1].replica.port = 21002
        topo.slot_owner_shard.return_value = 1

        def outage(index, event):
            for name in ("pause", "down", "resume"):
                event(name)
            return True, "caught up"

        def join():
            self.assertEqual(result["native"]["clock"].get("recovered"), 140)
            raise InterruptedError("end of test")

        topo.outage_shard.side_effect = outage
        with (patch.object(outage_probe, "pair"), patch.object(outage_probe, "direct"),
              patch.object(outage_probe, "start_stream", side_effect=lambda *a: result["batches"].append(seed)),
              patch.object(outage_probe, "readback", side_effect=result["before"]),
              patch.object(outage_probe, "ThreadPoolExecutor") as pool,
              patch.object(outage_probe.time, "monotonic_ns", side_effect=[100, 110, 120, 130, 140])):
            pool.return_value.__enter__.return_value.submit.return_value.result.side_effect = join
            with self.assertRaises(InterruptedError):
                outage_probe.run(topo, KEYS["json"], True, result)

    def test_no_exemption_for_unknown_partial_or_unconfirmed_window(self):
        key, = KEYS["json"]
        for changes in (dict(unknown="reset"), dict(wait=1), dict(client=19), dict(positions=[]),
                        dict(reply_mono_ns=[300]), dict(wait=2), dict(wait=redis.ResponseError("bad WAIT")),
                        dict(replies=[b"OK", redis.exceptions.MovedError("8621 127.0.0.1:21002")],
                             outcomes=["success", "rejected"])):
            with self.subTest(changes=changes):
                result = fixture()
                result["batches"][-1].update(changes)
                with self.assertRaises(AssertionError):
                    verify_recovery([key], result)
        result = fixture()
        result["batches"][1]["wait"] = 0
        with self.assertRaises(AssertionError):
            verify_recovery([key], result)

    def test_recovered_value_must_match_the_position_cut_for_both_nodes(self):
        key, = KEYS["json"]
        for changes in ({key: 1}, {key: 3}, {control(key): 3}, {key: 3, control(key): 3},
                        {key + ".fields": ["_v", "stale"]}, {key + ".pttl": 10}, {control(key) + ".pttl": -2}, {"evicted_keys": 1}):
            for side in (0, 1):
                with self.subTest(changes=changes, side=side):
                    result = fixture(wait=False)
                    result["after"][side].update(changes)
                    with self.assertRaises(AssertionError):
                        verify_recovery([key], result)

    def test_unrelated_or_ambiguous_histories_and_confirmed_loss_are_fatal(self):
        for changes in (dict(master_replid2="other"), dict(second_repl_offset=40), dict(second_repl_offset=45),
                        dict(second_repl_offset=51), dict(second_repl_offset=61), dict(run_id="restarted"),
                        dict(node_id="other"), dict(master_repl_offset=39)):
            with self.subTest(changes=changes):
                result = fixture()
                result["native"]["after"][0].update(changes)
                with self.assertRaises(AssertionError):
                    verify_recovery(KEYS["json"], result)
        with self.assertRaises(AssertionError):
            verify_recovery(KEYS["json"], fixture(promoted=False))

    def test_unapplied_or_inconsistent_intermediate_writes_are_fatal(self):
        for change in (dict(master_repl_offset=40), dict(master_repl_offset=39), dict(master_replid="other"),
                       dict(run_id="p2"), dict(role="slave")):
            result = fixture()
            result["batches"][-1]["positions"][1].update(change)
            with self.assertRaises(AssertionError):
                verify_recovery(KEYS["json"], result)
        for module, change in (("bloom", {KEYS["bloom"][0]: [1, 3]}), ("bloom", {KEYS["bloom"][0]: []}),
                               ("bloom", {KEYS["bloom"][1]: 3}), ("bloom", {KEYS["bloom"][1]: 9}),
                               ("bitmap", {KEYS["bitmap"][0] + ".members": [1, 3]}),
                               ("bitmap", {KEYS["bitmap"][0] + ".members": [1, 2, 3]})):
            result = fixture(module, wait=False)
            result["after"][1].update(change)
            with self.assertRaises(AssertionError):
                verify_recovery(KEYS[module], result)

    def test_ends_with_a_complete_rejection_only_after_a_valid_window(self):
        result = fixture()
        row = result["batches"][-1]
        moved = redis.exceptions.MovedError("8621 127.0.0.1:21002")
        row.update(replies=[moved, moved], outcomes=["rejected", "rejected"])
        verify_recovery(KEYS["json"], result)
        self.assertEqual(result["native"]["rpo"]["lost_commands"], 0)
        result["batches"].pop(1)
        with self.assertRaises(AssertionError):
            verify_recovery(KEYS["json"], result)

    def test_capture_does_not_treat_info_or_partial_read_as_a_write_reply(self):
        info = dict(role="master", master_replid="a", run_id="p", master_repl_offset=10,
                    connected_slaves=1, slave0=dict(port=21002, offset=10))
        for results, expected in [
            ([4, info, b"OK", info, 2, info, 1, 4], [b"OK", 2]),
            ([4, info, b"OK", redis.ConnectionError("reset")], [b"OK"]),
            ([4, info, b"OK", info, 2, info, 1, redis.ConnectionError("reset")], [b"OK", 2]),
        ]:
            client = Mock()
            client.parse_response.side_effect = results
            row = issue(client, KEYS["json"], 2, True, native=True)
            self.assertEqual(row["replies"][:len(expected)], expected)
            self.assertEqual(len(row["reply_mono_ns"]), len(expected))
            wire = client.connection.pack_commands.call_args.args[0]
            self.assertEqual([c[0] for c in wire],
                             ["CLIENT ID", "INFO", "JSON.SET", "INFO", "INCR", "INFO", "WAIT", "CLIENT ID"])
            client.connection.send_packed_command.assert_called_once()
            if results[-1] == 4:
                self.assertEqual(row["wait"], 1)
                self.assertEqual(len(row["positions"]), 3)
                self.assertEqual(row["positions"][1].get("connected_slaves"), 1)
                self.assertEqual(row["positions"][1].get("slave0"), info["slave0"])
            else:
                self.assertIn("unknown", row)
                if len(expected) == 2:
                    self.assertEqual(row["wait"], 1)

    def test_sustained_rto_uses_different_origins_and_rejects_gaps_or_late_start(self):
        second = 10**9
        for recovery, expected in [("different_primary", 10), ("same_primary_and_history", 5)]:
            report = {}
            verify = Mock()
            with patch("ci.soak_full.outage_native.time.sleep"), patch(
                    "ci.soak_full.outage_native.time.monotonic_ns",
                    side_effect=[n * second for n in range(11, 42)]):
                outage_native.stable_window(report, recovery, dict(inject=second, resume=6 * second), verify)
            self.assertEqual(report["rto_ns"], expected * second)
            self.assertEqual(report["total_ns"], 10 * second)
            self.assertEqual(report["stable_ns"], 30 * second)
            self.assertEqual(verify.call_count, 31)
        for samples in ([31 * second + 1], [5 * second, 8 * second]):
            with patch("ci.soak_full.outage_native.time.sleep"), patch(
                    "ci.soak_full.outage_native.time.monotonic_ns", side_effect=samples):
                with self.assertRaises(AssertionError):
                    outage_native.stable_window({}, "different_primary", dict(inject=second), Mock())

    def test_loss_clock_splits_pre_fault_and_in_window_replies(self):
        result = fixture(wait=False, keep=1)
        # Capture the case where pre-fault writes and a later post-injection tail are both missing.
        result["native"]["clock"] = dict(inject=250, pause=251, down=260, resume=290, recovered=350)
        verify_recovery(KEYS["json"], result)
        rpo = result["native"]["rpo"]
        self.assertEqual(rpo["lost_commands"], 4)
        self.assertEqual(rpo["pre_loss_ns"], 50)
        self.assertEqual(rpo["window_lost_commands"], 2)
        self.assertEqual(rpo["first_lost_delta_ns"], -50)
        self.assertEqual(rpo["last_lost_delta_ns"], 51)

    def test_inconsistent_boundary_between_readback_and_identity_check(self):
        result = fixture()
        primary = result["after"][0]
        primary["replication"] = dict(primary["replication"], second_repl_offset=61)
        with self.assertRaises(AssertionError):
            verify_recovery(KEYS["json"], result)

    def test_keep_strict_discrepancies_even_if_the_peer_cannot_be_sampled(self):
        result = fixture()
        del result["native"]["after"]
        result["native"]["pair_error"] = "timeout"
        with self.assertRaisesRegex(AssertionError, "timeout"):
            verify_recovery(KEYS["json"], result)
        for sample in result["after"]:
            self.assertIn("JSON 2 < 3", sample["strict_errors"])

    def test_rpo_and_rto_failures_are_independent(self):
        valid = fixture()
        with patch.object(outage_probe, "measure_routes", side_effect=AssertionError("late")):
            with self.assertRaisesRegex(AssertionError, "late"):
                outage_probe.finish_native(None, None, KEYS["json"], valid, 0)
        self.assertIn("rpo", valid["native"])
        self.assertIn("rto_error", valid["native"])
        invalid = fixture()
        invalid["after"][1][KEYS["json"][0]] = 3
        with patch.object(outage_probe, "measure_routes") as routes:
            with self.assertRaisesRegex(AssertionError, "replay"):
                outage_probe.finish_native(None, None, KEYS["json"], invalid, 0)
        routes.assert_called_once()
        self.assertIn("rpo_error", invalid["native"])

    def test_terminal_redirect_without_promotion_does_not_explain_a_tail(self):
        result = fixture(promoted=False)
        moved = redis.exceptions.MovedError("8621 127.0.0.1:21002")
        result["batches"][-1].update(replies=[moved, moved], outcomes=["rejected", "rejected"])
        with self.assertRaises(AssertionError):
            verify_recovery(KEYS["json"], result)

    def test_no_tail_if_old_primary_saw_an_ack_past_the_cut_even_without_wait(self):
        for change in (dict(port=21002, offset=60), dict(port=21003, offset=10)):
            result = fixture(wait=False)
            result["batches"][-1]["replication"]["slave0"] = change
            with self.assertRaises(AssertionError):
                verify_recovery(KEYS["json"], result)

    def test_ack_in_any_sample_survives_a_later_replica_disconnect_or_full_rejection(self):
        moved = redis.exceptions.MovedError("8621 127.0.0.1:21002")
        for index in (0, 1):
            for rejected in (False, True):
                for ack in (dict(port=21002, offset=50), dict(port=21003, offset=10)):
                    with self.subTest(index=index, rejected=rejected, ack=ack):
                        result = fixture(wait=False)
                        row = result["batches"][-1]
                        row["positions"][index]["slave0"] = ack
                        row["positions"][-1].update(connected_slaves=0, slave0=None)
                        row["replication"].update(connected_slaves=0, slave0=None)
                        if rejected:
                            row.update(replies=[moved, moved], outcomes=["rejected", "rejected"])
                        with self.assertRaises(AssertionError):
                            verify_recovery(KEYS["json"], result)

    def test_demoted_node_after_full_redirect_does_not_report_old_history_acks(self):
        result = fixture(wait=False)
        row = result["batches"][-1]
        moved = redis.exceptions.MovedError("8621 127.0.0.1:21002")
        row.update(replies=[moved, moved], outcomes=["rejected", "rejected"])
        demoted = dict(role="slave", master_replid="new", run_id="p1", master_repl_offset=90)
        row["positions"][1:] = [demoted, demoted]
        row["replication"] = demoted
        verify_recovery(KEYS["json"], result)
        self.assertEqual(result["native"]["rpo"]["lost_commands"], 0)
