# Wayland build notes for Prismatik on Bazzite

This note explains how to build Prismatik on Bazzite/Fedora Atomic systems and why the standard Ubuntu `apt` flow does not apply here.

## 1. Why `apt` does not work on Bazzite

Bazzite is based on Fedora Atomic images. On these systems the normal host package manager is not `apt`; the system is designed around:

- `rpm-ostree` for system-level package installation
- `toolbox` for development work

Trying to use `apt` on Bazzite will fail because the base image is not Debian/Ubuntu based.

## 2. Recommended workflow: use `toolbox`

For development and building, the safest approach is to create a Fedora development environment in `toolbox` and build there.

### Create and enter a toolbox

```bash
toolbox create -y
toolbox enter
```

### Install build dependencies inside the toolbox

```bash
sudo dnf install -y \
  @development-tools \
  git \
  pkgconf-pkg-config \
  qt5-qtbase-devel \
  qt5-qttools-devel \
  qt5-qtserialport-devel \
  libusb1-devel \
  fftw-devel \
  pulseaudio-libs-devel \
  gstreamer1-devel \
  gstreamer1-plugins-base-devel \
  pipewire-gstreamer \
  pipewire-devel
```

### Build Prismatik

```bash
export PATH=/usr/lib64/qt5/bin:$PATH
cd /var/home/bkrajancic/Lightpack/Software
qmake -r
make -j"$(nproc)"
```

If `qmake` is still not found, confirm the path exists:

```bash
which qmake
ls /usr/lib64/qt5/bin
```

### Install the PipeWire GStreamer runtime plugin

The Wayland grabber uses GStreamer's `pipewiresrc` element. On Fedora/Bazzite,
that element is provided by `pipewire-gstreamer`:

```bash
sudo dnf install -y pipewire-gstreamer
gst-inspect-1.0 pipewiresrc
```

The `gst-inspect-1.0` command should print the plugin details. If the plugin
was the only missing runtime dependency, no rebuild is required after installing
it:

```bash
cd /var/home/bkrajancic/Lightpack/Software
./bin/Prismatik
```

## 3. Alternative: system package install with `rpm-ostree`

If you really want to install build dependencies on the host (rather than in a toolbox), the Fedora Atomic-compatible command is:

```bash
sudo rpm-ostree install \
  git \
  @development-tools \
  pkgconf-pkg-config \
  qt5-qtbase-devel \
  qt5-qttools-devel \
  qt5-qtserialport-devel \
  libusb1-devel \
  fftw-devel \
  pulseaudio-libs-devel \
  gstreamer1-devel \
  gstreamer1-plugins-base-devel \
  pipewire-devel
```

Then reboot or apply the changes according to the host’s update procedure.

## 4. Why this matters for Wayland

The project already declares Wayland support in the grabber configuration, and the Wayland capture implementation relies on Qt + GStreamer + PipeWire-related facilities.

Relevant repo references:

- [Software/grab/configure-grabbers.prf](Software/grab/configure-grabbers.prf)
- [Software/grab/grab.pro](Software/grab/grab.pro)
- [Software/dist_linux/build-in-docker.sh](Software/dist_linux/build-in-docker.sh)
- [Software/dist_linux/flatpak/build.sh](Software/dist_linux/flatpak/build.sh)
- [Software/dist_linux/flatpak/manifest.yml.template](Software/dist_linux/flatpak/manifest.yml.template)

The important part is that Wayland capture is not just a Qt build issue. It also depends on the desktop portal / PipeWire / ScreenCast runtime, which is why a real Wayland session must be tested after build.

## 5. Project container build path

This repo also includes a containerized build flow for Linux packaging:

```bash
cd /var/home/bkrajancic/Lightpack/Software/dist_linux
CONTAINER_RUNTIME=podman ./build-in-docker.sh flatpak fedora latest
```

This is useful for a reproducible build/package path, but for actual Wayland runtime validation you still need a real Wayland environment and the matching native toolchain.

## 6. Summary

For Bazzite, the correct steps are:

1. Use `toolbox` for development
2. Install Fedora package names (`dnf`/`rpm-ostree`)
3. Use Qt 5 dev packages and GStreamer/PipeWire development packages
4. Build with `qmake` and `make`
5. Install and verify `pipewire-gstreamer`
6. Validate in a real Wayland desktop session

This workflow was verified on Bazzite: Prismatik builds in the toolbox and
Wayland capture works after `pipewire-gstreamer` provides `pipewiresrc`.
