#!/usr/bin/env python3
"""Look up the devices in a usb-list log in OpenTabletDriver's tablet configurations.

    python3 tools/match-tablets.py LOG CONFIGURATIONS_DIR
"""
import json
import re
import sys
from pathlib import Path

seen = dict.fromkeys(re.findall(r"^  ([0-9a-f]{4}):([0-9a-f]{4}) ", Path(sys.argv[1]).read_text(errors="replace"), re.M))
known = {}
for path in Path(sys.argv[2]).glob("*/*.json"):
    config = json.loads(path.read_text(encoding="utf-8-sig"))
    for ident in config.get("DigitizerIdentifiers") or []:
        known.setdefault((ident["VendorID"], ident["ProductID"]), []).append((config, ident))

for vid, pid in seen:
    matches = known.get((int(vid, 16), int(pid, 16)), [])
    print(f"{vid}:{pid}: {len(matches)} configuration(s)" if matches else f"{vid}:{pid}: not a known tablet")
    for config, ident in matches:
        digitizer = config["Specifications"]["Digitizer"]
        init = {k: ident[k] for k in ("FeatureInitReport", "OutputInitReport", "InitializationStrings", "DeviceStrings",
                                      "Attributes") if ident.get(k)}
        print(f"  {config['Name']}: {digitizer['Width']:g}x{digitizer['Height']:g} mm, "
              f"report {ident.get('InputReportLength')}, {ident['ReportParser'].split('.')[-1]}, startup {init or 'none'}")
