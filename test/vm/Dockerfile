FROM debian:trixie
RUN apt-get update -qq && arch=$(dpkg --print-architecture) && \
    apt-get install -y -qq --no-install-recommends make gcc libc6-dev xz-utils \
        busybox-static cpio linux-headers-$arch linux-image-$arch \
        qemu-system-$(echo $arch | sed 's/arm64/arm/; s/amd64/x86/') >/dev/null
