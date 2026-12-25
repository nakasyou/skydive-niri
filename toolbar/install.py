"""Install a per-user KDE menu entry pointing to this checkout."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

root = Path(__file__).resolve().parent
entry = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share") / "applications/skydive-niri-toolbar.desktop"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--desktop", action="store_true", help="Install on the desktop instead of the application menu")
args = parser.parse_args()
if args.desktop:
    try:
        desktop = Path(subprocess.check_output(["xdg-user-dir", "DESKTOP"], text=True).strip())
    except (OSError, subprocess.CalledProcessError):
        sys.exit("Could not locate the desktop with xdg-user-dir.")
    if not desktop.is_absolute() or not desktop.is_dir() or desktop.samefile(Path.home()):
        sys.exit("No desktop directory configured.")
    entry = desktop / entry.name
if entry.exists() or entry.is_symlink():
    sys.exit(f"Refusing to overwrite {entry}")
bun = shutil.which("bun")
if not bun:
    sys.exit("Install Bun and make sure it is on PATH.")
for binary in ("desktop/skydive-native", "overlay/skydive-ui"):
    if not os.access(root.parent / "native" / binary, os.X_OK):
        sys.exit("Run bun install and bun run build first.")


def quoted(path):
    # Desktop Exec fields have their own quoting and field codes.
    value = str(path)
    if any(c in value for c in '\n\r\\`"$'):
        sys.exit("Unsupported character in launcher path")
    return '"' + value.replace("%", "%%") + '"'


command = " ".join(quoted(arg) for arg in (sys.executable, "-B", root / "skydive.py", "--bun", bun))
entry.parent.mkdir(parents=True, exist_ok=True)
with entry.open("x", encoding="utf-8") as out:
    out.write(f"""[Desktop Entry]
Type=Application
Name=Skydive Toolbar
Comment=Control a Skydive voice session from the system tray
Icon={root / 'parachute.png'}
Exec={command}
Terminal=false
StartupNotify=false
Categories=AudioVideo;Audio;
Keywords=Microphone;Voice;Tray;
""")
if args.desktop:
    entry.chmod(0o755)
print(f"Installed {entry}. Remove this file to uninstall.")
