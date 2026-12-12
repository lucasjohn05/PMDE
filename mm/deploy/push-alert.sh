#!/bin/sh
# Build mm_alert's image here, load it on the droplet, install or update
# the service (dry run) and restart it. Run from mm/:  sh deploy/push-alert.sh [user@host]
set -eu
HOST="${1:-root@157.230.189.61}"
TAG="mm-alert:$(git rev-parse --short HEAD)"
docker build -t "$TAG" -f deploy/Dockerfile.alert .
docker save "$TAG" | gzip | ssh -o BatchMode=yes "$HOST" 'gunzip | docker load'
ssh -o BatchMode=yes "$HOST" "
  set -eu
  mkdir -p /opt/mm/state/alert
  chown 65532:65532 /opt/mm/state/alert
  echo IMAGE=$TAG > /etc/default/mm-alert
" 
ssh -o BatchMode=yes "$HOST" 'cat > /etc/systemd/system/mm-alert.service' < deploy/mm-alert.service
ssh -o BatchMode=yes "$HOST" 'systemctl daemon-reload && systemctl enable -q mm-alert && systemctl restart mm-alert && sleep 5 && systemctl is-active mm-alert'
