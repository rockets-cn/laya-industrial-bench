"""verified 模式 queued-ack 不得冒充物理推完的单元回归.

不连 broker、不动真实设备: 只驱动 SortGateway 状态机, 分别注入最终 ok-ack
和 motion ready/done, 验证幂等结算、父 job 进度与取消清理.
"""
import os
import tempfile
import threading
import time
import unittest

from sort_mqtt import SortGateway


class VerifiedPhysicalDoneTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR"))
        self.gw = SortGateway({
            "ledger_path": os.path.join(self.tmp.name, "unused.jsonl"),
            "dispatch_mode": "verified",
            "verified_timeout_s": 90.0,
            "verified_physical_timeout_s": 15.0,
            "idle_stop_after_job_s": 10.0,
            "stop_conveyor_after_batch": False,
        })
        self.gw._publish = lambda *args, **kwargs: None
        self.gw.dev_state["conveyor"] = "running"
        self.conveyor_commands = []
        def conveyor(job, action, required=True):
            self.conveyor_commands.append((job.get("job_id"), action))
            return True, "test"
        self.gw._conveyor_cmd = conveyor
        self.gw._divert_cmd = lambda job, yard, action: (True, "FIFO queued", "queued")

    def tearDown(self):
        self.gw._stop.set()
        self.tmp.cleanup()

    def start_parent(self, qty=2):
        parent = self.gw.enqueue_job(
            [{"yard": 2, "material": "ultrasonic_sensor", "qty": qty}],
            source="test-verified")
        self.assertIsNotNone(parent)
        self.gw._run_job(parent)
        self.assertEqual(parent["outcome"], "pending")
        return parent

    def queue_one(self, parent):
        route = self.gw._demand_route("ultrasonic_sensor", consume=True)
        self.assertIsNotNone(route)
        yard, parent_id = route
        self.assertEqual(parent_id, parent["job_id"])
        child = self.gw.enqueue_job(
            [{"yard": yard, "material": "ultrasonic_sensor", "qty": 1}],
            source="vision", path="VISION")
        child["parent_job_id"] = parent_id
        accepted_before = self.gw.verified_jobs[parent_id]["accepted"]
        accepted_at = time.time()
        self.gw._run_job(child)
        self.assertEqual(child["outcome"], "pending_physical")
        self.assertIn(child["job_id"], self.gw.physical_jobs)
        self.assertEqual(self.gw.verified_jobs[parent_id]["accepted"],
                         accepted_before + 1)
        self.assertAlmostEqual(self.gw.verified_jobs[parent_id]["deadline"],
                               accepted_at + self.gw.cfg["verified_physical_timeout_s"],
                               delta=1.0)
        return child

    def test_queued_waits_for_final_ack_and_motion(self):
        parent = self.start_parent(qty=2)
        parent_id = parent["job_id"]

        child1 = self.queue_one(parent)
        vj = self.gw.verified_jobs[parent_id]
        self.assertEqual((vj["pushed"], vj["remaining"]), (0, 2))
        self.assertIsNone(self.gw._idle_stop_at)
        self.assertFalse(any(r["job_id"] == child1["job_id"]
                             for r in self.gw.job_history))

        self.gw._set_ack("sorter", "sorter2", child1["job_id"],
                         {"result": "ok", "note": "physical done"})
        self.assertEqual((vj["pushed"], vj["remaining"]), (1, 1))
        self.assertNotIn(child1["job_id"], self.gw.physical_jobs)
        self.assertIsNone(self.gw._idle_stop_at)

        child2 = self.queue_one(parent)
        self.gw._on_motion({"sorter": 2, "state": "ready", "via": "done",
                            "job_id": child2["job_id"]})
        self.assertNotIn(parent_id, self.gw.verified_jobs)
        self.assertEqual(parent["outcome"], "done")
        self.assertEqual((parent["pushed"], parent["remaining"]), (2, 0))
        self.assertIsNotNone(self.gw._idle_stop_at)

        # 固件先 motion 后 ok / 或网络重投, 都只能结算一次。
        done_before = self.gw.stats.batches["done"]
        history_before = len(self.gw.job_history)
        self.gw._set_ack("sorter", "sorter2", child2["job_id"],
                         {"result": "ok", "note": "duplicate"})
        self.gw._on_motion({"sorter": 2, "state": "ready", "via": "done",
                            "job_id": child2["job_id"]})
        self.assertEqual(self.gw.stats.batches["done"], done_before)
        self.assertEqual(len(self.gw.job_history), history_before)

    def test_timeout_distinguishes_physical_wait_from_vision_miss(self):
        parent = self.start_parent(qty=1)
        self.queue_one(parent)
        vj = self.gw.verified_jobs[parent["job_id"]]
        self.assertEqual((vj["accepted"], vj["pushed"]), (1, 0))
        vj["deadline"] = time.time() - 1
        thread = threading.Thread(target=self.gw.verified_loop, daemon=True)
        thread.start()
        deadline = time.time() + 3
        while self.gw.fault is None and time.time() < deadline:
            time.sleep(0.02)
        self.gw._stop.set()
        thread.join(timeout=2)
        self.assertIsNotNone(self.gw.fault)
        self.assertEqual(self.gw.fault["device"], "sorter")
        self.assertIn("物理执行超时", self.gw.fault["error"])
        self.assertIn("已被相机确认并入设备 FIFO", self.gw.fault["error"])
        self.assertNotIn("未被相机确认", self.gw.fault["error"])
        self.assertEqual(self.conveyor_commands[-1],
                         (parent["job_id"], "reset"))

    def test_pending_sibling_keeps_physical_timeout_after_partial_done(self):
        parent = self.start_parent(qty=2)
        child1 = self.queue_one(parent)
        self.queue_one(parent)
        self.gw._set_ack("sorter", "sorter2", child1["job_id"],
                         {"result": "ok", "note": "first done"})
        vj = self.gw.verified_jobs[parent["job_id"]]
        self.assertEqual((vj["accepted"], vj["pushed"], vj["remaining"]),
                         (2, 1, 1))
        self.assertAlmostEqual(vj["deadline"],
                               time.time() + self.gw.cfg["verified_physical_timeout_s"],
                               delta=1.0)

    def test_vision_timeout_pauses_without_device_reset(self):
        parent = self.start_parent(qty=1)
        self.gw.verified_jobs[parent["job_id"]]["deadline"] = time.time() - 1
        thread = threading.Thread(target=self.gw.verified_loop, daemon=True)
        thread.start()
        deadline = time.time() + 3
        while self.gw.fault is None and time.time() < deadline:
            time.sleep(0.02)
        self.gw._stop.set()
        thread.join(timeout=2)
        self.assertIsNotNone(self.gw.fault)
        self.assertEqual(self.gw.fault["device"], "vision")
        self.assertEqual(self.conveyor_commands[-1],
                         (parent["job_id"], "pause"))
        self.assertNotIn((parent["job_id"], "reset"), self.conveyor_commands)

    def test_cancel_drops_pending_physical_child(self):
        parent = self.start_parent(qty=1)
        child = self.queue_one(parent)
        self.assertTrue(self.gw.cancel_job(parent["job_id"]))
        self.assertNotIn(child["job_id"], self.gw.physical_jobs)
        self.assertEqual(self.conveyor_commands[-1],
                         (parent["job_id"], "reset"))
        self.gw._set_ack("sorter", "sorter2", child["job_id"],
                         {"result": "ok", "note": "late physical done"})
        self.assertEqual(parent["outcome"], "cancelled")
        self.assertEqual(parent["pushed"], 0)
        self.assertFalse(any(r["job_id"] == child["job_id"]
                             for r in self.gw.job_history))


if __name__ == "__main__":
    unittest.main(verbosity=2)
