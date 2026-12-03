#!/usr/bin/env python3
"""Convert a Windows BTHPORT ETW XML dump (tracerpt -of XML) to HCI H4 pcap.

Usage:
  logman create trace bth_port -p "{8A1F9517-3A8C-4A9E-A018-4F17A200F277}" -o bth.etl -ets
  # connect/read with the PC Bluetooth adapter
  logman stop bth_port -ets
  tracerpt bth.etl -of XML -o bth.xml -y
  python pc_hci_etw_to_pcap.py bth.xml pc-hci.pcap

BIP_Type observed on Windows 11 / MediaTek USB adapter:
  1 = HCI Command (host -> controller)
  2 = HCI Event   (controller -> host)
  3 = ACL inbound  (controller -> host)
  4 = ACL outbound (host -> controller)

The output is a plain pcap with DLT_BLUETOOTH_HCI_H4 (187), so Wireshark
shows hci_h4 -> bthci_evt / bthci_acl -> btl2cap -> btatt.
"""

from __future__ import annotations

import argparse
import datetime as dt
import os
import struct
import xml.etree.ElementTree as ET

NS = {"e": "http://schemas.microsoft.com/win/2004/08/events/event"}
H4 = {"1": b"\x01", "2": b"\x04", "3": b"\x02", "4": b"\x02"}
EVENT_ID = "402"


def parse_packets(xml_path: str) -> list[tuple[float, bytes, str]]:
    root = ET.parse(xml_path).getroot()
    packets: list[tuple[float, bytes, str]] = []

    for ev in root.findall("e:Event", NS):
        sys = ev.find("e:System", NS)
        if sys is None or sys.find("e:EventID", NS).text != EVENT_ID:
            continue

        data_el = ev.find("e:EventData", NS)
        data = {x.get("Name"): (x.text or "").strip() for x in data_el}
        bip_type = data.get("BIP_Type")
        hex_data = data.get("BIP_Data", "")

        if bip_type not in H4 or not hex_data.startswith("0x"):
            continue

        try:
            raw = bytes.fromhex(hex_data[2:])
        except ValueError:
            continue

        time_el = sys.find("e:TimeCreated", NS)
        try:
            ts = dt.datetime.fromisoformat(time_el.get("SystemTime")).timestamp()
        except (AttributeError, ValueError):
            ts = dt.datetime.now().timestamp()

        packets.append((ts, H4[bip_type] + raw, bip_type))

    return packets


def write_pcap(packets: list[tuple[float, bytes, str]], out_path: str) -> None:
    # pcap global header: magic, version 2.4, thiszone, sigfigs, snaplen, DLT 187
    header = struct.pack("<IHHIIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 187)

    with open(out_path, "wb") as f:
        f.write(header)
        for ts, data, _ in packets:
            sec = int(ts)
            usec = int(round((ts - sec) * 1_000_000))
            if usec >= 1_000_000:
                sec += 1
                usec -= 1_000_000
            f.write(struct.pack("<IIII", sec, usec, len(data), len(data)))
            f.write(data)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("xml", help="tracerpt XML output")
    ap.add_argument("pcap", help="output pcap path")
    args = ap.parse_args()

    packets = parse_packets(args.xml)
    if not packets:
        raise SystemExit("no BIP packets found; check the BTHPORT provider GUID")
    write_pcap(packets, args.pcap)
    print(f"{len(packets)} HCI packets -> {args.pcap} ({os.path.getsize(args.pcap)} bytes)")


if __name__ == "__main__":
    main()
