#!/bin/bash
# The XMB art of the shareable EBOOT (original, in git): art/icon0.svg -> art/ICON0.PNG (144x80) and
# art/pic1.svg -> art/PIC1.PNG (480x272), drawn by a headless Chromium browser (Microsoft Edge or
# Google Chrome). The personal build uses local-art/ (not in git) when it is there.
set -e
cd "$(dirname "$0")/.."
b=""
for c in "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge" "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" "$(command -v chromium || true)" "$(command -v google-chrome || true)"; do
    [ -n "$c" ] && [ -x "$c" ] && { b="$c"; break; }
done
[ -n "$b" ] || { echo "no Chromium-based browser found"; exit 1; }
tmp="$(mktemp -d)"
render() {   # svg png width height
    "$b" --headless=new --disable-gpu --hide-scrollbars --no-first-run --user-data-dir="$tmp/profile" \
         --default-background-color=00000000 --force-device-scale-factor=1 \
         --window-size="$3,$4" --screenshot="$2" "file://$PWD/$1" >/dev/null 2>&1
    echo "$2: $(sips -g pixelWidth -g pixelHeight "$2" | awk '/pixel/ {printf "%s ", $2}')"
}
render art/icon0.svg art/ICON0.PNG 144 80
render art/pic1.svg art/PIC1.PNG 480 272
rm -rf "$tmp"
