#!/bin/sh
# ladder-mm's weekly edge check, on the droplet: the gas model's live
# predictions (the paper trader's days/) against the market's opening mid
# (PMDE's captures, Kalshi's public candles), with the best mid-anchored
# weight w. Writes the open scanner's weekly directory, where
# `pmde-opens weekly` (Mondays 12:00 UTC) includes it in the summary.
#
# Reads only, apart from its own cache and output. Standard-library Python.
# Root's crontab, Mondays 11:00 UTC (docs/edge-check.md):
#   0 11 * * 1 flock -n /run/pmde-edge-check.lock sh /opt/pmde/mm/deploy/edge-check-weekly.sh >> /var/log/pmde-edge-check.log 2>&1
set -eu
DATA=/var/lib/docker/volumes/pmde_data/_data
OUT="$DATA/opens/weekly/edge-check.md"
CACHE=/var/cache/pmde-edge-check
mkdir -p "$CACHE" "$DATA/opens/weekly"
date -u +"%Y-%m-%dT%H:%M:%SZ edge check"
cd /opt/pmde/mm
python3 -m analysis.edge_check --days /opt/gas/state/days \
    --opens "$DATA/opens/events/KXAAAGASD" --cache "$CACHE" \
    --target-days 30 --out "$OUT.tmp"
mv "$OUT.tmp" "$OUT"
echo "wrote $OUT"
