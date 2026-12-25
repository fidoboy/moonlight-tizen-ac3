#!/usr/bin/env python3
"""Configure the generated Tizen security profile for the diagnostic WGT."""

import sys
import xml.etree.ElementTree as ET
from pathlib import Path

AUTHOR_PASSWORD = "HeifNwdU+kk="
DISTRIBUTOR_PASSWORD = "Vy63flx5JBMc5GA4iEf8oFy+8aKE7FX/+arrDcO4I5k="


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit("usage: configure-signing-profile.py PROFILES_XML AUTHOR_P12")

    profiles_path = Path(sys.argv[1])
    author_key = str(Path(sys.argv[2]))
    if not profiles_path.is_file() or profiles_path.stat().st_size == 0:
        raise SystemExit(f"Signing profile XML is missing or empty: {profiles_path}")

    tree = ET.parse(profiles_path)
    root = tree.getroot()
    profile_nodes = [
        node for node in root.iter()
        if node.tag.rsplit("}", 1)[-1] == "profile"
        and node.get("name") == "Moonlight"
    ]
    if len(profile_nodes) != 1:
        raise SystemExit(
            f"Expected exactly one Moonlight profile; found {len(profile_nodes)}"
        )

    profile = profile_nodes[0]
    expected_passwords = {
        "0": AUTHOR_PASSWORD,
        "1": DISTRIBUTOR_PASSWORD,
    }
    for distributor, password in expected_passwords.items():
        matches = [
            node for node in profile.iter()
            if node.get("distributor") == distributor
        ]
        if len(matches) != 1:
            raise SystemExit(
                f"Expected exactly one distributor={distributor} entry "
                f"in Moonlight profile; found {len(matches)}"
            )
        matches[0].set("password", password)

    serialized = ET.tostring(root, encoding="unicode")
    if author_key not in serialized:
        raise SystemExit("Moonlight profile does not reference the generated author certificate")
    if ".pwd" in serialized:
        raise SystemExit("Unexpected .pwd reference remains in the signing profile")

    tree.write(profiles_path, encoding="UTF-8", xml_declaration=True)

    # Reparse the written file and verify the exact values consumed by Tizen CLI.
    written_root = ET.parse(profiles_path).getroot()
    written_profiles = [
        node for node in written_root.iter()
        if node.tag.rsplit("}", 1)[-1] == "profile"
        and node.get("name") == "Moonlight"
    ]
    if len(written_profiles) != 1:
        raise SystemExit("Moonlight profile disappeared after XML serialization")
    written_profile = written_profiles[0]
    for distributor, password in expected_passwords.items():
        matches = [
            node for node in written_profile.iter()
            if node.get("distributor") == distributor
        ]
        if len(matches) != 1 or matches[0].get("password") != password:
            raise SystemExit(
                f"Failed to persist password for distributor={distributor}"
            )
    if author_key not in profiles_path.read_text(encoding="utf-8"):
        raise SystemExit("Author certificate path was not preserved in profiles.xml")

    print("Moonlight signing profile XML configured and verified.")


if __name__ == "__main__":
    main()
