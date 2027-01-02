"""Sample public operating counters from a P4 without changing any settings."""
import argparse
import csv
from getpass import getpass
from http.client import HTTPException
from http.cookiejar import CookieJar
import json
import sys
import time
from urllib.request import HTTPCookieProcessor, Request, build_opener


def sample(client, url):
    with client.open(url, timeout=3) as response:
        state = json.load(response)
    cam = state["cam"]
    edge = state["edge"]
    qos = state["wifi_qos"]
    return [
        state["firmware"], state["uptime"], state["server"]["phase"], state["wifi"]["rssi"],
        state["mav"]["sensor_hz"], cam["mode"], cam["w"], cam["h"], cam["encoded_fps"],
        cam["fps"], cam["pushing"], cam["skipped"], *state["imu_errors"],
        edge["profile"], edge["mode"], edge["reason"], edge["replay"], edge["samples"],
        edge["max_us"], edge["max_gap_us"], edge["over"], edge["missed"],
        qos.get("router_ms", state["net"]["ping"]), qos.get("vpn_ms"),
        qos.get("router_missed"), qos.get("vpn_missed"), qos["video_percent"],
        cam.get("connects"), cam.get("tx_errors"), cam.get("encode_errors"),
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", help="P4 IP or hostname")
    parser.add_argument("--count", type=int, default=30, help="number of requests, one every two seconds")
    parser.add_argument("--login", action="store_true", help="prompt for the Web UI password")
    args = parser.parse_args()
    if args.count < 1:
        parser.error("count must be positive")
    client = build_opener(HTTPCookieProcessor(CookieJar()))
    base = f"http://{args.host}"
    if args.login:
        request = Request(f"{base}/api/login", data=getpass("Web UI password: ").encode("utf-8"),
                          headers={"X-UAVLink": "1"})
        try:
            with client.open(request, timeout=45) as response:
                response.read()
        except (OSError, HTTPException) as error:
            print(f"Web UI login failed ({type(error).__name__}).", file=sys.stderr)
            return 1
    out = csv.writer(sys.stdout, lineterminator="\n")
    fields = ("elapsed_s result firmware uptime server rssi mav_hz camera width height encoded_fps "
              "sent_fps pushing skipped imu0_errors imu1_errors profile mode reason replay samples "
              "max_us max_gap_us over missed router_ms vpn_ms router_missed vpn_missed video_percent "
              "rtsp_connects video_tx_errors video_encode_errors").split()
    out.writerow(fields)
    start = time.monotonic()
    ok = 0
    for i in range(args.count):
        if i:
            time.sleep(max(0, previous + 2 - time.monotonic()))
        previous = time.monotonic()
        elapsed = round(previous - start, 2)
        try:
            row = sample(client, f"{base}/api/state")
        except (OSError, HTTPException, ValueError, KeyError, TypeError) as error:
            out.writerow([elapsed, type(error).__name__] + [""] * (len(fields) - 2))
        else:
            ok += 1
            out.writerow([elapsed, "ok", *row])
        sys.stdout.flush()
    return 0 if ok == args.count else 1


if __name__ == "__main__":
    sys.exit(main())
