"""冻结策略在开盘时用研究时的 C++ 版本确定委托价格和买入预算。"""
from decimal import Decimal
import hashlib
from pathlib import Path
import re
import subprocess


def window_plan(intent, opening, available_cash, maximum_quantity, engine_directory=None):
    source = intent["source"]
    digest = source["backtest_engine"]["sha256"]
    if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
        raise ValueError("冻结策略的 C++ 回测程序指纹无效")
    binary = (Path(engine_directory)/digest/"cpp_backtest" if engine_directory else
              Path(__file__).resolve().parents[3]/"build"/"backtest"/"cpp_backtest")
    if hashlib.sha256(binary.read_bytes()).hexdigest() != digest:
        raise ValueError("开盘执行使用的 C++ 版本与冻结策略不符")
    rules = source["rules"]
    command = [str(binary), "--window-plan", "1", "--side", "buy" if intent["side"] == 0 else "sell",
               "--cash", format(Decimal(available_cash).scaleb(-4), "f"), "--quantity", str(maximum_quantity),
               "--open-units", str(opening), "--upper-units", str(intent["daily_limits"]["upper"]),
               "--lower-units", str(intent["daily_limits"]["lower"])]
    for key, flag in (("lot_size","lot"), ("price_tick","tick"), ("max_chase","max-chase"),
                      ("invest_fraction","invest-fraction"), ("minimum_fee","minimum-fee"),
                      ("commission","commission"), ("sell_tax","sell-tax"), ("transfer_fee","transfer-fee")):
        command.extend(["--"+flag, format(Decimal(str(rules[key])).normalize(), "f")])
    result = subprocess.run(command, check=True, capture_output=True, text=True, timeout=2)
    price, quantity, fee = map(int, result.stdout.split())
    return price, quantity, fee
