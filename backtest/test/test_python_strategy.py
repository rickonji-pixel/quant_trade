"""Exercise the real Python worker, socket and C++ account together."""
import csv
from decimal import Decimal
import json
from pathlib import Path
import subprocess
import sys
import tempfile


binary, lab, launcher = map(Path, sys.argv[1:4])
sys.path.insert(0, str(lab))
from core import backtest, fixtures
from core.parameters import behaviour


SOURCE = '''from decimal import Decimal
calls = 0

def decide(history, holding, params):
    global calls
    calls += 1
    assert history[-1]["date"] == params["days"][calls - 1]
    assert len(history) == calls + 1
    if calls == 1:
        assert holding["quantity"] == 0
        return {"action": "buy", "reason": "first batch"}
    if calls == 2:
        assert holding["quantity"] == holding["available_quantity"] == 200
        assert holding["has_position"] and Decimal(holding["available_cash"]) > 5000
        return {"action": "buy", "reason": "add after partial fill"}
    if calls == 3:
        return {"action": "sell", "reason": "reduce risk"}
    return {"action": "hold", "reason": "maintain position"}
'''


def csv_rows(path):
    with path.open() as file:
        return list(csv.DictReader(file))


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    bundle = fixtures.bundle()
    bundle["execution_minutes"] = dict(
        source="synthetic socket regression",
        price_type="raw",
        volume_unit="share",
        auction_excluded=True,
        bars=[dict(date=b["date"], start="09:30:00", end="09:31:00", volume=20000,
                   **{k: b[k] for k in ("open", "high", "low", "close")}) for b in bundle["bars"]],
    )
    scope = {**fixtures.scope(bundle), "start": bundle["calendar"][1]}
    rules = {**fixtures.rules(), "model": "opening_book_v3", "invest_fraction": "1",
             "max_chase": "0.005", "minute_participation": "0.01", "retry_seconds": 5, "execution_seconds": 60}
    params = {"days": bundle["calendar"][1:]}
    namespace = {}
    exec(SOURCE, namespace)
    expected = backtest.run(bundle, scope, rules, namespace["decide"], params)
    backtest.validate_result(expected, bundle, scope, rules)
    assert behaviour(expected)["trade_count"] == 3
    bundle_path, config_path, source_path = (root / name for name in ("bundle.json", "config.json", "strategy.py"))
    bundle_path.write_text(json.dumps(bundle))
    config_path.write_text(json.dumps(dict(scope=scope, rules=rules, params=params)))
    source_path.write_text(SOURCE)
    command = [sys.executable, "-B", str(launcher), "--lab-repo", str(lab), "--binary", str(binary),
               "--bundle", str(bundle_path), "--config", str(config_path), "--strategy", str(source_path)]
    output = root / "result"
    result = subprocess.run([*command, "--output", str(output)], capture_output=True, text=True, timeout=45)
    assert result.returncode == 0, result.stderr
    trace = json.loads((output / "python_decisions.json").read_text())["decisions"]
    assert [r["order_side"] for r in trace] == ["buy", "buy", "sell", "hold", "hold"], trace
    daily = csv_rows(output / "daily.csv")
    assert len(daily) == len(expected["daily"])
    for actual, row in zip(daily, expected["daily"]):
        assert all(Decimal(actual[key]) == Decimal(row[key]) for key in ("cash", "equity", "receivable"))
        assert int(actual["quantity_HAND"]) == row["quantity"]
    orders = csv_rows(output / "orders.csv")
    assert [row["status"] for row in orders] == [row["status"] for row in expected["orders"]]
    fills = csv_rows(output / "fills.csv")
    assert len(fills) == len(expected["fills"])
    for actual, row in zip(fills, expected["fills"]):
        assert int(actual["quantity"]) == row["quantity"]
        assert all(Decimal(actual[key]) == Decimal(row[key]) for key in ("price", "fee"))
    source_path.write_text('def decide(h, a, p): return {"action": "invalid", "reason": "failure test"}\n')
    failed = root / "failed"
    result = subprocess.run([*command, "--output", str(failed)], capture_output=True, text=True, timeout=30)
    assert result.returncode != 0 and not failed.exists(), result.stdout
    assert "动作只能是" in result.stderr, result.stderr
    print("Python socket: prewarm, add after partial fill, sell, hold, and invalid response verified")
