"""Run from the repository root after staging public firmware changes."""
import subprocess
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

root = Path("esphome/printsphere")
bundle = Path("custom_components/printsphere_bridge/firmware.zip")
with ZipFile(bundle, "w") as z:
    for path in subprocess.check_output(["git", "ls-files", str(root)], text=True).splitlines():
        name = Path(path).relative_to(root).as_posix()
        if name == "device.yaml" or name.startswith(("components/", "fonts/")) or (
            "/" not in name and name.endswith(".h")
        ):
            data = subprocess.check_output(["git", "show", ":" + path])
            z.writestr(ZipInfo(name), data, compress_type=ZIP_DEFLATED)
