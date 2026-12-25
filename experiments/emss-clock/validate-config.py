#!/usr/bin/env python3
"""Validate the Tizen web application's package/application identifiers."""
import re
import sys
import xml.etree.ElementTree as ET

TIZEN_NS = "{http://tizen.org/ns/widgets}"
ALNUM = re.compile(r"^[A-Za-z0-9]+$")


def validate(path):
    root = ET.parse(path).getroot()
    if root.tag != "{http://www.w3.org/ns/widgets}widget":
        raise ValueError("config.xml root must be the W3C widget element")

    applications = root.findall(f"{TIZEN_NS}application")
    if len(applications) != 1:
        raise ValueError(f"expected exactly one tizen:application, found {len(applications)}")

    app = applications[0]
    package_id = app.get("package", "")
    application_id = app.get("id", "")
    required_version = app.get("required_version", "")

    if not ALNUM.fullmatch(package_id) or len(package_id) != 10:
        raise ValueError(
            f"package ID must contain exactly 10 ASCII alphanumeric characters; "
            f"got {package_id!r} ({len(package_id)} characters)"
        )
    if not application_id.startswith(package_id + "."):
        raise ValueError("application ID must begin with '<package ID>.'")
    application_name = application_id[len(package_id) + 1:]
    if not 1 <= len(application_name.encode("utf-8")) <= 52 or not ALNUM.fullmatch(application_name):
        raise ValueError("application ID suffix must be 1-52 ASCII alphanumeric characters")
    if not required_version:
        raise ValueError("tizen:application required_version is mandatory")

    print(
        f"Valid Tizen application identifiers: package={package_id}, "
        f"application={application_id}, required_version={required_version}"
    )


if __name__ == "__main__":
    try:
        if len(sys.argv) != 2:
            raise ValueError("usage: validate-config.py config.xml")
        validate(sys.argv[1])
    except (ET.ParseError, OSError, ValueError) as exc:
        print(f"Invalid Tizen config.xml: {exc}", file=sys.stderr)
        sys.exit(1)
