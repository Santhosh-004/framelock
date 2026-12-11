#!/usr/bin/env bash
# Re-render the README charts as 3200x1800 PNGs (1600x900 page, device scale 2)
# with headless Chrome/Chromium. Output goes to ../../assets/ (or $OUT).
#   ./render.sh            render all five
#   ./render.sh drift      render one (frametime | pacing | drift | latency | how)
# Set CHROME to override the browser command, e.g.
#   CHROME="flatpak run --filesystem=$(git rev-parse --show-toplevel) com.google.Chrome" ./render.sh
set -euo pipefail
D="$(cd "$(dirname "$0")" && pwd)"
OUT="${OUT:-$(cd "$D/../../assets" && pwd)}"

if [ -z "${CHROME:-}" ]; then
  for c in google-chrome google-chrome-stable chromium chromium-browser; do
    if command -v "$c" >/dev/null 2>&1; then CHROME="$c"; break; fi
  done
fi
: "${CHROME:?no Chrome/Chromium found; set CHROME=...}"

declare -A PAGE=(
  [frametime]="frametime.html"
  [pacing]="charts.html?c=2"
  [drift]="charts.html?c=1"
  [latency]="charts.html?c=3"
  [how]="charts.html?c=4"
)
declare -A FILE=(
  [frametime]="frametime-30fps.png"
  [pacing]="frame-pacing-lateness.png"
  [drift]="clock-drift-4s.png"
  [latency]="latency-frames-queued.png"
  [how]="how-it-works-wait-points.png"
)

PROFILE="$(mktemp -d)"
trap 'rm -rf "$PROFILE"' EXIT

for k in "${@:-frametime pacing drift latency how}"; do
  for name in $k; do
    [ -n "${PAGE[$name]:-}" ] || { echo "unknown chart: $name" >&2; exit 1; }
    # shellcheck disable=SC2086
    timeout 90 $CHROME --headless=new --disable-gpu --hide-scrollbars --no-first-run \
      --user-data-dir="$PROFILE" --allow-file-access-from-files \
      --force-device-scale-factor=2 --window-size=1600,900 --virtual-time-budget=10000 \
      --screenshot="$OUT/${FILE[$name]}" "file://$D/${PAGE[$name]}" >/dev/null 2>&1 || true
    echo "${FILE[$name]}: $(stat -c %s "$OUT/${FILE[$name]}" 2>/dev/null || echo missing) bytes"
  done
done
