FROM randomdude/gcc-cross-x86_64-elf

RUN apt-get update && apt-get upgrade -y && apt-get install -y \
    nasm \
    xorriso \
    grub-pc-bin \
    grub-common \
    grub-efi-amd64-bin \
    mtools \
    dosfstools \
    parted \
    udev \
    python3 \
    python3-pip \
    && rm -rf /var/lib/apt/lists/*

VOLUME /root/env
WORKDIR /root/env