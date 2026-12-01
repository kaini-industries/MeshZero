# Build environment for the arm64 package: Debian 13, matching the device.
# Pinned by digest (the multi-architecture index) so that a rebuild uses the
# same base image. To move it forward:
#   docker buildx imagetools inspect debian:trixie
FROM debian:trixie@sha256:9c6e381421d0f48d1b8133e573f33c185ee16cbf505eda9c4a8a4791b25ea8a6
RUN apt-get update -qq \
    && apt-get install -y -qq --no-install-recommends \
       crossbuild-essential-arm64 build-essential cmake ninja-build file dpkg-dev ca-certificates curl \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
