# DroneBridge cho NXP FRDM-IMX93 (arm64, Debian trixie): binary Go + camera V4L2.
# Bản Pi CM5 ở ../Dockerfile.dronebridge không dùng được ở đây (picamera2/rpicam).

FROM golang:1.24-trixie AS gobuild
WORKDIR /build
COPY . .
RUN CGO_ENABLED=0 go build -buildvcs=false -mod=vendor -ldflags="-s -w" -o /out/dronebridge .

FROM debian:trixie-slim
# v4l-utils: media-ctl, v4l2-ctl; ffmpeg: H.264 (libx264) + RTSP.
# sudo, procps (pgrep/pkill), net-tools (ifconfig): dronebridge gọi trực tiếp.
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        python3 python3-numpy python3-opencv python3-yaml \
        v4l-utils ffmpeg \
        iproute2 net-tools iputils-ping iptables procps sudo util-linux ca-certificates curl \
    && rm -rf /var/lib/apt/lists/*

COPY --from=gobuild /out/dronebridge /opt/app/dronebridge
COPY Find_landing /opt/app/Find_landing
COPY Find_landing/camera_streamer_imx93.py /opt/app/Find_landing/camera_streamer.py
COPY config.frdm-imx93.yaml /opt/app/config.yaml.example
COPY docker/frdm-imx93/entrypoint.sh /entrypoint.sh
RUN chmod +x /entrypoint.sh /opt/app/dronebridge

WORKDIR /opt/dronebridge
ENTRYPOINT ["/entrypoint.sh"]
