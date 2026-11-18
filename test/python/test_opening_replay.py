"""走正式 cpp_trader 二进制，验证撤单中继续成交的整条链路。"""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
BINARY = os.environ.get("QUANT_CPP_SERVICE_BINARY")


@unittest.skipUnless(BINARY, "requires built C++ service")
class OpeningReplayTests(unittest.TestCase):
    def test_half_hour_fixed_limit_and_fill_during_deadline_cancel(self):
        result = subprocess.run([
            sys.executable, "-B", str(ROOT / "backtest/tools/replay_opening.py"),
            "--binary", BINARY, "--scenario",
            str(ROOT / "backtest/examples/opening_replay/window_partial.json"),
        ],capture_output=True,text=True,timeout=25)
        self.assertEqual(result.returncode,0,result.stderr)
        replay=json.loads(result.stdout)
        steps={step['at_ms']:step for step in replay['timeline']}
        self.assertEqual(steps[0]['actions'],[{'submit':[1,0,1000,201000]}])
        self.assertFalse(steps[5000]['actions'])
        self.assertFalse(steps[60000]['actions'])
        self.assertEqual(steps[1800000]['actions'],[{'cancel':1}])
        final=steps[1800200]
        self.assertEqual(final['status'],'done')
        self.assertEqual(final['account']['position'],700)
        self.assertEqual(final['account']['cash'],159740000)
        self.assertEqual(final['account']['reserved_cash'],0)
        self.assertEqual(final['account']['active_orders'],0)
        self.assertEqual(len(replay['orders']),1)

    def test_frozen_strategy_uses_native_budget_before_service_submission(self):
        engine = ROOT / "build/backtest/cpp_backtest"
        if not engine.is_file():
            self.skipTest("requires built cpp_backtest")
        scenario = json.loads((ROOT/"backtest/examples/opening_replay/window_partial.json").read_text())
        scenario["intent"]["source"] = {
            "backtest_engine": {"name": "cpp_backtest", "sha256": hashlib.sha256(engine.read_bytes()).hexdigest()},
            "rules": dict(lot_size=100, price_tick="0.01", max_chase="0.005", invest_fraction="0.55",
                          minimum_fee="5", commission="0.0003", sell_tax="0.0005", transfer_fee="0.00001"),
        }
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"scenario.json"
            path.write_text(json.dumps(scenario))
            replay = subprocess.run([sys.executable, "-B", str(ROOT/"backtest/tools/replay_opening.py"),
                                    "--binary", BINARY, "--scenario", str(path)], capture_output=True, text=True, timeout=25)
        self.assertEqual(replay.returncode, 0, replay.stderr)
        steps = json.loads(replay.stdout)["timeline"]
        self.assertEqual(steps[0]["actions"], [{"submit": [1, 0, 800, 201000]}])
        self.assertEqual(steps[-1]["account"]["position"], 700)
        self.assertEqual(steps[-1]["account"]["reserved_cash"], 0)

    def test_fill_during_cancel_and_repeatable_account(self):
        command = [
            sys.executable, "-B", str(ROOT / "backtest/tools/replay_opening.py"),
            "--binary", BINARY, "--scenario",
            str(ROOT / "backtest/examples/opening_replay/cancel_partial.json"),
        ]

        def run(*args, check=True):
            result = subprocess.run(
                [*command, *args], capture_output=True, text=True, timeout=25,
            )
            if check:
                self.assertEqual(result.returncode, 0, result.stderr)
            return result

        baseline = run().stdout
        result = json.loads(baseline)
        steps = {step["at_ms"]: step for step in result["timeline"]}
        self.assertEqual(steps[0]["actions"], [{"submit": [1, 0, 1000, 200000]}])
        self.assertEqual(steps[1000]["account"]["position"], 600)
        self.assertEqual(steps[5000]["actions"], [{"cancel": 1}])
        self.assertEqual(steps[5100]["account"]["position"], 700)
        self.assertEqual(steps[5100]["actions"], [])
        self.assertEqual(steps[5200]["actions"], [])
        self.assertEqual(steps[5300]["actions"], [{"submit": [2, 0, 300, 200300]}])
        self.assertEqual(steps[6100]["account"], dict(
            execution_id=42, cash=99810000, reserved_cash=0, position=1000,
            available_position=0, reserved_position=0, committed_sequence=6,
            highest_order_id=2, active_orders=0,
        ))
        self.assertEqual(
            [(order["filled_quantity"], order["fee"], order["done"]) for order in result["orders"]],
            [(700, 50000, 1), (300, 50000, 1)],
        )
        with tempfile.TemporaryDirectory() as directory:
            expected = Path(directory) / "expected.json"
            expected.write_text(baseline, encoding="utf-8")
            self.assertEqual(run("--expect", str(expected)).stdout, baseline)
            steps[5100]["actions"] = [{"submit": [2, 0, 400, 200300]}]
            expected.write_text(json.dumps(result), encoding="utf-8")
            failed = run("--expect", str(expected), check=False)
            self.assertEqual(failed.returncode, 1)
            self.assertIn("5100 毫秒", failed.stderr)
