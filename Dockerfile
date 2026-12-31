# syntax=docker/dockerfile:1
# Reproducible LGPL-only Windows x64 FFmpeg cross-build for Mikvera.
# Build: docker build --memory=2g --memory-swap=2g --cpus=2 --output=type=local,dest=engine/dll -f Dockerfile .

ARG BASE_IMAGE=debian:bookworm-slim@sha256:8fc23199a66929a35c183c2592c022cd5a99f07fd512fc0e1b9cee4b7329fe2c
FROM ${BASE_IMAGE} AS base

ENV DEBIAN_FRONTEND=noninteractive
SHELL ["/bin/sh", "-c"]

# Cached layer 1: Debian packages (no downloads outside Debian packages).
# libc6-dev is required: --no-install-recommends omits gcc's recommends, so the
# host gcc lacks C headers (e.g. ctype.h) and FFmpeg configure fails with
# "Host compiler lacks C11 support" (see ffbuild/config.log).
RUN --mount=type=cache,target=/var/cache/apt,sharing=locked \
    apt-get update && \
    apt-get install -y --no-install-recommends \
        binutils-mingw-w64-x86-64 \
        ca-certificates \
        curl \
        gcc \
        gcc-mingw-w64-x86-64 \
        libc6-dev \
        make \
        mingw-w64-common \
        mingw-w64-x86-64-dev \
        nasm \
        pkg-config \
        python3 \
        xz-utils && \
    rm -rf /var/lib/apt/lists/*

# Cached layer 2: FFmpeg sources and build.
FROM base AS ffmpeg-src
COPY src/ffmpeg-9.1.tar.xz /sources/
RUN mkdir -p /work/ffmpeg && \
    tar -xJf /sources/ffmpeg-9.1.tar.xz -C /work/ffmpeg --strip-components=1

FROM ffmpeg-src AS ffmpeg
COPY scripts/build-ffmpeg.sh scripts/configure-line.txt /scripts/
RUN chmod +x /scripts/build-ffmpeg.sh && /scripts/build-ffmpeg.sh

# Bridge DLL (our code) links dynamically to the FFmpeg DLLs built above.
FROM ffmpeg AS bridge
COPY bridge/ /work/bridge/
COPY tools/ /work/tools/
COPY scripts/build-recmedia.sh /scripts/
RUN chmod +x /scripts/build-recmedia.sh && /scripts/build-recmedia.sh

# Cached layer 3: licences, BUILDINFO.json and hosting source bundle.
FROM bridge AS bundle
ARG BASE_IMAGE
COPY Dockerfile build.ps1 /bundle-input/
COPY bridge/ /bundle-input/bridge/
COPY scripts/make-bundle.py scripts/configure-line.txt scripts/build-recmedia.sh scripts/GCC-Runtime-Library-Exception-3.1.txt /scripts/
RUN python3 /scripts/make-bundle.py "${BASE_IMAGE}"

FROM scratch AS export
COPY --from=bundle /out/ /
