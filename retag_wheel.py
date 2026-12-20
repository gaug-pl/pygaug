"""Retag the built wheel for the platform the extension was compiled for.

hatchling can't see the prebuilt .pyd, so it emits py3-none-any. This
rewrites the WHEEL Tag, the filename, and regenerates RECORD (the
installer database) since file contents changed. Update OLD_TAG/NEW_TAG
if the extension is rebuilt for another Python/platform.
"""
import base64
import csv
import glob
import hashlib
import os
import sys
import zipfile

OLD_TAG = "py3-none-any"
NEW_TAG = "cp314-cp314-win_amd64"


def record_line(arcname: str, data: bytes) -> str:
    digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()
    return f"{arcname},sha256={digest},{len(data)}"


def retag(src: str, dst: str) -> None:
    entries = {}  # arcname -> new bytes
    record_name = None
    with zipfile.ZipFile(src) as zin:
        for item in zin.infolist():
            data = zin.read(item.filename)
            if item.filename.endswith(".dist-info/WHEEL"):
                data = data.replace(
                    f"Tag: {OLD_TAG}".encode(), f"Tag: {NEW_TAG}".encode()
                )
            elif item.filename.endswith(".dist-info/RECORD"):
                record_name = item.filename
                continue  # regenerated below
            entries[item.filename] = data

    if record_name is None:
        raise RuntimeError(f"{src}: no RECORD entry found")

    lines = [record_line(name, data) for name, data in entries.items()]
    lines.append(f"{record_name},,")
    entries[record_name] = ("\n".join(lines) + "\n").encode()

    with zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED) as zout:
        for name, data in entries.items():
            zout.writestr(name, data)
    os.remove(src)
    print("retagged:", dst)


def main() -> int:
    wheels = [w for w in glob.glob("dist/*.whl") if OLD_TAG in w]
    if not wheels:
        print("no py3-none-any wheel found in dist/")
        return 1
    for src in wheels:
        retag(src, src.replace(OLD_TAG, NEW_TAG))
    return 0


if __name__ == "__main__":
    sys.exit(main())
