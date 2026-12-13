ARG OS=fedora
ARG RELEASE=latest
FROM $OS:$RELEASE

RUN dnf install -y \
    flatpak \
    flatpak-builder \
    git \
    && dnf clean all \
    && rm -rf /var/cache/dnf /etc/localtime

VOLUME ["/Lightpack", "/build.sh", "/etc/localtime"]

ENTRYPOINT ["/build.sh"]
