"""An ordinary successful sync must not touch Front Light."""

from pathlib import Path
import re
import unittest

import yaml


V1 = Path(__file__).resolve().parents[1] / "ultimatesensor-mini-v1"


class CloudSyncLightTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        config = yaml.load((V1 / "cloud.yaml").read_text(), Loader=yaml.BaseLoader)
        scripts = {s["id"]: s["then"] for s in config["script"]}
        cls.batch = scripts["cloud_send_batch"]
        cls.presence = scripts["cloud_send_presence_if_changed"]
        cls.post, = [a["http_request.post"] for a in cls.batch if "http_request.post" in a]
        cls.response = cls.post["on_response"]["then"]

    def test_both_profiles_share_the_same_ingest(self):
        for tier in ("basic", "complete"):
            with self.subTest(tier=tier):
                path = V1 / f"ultimatesensor-mini-{tier}-cloud.yaml"
                profile = yaml.load(path.read_text(), Loader=yaml.BaseLoader)
                self.assertEqual(profile["packages"]["cloud"], "cloud.yaml")
        self.assertIn({"script.execute": "cloud_send_batch"}, self.presence)
        self.assertTrue(self.post["url"].endswith("/devices/ingest"))

    def test_success_has_no_light_side_effect(self):
        # Even a repeated turn_on/off or a state publication can be visible to HA.
        # Require zero light commands, independently of the previous light state.
        self.assertIn("id(cloud_last_sync_success) = true;", self.response[0]["lambda"])
        self.assertIn("id(cloud_sync_failures) = 0;", self.response[0]["lambda"])
        for path, actions in (("ingest response", self.response), ("presence", self.presence)):
            with self.subTest(path=path):
                command = re.search(r"rgb_front_led|light\.\w+|flash_length|publish_state", str(actions))
                self.assertIsNone(command, f"Unexpected light action in {path}: {command}")

    def test_error_tracking_and_requested_update_remain(self):
        error = self.post["on_error"]["then"][0]["lambda"]
        self.assertIn("id(cloud_last_sync_success) = false;", error)
        self.assertIn("id(cloud_sync_failures)++;", error)
        self.assertIn('root["do_update"].is<bool>()', self.response[0]["lambda"])
        ota, = [
            a["if"]["then"] for a in self.response
            if "if" in a and a["if"]["condition"].get("lambda") == "return id(cloud_do_update_requested);"
        ]
        self.assertEqual([key for a in ota for key in a if key.startswith("update.")],
                         ["update.check", "update.perform"])
