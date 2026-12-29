# ETA Receiver: advanced

[Back to the simple page](../README.md)

ETA's receiver: it takes bit-perfect audio from an ETA sender over Ethernet and plays it on a DAC, at the DAC's own pace. Linux, usually on a Raspberry Pi.

**To use it, download [ETA](https://github.com/etaaudio/ETA/releases/latest)** (packages for Raspberry Pi OS, Debian, Arch and others), or [ODE](https://github.com/etaaudio/open-design-endpoint-gentoo), a whole system for an SD card. This repository is for building.

- `linux/eta-rx/`: the receiver
- `linux/eta-setup`, `eta-tune`, `eta-hwstamp`: choosing the port and DAC, and real-time settings
- `tools/eta-tui/`: the status view in a terminal, from [eta-tui](https://github.com/etaaudio/eta-tui). It shows senders too, over their status sockets; it has no sender code

**Uses:** [eta-protocol](https://github.com/etaaudio/eta-protocol), [eta-usb](https://github.com/etaaudio/eta-usb), what a USB DAC is and how to talk to it, and [eta-tui](https://github.com/etaaudio/eta-tui); in the folders of those names. No sender code. [A workflow](../.github/workflows/update-parts.yml) takes newer versions once they pass the tests here.
**Used by:** [ETA](https://github.com/etaaudio/ETA) and [ODE](https://github.com/etaaudio/open-design-endpoint-gentoo).

```sh
git clone --recurse-submodules https://github.com/etaaudio/eta-receiver && cd eta-receiver
make -C linux                                  # needs ALSA's headers (libasound2-dev)
(cd tools/eta-tui && cargo build --release)
sh tests/run.sh && sh tests/setup_test.sh && sh tests/tune_test.sh && sh tests/migrate_test.sh
sh tests/ahead_test.sh                         # whole songs sent ahead, over a virtual cable
```

**Memory:** while ETA Player sends whole songs ahead, `eta-rx` may take all free memory but 100 MB for them. It gives it back when the music ends. With several DACs at once, songs are not sent ahead.

A receiver playing from a sender is tested in ETA, which has both. Report problems in [ETA's issues](https://github.com/etaaudio/ETA/issues). [MIT licence](../LICENSE).
