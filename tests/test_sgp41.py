"""Keep both Mini generations' SGP41 outputs connected to Cloud and the SCD41."""

from pathlib import Path
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[1]


def load(path):
    return yaml.load(path.read_text(), Loader=yaml.BaseLoader)


class SGP41Tests(unittest.TestCase):
    def test_index_ids_cloud_payload_and_compensation(self):
        for generation, filename, scd_id, interval in (
            (1, "ultimatesensor-mini-common.yaml", "my_scd41", "120s"),
            (2, "base.yaml", "scd41", "60s"),
        ):
            with self.subTest(generation=generation):
                folder = ROOT / f"ultimatesensor-mini-v{generation}"
                sensors = load(folder / filename)["sensor"]
                sgp, = [s for s in sensors if s.get("platform") == "sgp4x"]
                scd, = [s for s in sensors if s.get("id") == scd_id]
                self.assertNotIn("voc", sgp)
                self.assertNotIn("nox", sgp)
                self.assertEqual(sgp["update_interval"], interval)
                for source in ("humidity", "temperature"):
                    sensor_id = scd[source]["id"]
                    self.assertEqual(sensor_id, f"scd41_{source}")
                    self.assertEqual(sgp["compensation"][f"{source}_source"], sensor_id)

                scripts = load(folder / "cloud.yaml")["script"]
                batch, = [s for s in scripts if s["id"] == "cloud_send_batch"]
                post, = [a["http_request.post"] for a in batch["then"] if "http_request.post" in a]
                self.assertTrue(post["url"].endswith("/devices/ingest"))
                for key, name in (("voc_index", "VOC Index"), ("nox_index", "NOx Index")):
                    with self.subTest(index=key):
                        self.assertIn(key, sgp)
                        self.assertEqual(sgp[key].get("id"), key)
                        self.assertEqual(sgp[key]["name"], name)
                        self.assertIn(f"id({key}).has_state()", post["json"])
                        self.assertIn(f'root["{key}"] = id({key}).state;', post["json"])
