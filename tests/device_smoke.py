"""Read-only checks for a running Blinklicht controller after a firmware upload."""
import argparse
import gzip
import json
from pathlib import Path
from urllib.request import ProxyHandler, build_opener


def check(condition, message):
    if not condition:
        raise SystemExit(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", default="http://blaulicht.local")
    parser.add_argument("--backup", type=Path, help="Compare lights, groups and patterns with a pre-update JSON backup")
    parser.add_argument("--firmware", type=Path, help="Verify that the served gzip page is in this firmware binary")
    args = parser.parse_args()
    client = build_opener(ProxyHandler({}))

    def get(path):
        with client.open(args.url.rstrip("/") + path, timeout=20) as response:
            return response.read()

    info = json.loads(get("/api/sysinfo"))
    cfg = json.loads(get("/api/config"))
    check(cfg.get("version") == 2, "Unexpected configuration version")
    for wifi in (cfg["wifi"], json.loads(get("/api/wifi"))["wifi"]):
        check(all("password" not in wifi[key] for key in ("ap", "sta")), "Password returned by API")
    for light in cfg["lights"]:
        check(cfg["patterns"][light["patternIndex"]]["id"] == light["patternId"], "Pattern assignment mismatch")
    pins = sorted(light["pin"] for light in cfg["lights"])
    check(info["attached_outputs"] == info["num_lights"] == len(pins), "PWM setup incomplete")
    pwm = json.loads(get("/api/pwm"))
    check(sorted(o["pin"] for o in pwm["outputs"]) == pins, "PWM pin mismatch")
    groups = {g["id"]: g for g in cfg["groups"]}
    outputs = {o["pin"]: o for o in pwm["outputs"]}
    for light in cfg["lights"]:
        group = groups.get(light["groupId"])
        pin = light["pin"]
        if group and not group["enabled"] and pin != pwm["pin"]:
            expected = (1 << info["ledc_res_bits"]) if group["inverted"] else 0
            check(outputs[pin].get("duty") == expected, f"GPIO {pin} has residual PWM while off")
    print("PWM GPIOs:", pins, "RSSI:", info.get("rssi"))
    if args.backup:
        original = json.loads(args.backup.read_text(encoding="utf-8-sig"))
        original = original.get("config", original)
        for key in ("patterns", "lights", "groups"):
            check(len(cfg[key]) == len(original[key]), f"Count changed: {key}")
            for idx, old in enumerate(original[key]):
                check(all(cfg[key][idx].get(k) == v for k, v in old.items()), f"Changed: {key}[{idx}]")
        print("Backup matches")
    page = get("/")
    check(b"PWM-Diagnose" in gzip.decompress(page), "Unexpected web page")
    if args.firmware:
        check(page in args.firmware.read_bytes(), "Web page differs from firmware")
    print("Web UI and API checks passed")


if __name__ == "__main__":
    main()
