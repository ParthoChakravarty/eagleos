FROM debian:trixie-slim
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    bc binutils build-essential bison ca-certificates cpio curl file flex \
    gawk git gzip bzip2 xz-utils zstd unzip wget rsync perl patch python3 \
    libncurses-dev libssl-dev libelf-dev pkg-config cmake fakeroot \
    dosfstools mtools fdisk util-linux tar findutils sed which \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work
ENTRYPOINT ["/bin/bash", "/work/scripts/build-in-container.sh"]
