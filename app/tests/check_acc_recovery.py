#!/usr/bin/env python3
"""Check app.log from an ACC test with TF, camera, AP, STA and BT enabled.

Pass files oldest first. A successful mem write is a suspend request that
returned successfully. Only a current measurement confirms PMC standby.
"""
import argparse
import re
import sys
from collections import Counter


def check(lines):
    pending = {}
    current = None
    last_off = 0
    total = failed = 0
    retries = Counter()

    def incomplete():
        for r, item in pending.items():
            print(f"round={r} line={item['line']} missing recovery done")
        return len(pending)

    for number, line in enumerate(lines, 1):
        if current in pending and "create createGpsThread Thread success" in line:
            pending[current]["GPS thread"] = True
        if "[acc] " not in line:
            continue
        msg = line.split("[acc] ", 1)[1]
        fields = dict(re.findall(r"(\w+)=(-?\d+)", msg))
        r = int(fields.get("round", current or 0))
        if msg.startswith("OFF round="):
            if r <= last_off:
                failed += incomplete()
                pending.clear()
                current = None
                print(f"line={number} round counter restarted, check for reboot or overlapping files")
            last_off = r
        if msg.startswith("mem write end") and fields.get("ret") == "0":
            # A wake while ACC is still off may go back to sleep in this round.
            current = r
            if r not in pending:
                total += 1
            pending[r] = {"line": number}
            continue
        if r not in pending:
            continue
        item = pending[r]
        for name in ("SDC1", "AP/STA", "gocsdk"):
            if msg.startswith(name + " retry"):
                retries[name] += 1
        if msg.startswith(("SDC1 rebind", "SDC1 retry")):
            item["SDC1"] = fields.get("ret") == "0"
        elif msg.startswith("wlan0="):
            for key in ("wlan0", "wlan1"):
                item[key] = fields.get(key) == "1"
        elif msg.startswith("AP="):
            for key in ("AP", "STA", "gocsdk"):
                item[key] = fields.get(key) == "1"
        elif msg.startswith("resume ZLink ret="):
            item["ZLink"] = fields.get("ret") == "0"
        elif msg.startswith("BT serial "):
            item["BT"] = msg.startswith("BT serial ready")
        elif msg.startswith("recovery done"):
            item["record"] = (fields.get("recorder") not in (None, "0")
                              and fields.get("record_pending") == "0")
            keys = ("SDC1", "wlan0", "wlan1", "AP", "STA", "gocsdk",
                    "ZLink", "BT", "GPS thread", "record")
            issues = [key for key in keys if not item.get(key)]
            if issues:
                failed += 1
                print(f"round={r} line={number} failed or unconfirmed: {', '.join(issues)}")
            del pending[r]
            current = None
    failed += incomplete()
    print(f"mem_rounds={total} flagged={failed} retries={dict(retries)}")
    return int(not total or failed > 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+")
    args = parser.parse_args()

    def read_logs():
        for path in args.logs:
            with open(path, encoding="utf-8", errors="replace") as stream:
                yield from stream

    sys.exit(check(read_logs()))
