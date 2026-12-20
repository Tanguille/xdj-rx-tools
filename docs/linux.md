# The emulator on Linux

The SD-card test bed (`run.sh`, `tools/xdj-panel/debug/relaunch.sh`), the panel server and
`xdj-host` run on x86-64 Linux. Verified on Fedora Workstation 45 (GNOME, Wayland, PipeWire). The
Tauri app and `packaging/` are macOS only.

## Packages

| | Fedora | Arch / CachyOS (not tried) |
|---|---|---|
| build | `gcc gcc-c++ make ninja-build pkgconf-pkg-config patch git curl tar xz` | `base-devel ninja pkgconf git curl` |
| QEMU libraries | `glib2-devel pixman-devel zlib-ng-compat-devel gtk3-devel pulseaudio-libs-devel libslirp-devel libusb1-devel` | `glib2 pixman zlib gtk3 libpulse libslirp libusb` |
| images | `e2fsprogs dosfstools mtools util-linux` | same names |
| mods (ARM compiler image) | `podman podman-docker` | `podman podman-docker` |

Plus Rust (rustup) and `uv`. QEMU brings its own meson.

```sh
sudo dnf install gcc gcc-c++ make ninja-build pkgconf-pkg-config patch git curl tar xz \
  glib2-devel pixman-devel zlib-ng-compat-devel gtk3-devel pulseaudio-libs-devel libslirp-devel \
  libusb1-devel e2fsprogs dosfstools mtools podman podman-docker
```

**Without root**, when only `-devel` packages are missing (the runtime libraries are there):

```sh
S=$PWD/build/sysroot; mkdir -p $S && cd $S
dnf download --arch x86_64 pulseaudio-libs-devel libslirp-devel libusb1-devel
for r in *.rpm; do rpm2cpio $r | cpio -idm --quiet; done
# point the .pc files and the dangling .so links at the unpacked headers / the installed libraries
sed -i "s|^prefix=/usr|prefix=$S/usr|; s|=/usr/include|=$S/usr/include|; s|=/usr/lib64|=$S/usr/lib64|" usr/lib64/pkgconfig/*.pc
for l in slirp usb-1.0 pulse pulse-simple pulse-mainloop-glib; do ln -sfn /usr/lib64/lib$l.so.0 usr/lib64/lib$l.so; done
cd - && export PKG_CONFIG_PATH=$S/usr/lib64/pkgconfig
```

## Run

```sh
unset CARGO_TARGET_DIR      # the scripts expect crates/*/target
./run.sh                    # GTK window, PulseAudio / PipeWire sound
```

- **Window and sound**: `XDJDISPLAY` (default `gtk`), `XDJAUDIO` (default `pa,timer-period=1451`,
  `none` = silent). `PULSE_SINK=<sink>` sends the sound to another sink, e.g. a null sink to record:
  `pactl load-module module-null-sink sink_name=xdjtest rate=44100`, then `parec -d xdjtest.monitor`.
- **Podman with SELinux**: the mod builds bind-mount the repo. Turn labels off for those containers
  only: `printf '[containers]\nlabel = false\n' > build/containers.conf`, then
  `export CONTAINERS_CONF_OVERRIDE=$PWD/build/containers.conf`.
- **A busy host breaks the sound, not the boot.** The guest must refill a 2.9 ms ring every
  1.45 ms. On a shared machine give QEMU its own scope on the fast cores, no root needed:
  `systemd-run --user --scope -p CPUWeight=10000 -p AllowedCPUs=0-3 ./run.sh`. Watch `guest_late`
  and `resync` in `XDJ_AUDIO_STATS=1`; both near 0 is healthy.
- **Judge a mix by the unit's own recording.** MASTER REC (USB2) taps the mix inside rbp's render
  callback, so late periods don't show up in it; a capture of the host sink has a phase break at
  every guest xrun.
- **LINE/PHONO tests** need `XDJ_AUTOLEVEL=0` and the gains set by hand: the auto-level puts a
  channel back to DECK as soon as nothing holds its switch.

## Test sticks

`tools/make-fat32-image.sh` works on Linux (mtools, no mounting). `tools/test/make-test-sticks.sh`
and the other image scripts still need macOS (`hdiutil`) and `baken`.

## Tests

`cargo test --release` (crates/xdj-fw), `tools/xdj-panel/test_panel_parity.py --fw-dir <dir>` and
`tools/test/regress.py` run as on macOS; `regress.py`'s test-mode stages fail more often on a busy host (known flake, docs/testing.md).
