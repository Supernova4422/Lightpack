ARG OS=fedora
ARG RELEASE=latest
FROM $OS:$RELEASE

RUN dnf install -y \
    bash \
    ca-certificates \
    coreutils \
    findutils \
    flatpak \
    flatpak-builder \
    git \
    tar \
    xz \
    && dnf clean all \
    && rm -rf /var/cache/dnf /etc/localtime

VOLUME ["/Lightpack", "/build.sh", "/etc/localtime"]

ENTRYPOINT ["/build.sh"]