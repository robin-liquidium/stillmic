#!/bin/zsh
# Development build.
#   --build  only builds and signs dist/release/Stillmic.app. Nothing is installed.
#   no flag  also REPLACES /Applications/Stillmic.app and launches it. If you are on a call through
#            Stillmic, your mic goes silent while the app restarts.
# This script never installs the driver or restarts coreaudiod. Use the app's menu for that.
set -euo pipefail

if [[ $# -gt 1 ]] || { [[ $# -eq 1 ]] && [[ "$1" != "--build" ]]; }; then
  echo "Usage: $0 [--build]" >&2
  exit 2
fi

ROOT_DIR="${0:A:h:h}"
export SIGNING_IDENTITY="${STILLMIC_SIGNING_IDENTITY:-Developer ID Application: Robin Obermaier (5S5288W3R7)}"
python3 "$ROOT_DIR/script/package_app.py"

if [[ "${1:-}" == "--build" ]]; then
  echo "$ROOT_DIR/dist/release/Stillmic.app"
  exit 0
fi

/usr/bin/pkill -x Stillmic 2>/dev/null || true
for _ in {1..50}; do
  /usr/bin/pgrep -x Stillmic >/dev/null || break
  /bin/sleep 0.1
done
if /usr/bin/pgrep -x Stillmic >/dev/null; then
  echo "Stillmic did not exit in time" >&2
  exit 1
fi
/bin/rm -rf /Applications/Stillmic.app
/usr/bin/ditto "$ROOT_DIR/dist/release/Stillmic.app" /Applications/Stillmic.app
/bin/sleep 1  # LaunchServices can reject an open right after the old process exits (error -600)
/usr/bin/open /Applications/Stillmic.app
echo "Installed and launched /Applications/Stillmic.app"
