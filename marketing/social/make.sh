#!/bin/sh
# Link preview images: one 1200x630 PNG per site page into landing/img/social/, from card.html.
# Needs Chrome or Chromium (CHROME=... to pick one) and the network for the font.
set -e
cd "$(dirname "$0")"
chrome=${CHROME:-$(command -v google-chrome || command -v chromium || command -v chromium-browser)}
out=../../landing/img/social
mkdir -p "$out"
for p in landing changelog parts assemble start metal cards flasher wallet compare blog; do
  "$chrome" --headless=new --disable-gpu --hide-scrollbars --allow-file-access-from-files \
    --virtual-time-budget=4000 --window-size=1200,630 \
    --screenshot="$PWD/$out/$p.png" "file://$PWD/card.html?p=$p" 2>/dev/null
done
ls -l "$out"
