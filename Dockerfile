FROM ubuntu:24.04 AS build

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    build-essential cmake ninja-build pkg-config \
    libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
    gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad \
    gstreamer1.0-plugins-ugly gstreamer1.0-libav \
    libboost-dev libsqlite3-dev nlohmann-json3-dev libspdlog-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY backend/ backend/
ARG BUILD_JOBS=2
RUN cmake -S backend -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
    && cmake --build /build --parallel "${BUILD_JOBS}" \
    && ctest --test-dir /build --output-on-failure \
    && cmake --install /build --prefix /install

FROM ubuntu:24.04 AS runtime

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    ca-certificates curl libsqlite3-0 libspdlog1.12 \
    gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
    gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --gid 10001 vsp \
    && useradd --uid 10001 --gid vsp --no-create-home --home-dir /tmp vsp \
    && mkdir -p /data /etc/vsp \
    && chown vsp:vsp /data

COPY --from=build /install/bin/ /usr/local/bin/
COPY backend/config.example.json /etc/vsp/config.json

ENV VSP_DATA_DIR=/data \
    VSP_PORT=8080 \
    VSP_ENCODER=x264 \
    VSP_JOBS=1 \
    XDG_CACHE_HOME=/tmp/vsp-cache
USER 10001:10001
WORKDIR /data
EXPOSE 8080/tcp 1935/tcp
HEALTHCHECK --interval=10s --timeout=3s --start-period=30s --retries=3 \
    CMD curl --fail --silent --show-error "http://127.0.0.1:${VSP_PORT}/api/health" > /dev/null || exit 1
ENTRYPOINT ["vsp-server"]
CMD ["--config", "/etc/vsp/config.json"]
