"""Adjust the minimum on-screen spawn distance for ambient pedestrians."""

import argparse
import re
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path, help="Folder containing Bully.exe")
    parser.add_argument("--restore", action="store_true", help="Return to the stock radius")
    args = parser.parse_args()
    path = args.game / "Config" / "dat" / "PedPop.dat"
    radius = b"25" if args.restore else b"38"

    try:
        with path.open("r+b") as f:
            # Only touch the second field of the first control row. Preserve
            # other population settings, comments, encoding and line endings.
            data = f.read()
            row = re.search(rb"(?m)^[ \t]*[^# \t\r\n]", data)
            if not row or b"m_fOnScreenMinRadius" not in data[:row.start()]:
                parser.error("Unrecognized PedPop.dat header. No changes made.")
            match = re.match(rb"[ \t]*55\s*,\s*(25|38)\s*,\s*45\s*,", data[row.start():])
            if not match:
                parser.error("Unexpected pedestrian distances. No changes made.")
            if match[1] != radius:
                f.seek(row.start() + match.start(1))
                f.write(radius)
    except OSError as error:
        parser.error(str(error))
    print(f"On-screen pedestrian spawn range is {int(radius)} to 45.")


if __name__ == "__main__":
    main()
