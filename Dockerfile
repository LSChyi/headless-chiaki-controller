# syntax=docker/dockerfile:1

FROM debian:bookworm-slim AS builder

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    cmake \
    g++ \
    gcc \
    git \
    libevent-dev \
    libjson-c-dev \
    libminiupnpc-dev \
    libopus-dev \
    libsdl2-dev \
    libssl-dev \
    ninja-build \
    pkg-config \
    protobuf-compiler \
    python3 \
    python3-protobuf \
    zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

ARG CHIAKI_NG_REF=main
RUN git clone --depth 1 --branch "${CHIAKI_NG_REF}" --recurse-submodules --shallow-submodules \
    https://github.com/streetpea/chiaki-ng.git /opt/chiaki-ng

WORKDIR /src
COPY CMakeLists.txt ./
COPY src/ ./src/

RUN cmake -B /build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCHIAKI_NG_SOURCE_DIR=/opt/chiaki-ng \
    && cmake --build /build --target chiaki-auth chiaki-controller

FROM debian:bookworm-slim AS runtime

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    libevent-2.1-7 \
    libjson-c5 \
    libminiupnpc17 \
    libopus0 \
    libsdl2-2.0-0 \
    libssl3 \
    && rm -rf /var/lib/apt/lists/*

COPY --from=builder /build/chiaki-auth /usr/local/bin/chiaki-auth
COPY --from=builder /build/chiaki-controller /usr/local/bin/chiaki-controller

ENV CHIAKI_CONFIG=/data/config.json \
    SDL_VIDEODRIVER=dummy \
    SDL_AUDIODRIVER=dummy

VOLUME ["/data"]

ENTRYPOINT ["/usr/local/bin/chiaki-controller"]
