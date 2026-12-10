"""Run these offline incident-report controls through intake_monitor_test.py."""
import json
from pathlib import Path
import sqlite3
import tempfile
import unittest
from unittest.mock import patch
from uuid import uuid4

import intake_incident as incident


class IncidentTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.state = Path(scratch.name) / "monitor"
        self.state.mkdir()
        self.db = self.state / "observations.sqlite3"
        self.at = incident.parse_time("2026-12-08T19:23:00.125Z")
        self.journal = patch.object(incident.intake_journal, "terminal_summary",
                                    return_value={"status": "journal_unavailable"}).start()
        self.addCleanup(patch.stopall)

    def test_window_and_gaps_preserve_only_safe_evidence(self):
        private = "fixture-private-variable"
        run, req, boot = map(str, (uuid4(), uuid4(), uuid4()))
        conn = sqlite3.connect(self.db)
        conn.executescript("CREATE TABLE events(id INTEGER PRIMARY KEY,ts,kind,run,data); CREATE TABLE campaign(start,end,config);")
        conn.execute("INSERT INTO campaign VALUES(?,?,?)", (self.at - 5000, self.at + 5000, json.dumps({"sample_seconds": 30})))

        def insert(offset, kind, data, burst=None):
            conn.execute("INSERT INTO events(ts,kind,run,data) VALUES(?,?,?,?)", (self.at + offset, kind, burst, json.dumps(data)))

        for ts in (-1000, -180, -10, 200, 1900):
            insert(ts, "sample", {"phase": "idle", "process_sample_stable": True, "process": {"rss_bytes": 32, "boot_id": boot},
                                  "health": {"http_status": 200, "status": "available", "git_sha": private},
                                  "host": {"mem_available_bytes": 123}, "service": {"restarts": 3}, "cgroup": {"oom_kill": 1},
                                  "private": private})
        insert(-610, "start", {"concurrency": 1, "source": "manual"}, run)
        insert(-570, "dispatch", {"concurrency": 1}, run)
        insert(-565, "finish", {"lanes": [{"lane": 0, "scenario": "fresh", "request_id": req,
                                           "failure": "PrivateText", "error_code": private, "ok": False}], "status": "failed"}, run)
        conn.commit()
        conn.close()
        before = self.db.read_bytes()
        result = incident.report(self.state, self.at, 10)
        self.assertEqual(result["incident_utc"], "2026-12-08T19:23:00.125000Z")
        obs = result["monitor"]
        self.assertEqual(obs["coverage"]["samples_in_window"], 3)
        self.assertEqual(obs["coverage"]["latest_sample_offset_seconds"], 1900)
        self.assertEqual(obs["sample_at_or_before_incident"]["offset_seconds"], -10)
        self.assertEqual(obs["sample_after_incident"]["offset_seconds"], 200)
        self.assertEqual([s["offset_seconds"] for s in obs["samples"]], [-180, -10, 200])
        self.assertEqual(obs["samples"][0]["host"]["mem_available_bytes"], 123)
        self.assertEqual(obs["samples"][0]["service"]["restarts"], 3)
        self.assertEqual(obs["samples"][0]["cgroup"]["oom_kill"], 1)
        self.assertTrue(obs["coverage"]["gaps_over_two_intervals"])
        self.assertEqual(obs["related_burst_events"][0]["run"], run)
        self.assertEqual(obs["related_burst_events"][-1]["lanes"][0]["request_id"], req)
        self.assertEqual(obs["related_burst_events"][-1]["lanes"][0]["failure"], "unclassified")
        self.assertNotIn(private, json.dumps(result))
        self.assertNotIn("PrivateText", json.dumps(result))
        self.assertEqual(self.db.read_bytes(), before)
        self.assertEqual(list(self.state.iterdir()), [self.db])
        self.journal.assert_called_once_with(int(self.at - 600), int(self.at + 600), unit="ai-ubq-fi.service")

    def test_continuous_campaign_checks_only_elapsed_coverage(self):
        conn = sqlite3.connect(self.db)
        conn.executescript("CREATE TABLE events(id INTEGER PRIMARY KEY,ts,kind,run,data); CREATE TABLE campaign(start,end,config);")
        conn.execute("INSERT INTO campaign VALUES(?,NULL,?)", (self.at - 40, json.dumps(
            {"sample_seconds": 30, "unit": "fixture.service", "port": 7200})))
        conn.commit()
        conn.close()
        with patch.object(incident.time, "time", return_value=self.at + 1):
            with patch.object(incident.intake_phone, "gateway_records", return_value={"status": "no_request_ids"}) as matches:
                result = incident.report(self.state, self.at, 10, str(uuid4()), self.state)
                matches.assert_called_once_with([], int(self.at) - 300, int(self.at) + 300, unit="fixture.service")
            prior = incident.report(self.state, self.at - 4000, 10)
        self.assertEqual(result["gateway_unit"], "fixture.service")
        self.assertEqual(result["phone"]["http"]["status"], "missing_database")
        self.assertEqual(result["phone"]["http_loopback_port"], 7200)
        self.assertEqual(prior["gateway_unit"], "fixture.service")
        self.assertEqual(prior["target_source"], "nearest_campaign_unconfirmed")
        self.assertEqual([c.kwargs["unit"] for c in self.journal.call_args_list], ["fixture.service", "fixture.service"])
        self.assertTrue(result["window_extends_into_future"])
        self.assertTrue(result["monitor"]["coverage"]["campaign_at_incident"])
        coverage = result["monitor"]["coverage"]
        self.assertEqual(coverage["gap_check_start_utc"], incident.timestamp(self.at - 40))
        self.assertEqual(coverage["gap_check_end_utc"], incident.timestamp(self.at + 1))
        self.assertEqual(coverage["gaps_over_two_intervals"], [])
        self.assertFalse(prior["window_extends_into_future"])
        self.assertFalse(prior["monitor"]["coverage"]["campaign_at_incident"])
        self.assertIsNone(prior["monitor"]["coverage"]["gaps_over_two_intervals"])

    def test_missing_sources_and_capped_optional_phone_window(self):
        home = self.state / "absent-codex-home"
        with patch.object(incident.intake_phone.subprocess, "run") as command:
            result = incident.report(self.state, self.at, 10, str(uuid4()), home)
            command.assert_not_called()
        self.assertEqual(result["monitor"]["status"], "missing_database")
        self.assertEqual(result["target_source"], "production_default")
        self.assertEqual(result["phone"]["window_start_utc"], incident.timestamp(int(self.at) - 300))
        self.assertEqual(result["phone"]["turns"]["status"], "missing_database")
        self.assertEqual(result["phone"]["gateway"]["status"], "no_request_ids")
        self.assertEqual(list(self.state.iterdir()), [])
        sqlite3.connect(self.db).close()
        self.assertEqual(incident.report(self.state, self.at, 1)["monitor"]["status"], "unsupported_schema")
