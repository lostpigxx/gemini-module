"""C2 regressions. All writes in the single-writer probe target one generation."""

import json
import unittest
from unittest.mock import Mock, patch

import redis

from .cluster_topology import ClusterTopology
from .config import preset_config
from .outage_probe import KEYS, check, control, issue, verify_recovery
from .shadow.model import OpJournal, ShadowModel, digest_obj, make_json_doc
from .workload.json_wl import step_json


class OutageRegressionTests(unittest.TestCase):
    def test_mutation_never_adopts_rolled_back_or_partial_json(self):
        key = "json:gold:0"
        expected = make_json_doc(key, 6)
        for action in (3, 4):
            for bad, error in [(make_json_doc(key, 5), "Stale"),
                               (dict(expected, price=expected["price"] + 1), "digest"),
                               (None, "disappeared")]:
                with self.subTest(action=action, error=error):
                    shadow = ShadowModel()
                    shadow.put(key, "json", "gold", 6, digest=digest_obj(expected))
                    before = shadow.get(key)
                    rng = Mock()
                    rng.random.return_value = 0.9
                    rng.randrange.side_effect = [0, action]
                    rng.randint.return_value = 1
                    client = Mock()
                    client.execute_command.return_value = json.dumps([bad]).encode() if bad else None
                    with self.assertRaisesRegex(AssertionError, error):
                        step_json(client, preset_config("smoke"), shadow, OpJournal(), rng, 0, 4)
                    client.execute_command.assert_called_once_with("JSON.GET", key, "$")
                    client.pipeline.assert_not_called()
                    self.assertEqual(shadow.get(key), before)

    def test_wait_reply_survives_trailing_disconnect(self):
        client = Mock()
        client.parse_response.side_effect = [17, b"OK", 2, {"role": "master"}, 1, redis.ConnectionError("reset")]
        row = issue(client, KEYS["json"], 2, True)
        self.assertEqual(row.get("wait"), 1)
        self.assertEqual(row["client"], 17)
        self.assertIn("unknown", row)
        self.assertEqual(row["outcomes"], ["success", "success"])
        client.connection.send_packed_command.assert_called_once()

    def test_bitmap_substitution_with_identical_cardinality(self):
        key, = KEYS["bitmap"]
        rows = [dict(seq=i, replies=[1, i]) for i in range(1, 4)]
        recovered = {key: 3, control(key): 3, key + ".members": [1, 3, 4]}
        self.assertTrue(check([key], rows, recovered))

    def test_duplicate_increment_is_not_a_pass(self):
        cms = KEYS["bloom"][1]
        rows = [dict(seq=i, replies=[[i * 3], i]) for i in range(1, 4)]
        self.assertTrue(check([cms], rows, {cms: 12, control(cms): 3}))
        self.assertTrue(check([cms], rows, {cms: 9, control(cms): 4}))

    def test_observed_outage_requires_replica_recovery(self):
        topo = Mock()
        topo.shards = [Mock(), Mock(), Mock()]
        observer = topo.shards[2].primary.connect.return_value
        observer.execute_command.return_value = "cluster_state:fail"
        topo.wait_converged.return_value = False
        with patch("ci.soak_full.cluster_topology.os.kill"), patch("ci.soak_full.cluster_topology.time.sleep"):
            with self.assertRaisesRegex(AssertionError, "converge"):
                ClusterTopology.outage_shard(topo, 1)

    def test_reply_sequence_not_derived_from_last_observation(self):
        cms = KEYS["bloom"][1]
        rows = [dict(seq=1, replies=[[3], 1]), dict(seq=2, replies=[[9], 3])]
        errors = check([cms], rows, {cms: 9, control(cms): 3})
        self.assertTrue(any(e.startswith("INCR ") for e in errors))
        self.assertTrue(any("CMS.INCRBY" in e for e in errors))

    def json_recovery(self, version, *, promoted=True):
        keys = KEYS["json"]
        info = dict(role="master", master_replid="a", connected_slaves=1, slave0=dict(port=20002))
        rows = []
        client = Mock()
        for seq in range(1, 4):
            client.parse_response.side_effect = [17, b"OK", seq, info, int(seq < 3), 17]
            rows.append(issue(client, keys, seq, True))
        ports = [20001, 20002]
        before = [dict(port=p, replication=dict(master_replid="a")) for p in ports]
        if promoted:
            ports.reverse()
        after = [{"port": p, "replication": {"role": role, "master_replid": "b" if promoted else "a"},
                  keys[0]: version, control(keys[0]): version}
                 for p, role in zip(ports, ("master", "slave"))]
        return dict(batches=rows, wait=True, no_promotion=False, before=before, after=after)

    def test_wait_zero_can_survive_or_roll_back_but_never_counts_as_ack(self):
        retained = self.json_recovery(3, promoted=False)
        verify_recovery(KEYS["json"], retained)
        self.assertEqual(retained["recovery"], "same_primary_and_history")
        self.assertEqual(retained["wait_prefix"], 2)
        for version in (1, 2):
            result = self.json_recovery(version)
            with self.assertRaisesRegex(AssertionError, "JSON"):
                verify_recovery(KEYS["json"], result)
            self.assertEqual(result["recovery"], "different_primary")
            self.assertEqual(result["batches"][-1]["confirmation"], "wait_zero")
            self.assertEqual(result["wait_prefix"], 2)
            for observed in result["after"]:
                self.assertTrue(observed["strict_errors"])
                self.assertEqual(bool(observed["wait_prefix_errors"]), version < 2)

    def test_wait_cannot_confirm_another_connection_or_another_replica(self):
        other = dict(role="master", master_replid="a", connected_slaves=1, slave0=dict(port=20003))
        for field, value in (("client", 18), ("replication", other)):
            with self.subTest(field=field):
                result = self.json_recovery(3)
                result["batches"][1][field] = value
                with self.assertRaisesRegex(AssertionError, "no verified"):
                    verify_recovery(KEYS["json"], result)
                self.assertEqual(result["wait_prefix"], 1)

    def test_unknown_command_never_erases_a_known_prefix_or_counts_as_a_pass(self):
        for suffix, reason in [([], "incomplete"), ([3, {}, 1], "incomplete_after_wait")]:
            with self.subTest(reason=reason):
                result = self.json_recovery(2)
                client = Mock()
                client.parse_response.side_effect = [17, b"OK", *suffix, redis.ConnectionError()]
                row = issue(client, KEYS["json"], 3, True)
                result["batches"][-1] = row
                with self.assertRaisesRegex(AssertionError, "inconclusive"):
                    verify_recovery(KEYS["json"], result)
                self.assertEqual(row["confirmation"], reason)
                self.assertEqual(result["wait_prefix"], 2)
                for observed in result["after"]:
                    self.assertIn("JSON 2 < 3", observed["strict_errors"])
                    self.assertEqual(observed["wait_prefix_errors"], [])

    def test_positive_bloom_is_checked_without_calling_it_an_insertion(self):
        bf = KEYS["bloom"][0]
        rows = [dict(seq=1, replies=[1, 1]), dict(seq=2, replies=[0, 2])]
        data = {bf: [2], control(bf): 2}
        self.assertEqual(check([bf], rows, data, through=1), [])
        self.assertEqual(check([bf], rows, data), ["BF missing items [2]"])

    def test_election_back_to_original_port_is_not_a_no_promotion_control(self):
        result = self.json_recovery(3, promoted=False)
        result["no_promotion"] = True
        for data in result["after"]:
            data["replication"]["master_replid"] = "c"
        with self.assertRaisesRegex(AssertionError, "control"):
            verify_recovery(KEYS["json"], result)
