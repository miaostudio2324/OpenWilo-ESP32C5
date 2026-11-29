import argparse
from collections import Counter
import json
import sys
import time

import serial


BANDS = ("2.4", "5")


def scan(port):
    country = None
    access_points = []
    pending = bytearray()
    port.reset_input_buffer()
    port.write(b"\nscan\n")
    deadline = time.monotonic() + 30

    while time.monotonic() < deadline:
        chunk = port.read_until()
        pending.extend(chunk)
        if not chunk.endswith(b"\n"):
            continue
        fields = pending.decode("ascii", errors="replace").rstrip("\r\n").split("|")
        pending.clear()

        match fields:
            case ["SCAN", "BEGIN", code]:
                country = code
                access_points.clear()
            case ["AP", band, channel, rssi, bssid, ssid_hex] if country is not None:
                if band not in BANDS:
                    raise ValueError(f"Unexpected Wi-Fi band {band!r}.")
                access_points.append({
                    "band_ghz": float(band),
                    "channel": int(channel),
                    "rssi_dbm": int(rssi),
                    "bssid": bssid,
                    "ssid": bytes.fromhex(ssid_hex).decode("utf-8", errors="replace"),
                    "channel_width_mhz": None,
                    "center_frequencies_mhz": [],
                })
            case ["WIDTH", bssid, channel, width, *centers] if access_points:
                ap = access_points[-1]
                if ap["bssid"] != bssid or ap["channel"] != int(channel):
                    raise ValueError("Channel width does not match the preceding access point.")
                ap["channel_width_mhz"] = int(width)
                ap["center_frequencies_mhz"] = [int(center) or None for center in centers]
            case ["SCAN", "END", count] if country is not None:
                if len(access_points) != int(count):
                    raise ValueError("Incomplete scan response. Run the scan again.")
                return country, access_points
            case ["SCAN", "ERROR", reason]:
                raise ValueError(f"ESP32-C5 scan failed ({reason}).")

    if country is None:
        raise TimeoutError("No scan response. Check the port and whether the demo is running.")
    raise TimeoutError("The ESP32-C5 started scanning but did not return a complete response.")


def print_table(country, access_points):
    print(f"Country {country}")
    for band in BANDS:
        records = [ap for ap in access_points if ap["band_ghz"] == float(band)]
        print(f"\n{band} GHz ({len(records)} APs)")
        if not records:
            continue
        counts = Counter(ap["channel"] for ap in records)
        print("APs per channel  " + "  ".join(f"CH {ch} = {n}" for ch, n in sorted(counts.items())))
        print(f"{'CH':>3}  {'Width (MHz)':>11}  {'Center (MHz)':>13}  {'dBm':>4}  {'BSSID':17}  SSID")
        for ap in sorted(records, key=lambda ap: (ap["channel"], -ap["rssi_dbm"])):
            ssid = repr(ap["ssid"]) if ap["ssid"] else "<hidden>"
            centers = ap["center_frequencies_mhz"]
            segment_width = str(ap["channel_width_mhz"] or "-")
            width = "+".join([segment_width] * len(centers)) or "-"
            center = "/".join(str(frequency or "-") for frequency in centers) or "-"
            print(f"{ap['channel']:3}  {width:>11}  {center:>13}  {ap['rssi_dbm']:4}  {ap['bssid']}  {ssid}")


def main():
    parser = argparse.ArgumentParser(description="Scan 2.4/5 GHz Wi-Fi via an ESP32-C5 over USB.")
    parser.add_argument("--port", default="COM4", help="serial port (default: COM4)")
    parser.add_argument("--json", action="store_true", help="print machine-readable JSON")
    args = parser.parse_args()

    try:
        port = serial.Serial(baudrate=115200, timeout=0.25, write_timeout=2)
        # ESP boards can use the modem-control lines for reset and download mode.
        port.dtr = False
        port.rts = False
        port.port = args.port
        with port:
            country, access_points = scan(port)
    except (serial.SerialException, TimeoutError, ValueError) as exc:
        print(f"Scan failed: {exc}", file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps({"country": country, "access_points": access_points}, indent=2))
    else:
        print_table(country, access_points)
    return 0


if __name__ == "__main__":
    sys.exit(main())
