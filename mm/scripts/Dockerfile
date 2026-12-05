# Local mirror of CI (Ubuntu 24.04, as on the GitHub runner):
#   docker build -t ladder-mm-ci -f scripts/Dockerfile scripts
#   docker run --rm -v "$PWD":/src -v ladder-mm-build:/build -w /src ladder-mm-ci scripts/ci.sh /build
FROM ubuntu:24.04
COPY install-deps.sh /tmp/install-deps.sh
RUN sh /tmp/install-deps.sh && rm -rf /var/lib/apt/lists/*
