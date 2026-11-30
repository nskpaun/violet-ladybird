#!/bin/sh
# Usage: ./scripts/run-docker.sh sh -c "[STRACE=1] [CLICK=X,Y] [OUTNAME=dir] /workspace/scripts/smoke-phone.sh URL"
# Needs build/bundle-root (pack-bundle.py) and build/shim/violet-webview-smoke. Output: build/smoke/OUTNAME/.
# Then: python3 scripts/strace-summary.py build/smoke/OUTNAME/strace build/smoke-strace-summary.txt
#       python3 scripts/mapped-loads.py build/bundle-root build/smoke/OUTNAME/maps
# Mimic the phone: the bundle tree at /apps/ladybird-web, no LD_LIBRARY_PATH, HOME a writable /data dir,
# empty environment. Optionally under strace (one trace file per process).
set -e
apk add --no-cache strace >/dev/null 2>&1 || echo "no strace"
mkdir -p /apps /data/ladybird-web
cp -a /workspace/build/bundle-root /apps/ladybird-web
cp /workspace/build/shim/violet-webview-smoke /apps/ladybird-web/bin/
patchelf --set-rpath '$ORIGIN/../lib' /apps/ladybird-web/bin/violet-webview-smoke
# The phone's system has no fonts or fontconfig config: hide the container's.
rm -rf /usr/share/fonts /etc/fonts
OUT=/workspace/build/smoke/${OUTNAME:-phone}
rm -rf $OUT; mkdir -p $OUT/strace $OUT/maps
URL=${1:-https://example.com}
(
  # Snapshot every process's mappings once the page is up.
  sleep 12
  for p in /proc/[0-9]*; do
    exe=$(readlink $p/exe 2>/dev/null || true)
    case "$exe" in /apps/*) cp $p/maps $OUT/maps/$(basename $p)-$(basename $exe).maps 2>/dev/null || true;; esac
  done
) &
set +e
env -i HOME=/data/ladybird-web PATH=/bin \
  ${STRACE:+/usr/bin/strace -ff -tt -o $OUT/strace/trace} \
  /apps/ladybird-web/bin/violet-webview-smoke --data-dir /data/ladybird-web --timeout 60 --action wait:15000 \
  --action shot:$OUT/before-click.ppm ${CLICK:+--action click:$CLICK} "$URL" $OUT/final.ppm > $OUT/smoke.log 2>&1
echo "exit=$?" >> $OUT/smoke.log
wait
tail -15 $OUT/smoke.log
ls $OUT/maps $OUT/strace | head -30
