# scanjet200-linux

Linux user-space driver and command-line tool for the **HP Scanjet 200**
flatbed scanner (L2734A, USB `03f0:1c05`, Genesys GL848+). Neither SANE nor
HPLIP support this scanner.

It is a C port of the core of [kropochev/scanjet200](https://github.com/kropochev/scanjet200),
a macOS driver whose author reconstructed the USB protocol from captures of the
Windows driver. The upstream commit this port is based on is in
`UPSTREAM_COMMIT`. The protocol data in `data/` (`hp_<dpi>.txt` and `.bin`) is
copied unchanged.

No kernel module is involved: `scanjet200` talks to the scanner through
libusb. It is a standalone tool, not a SANE backend, so other scanning
applications do not see the scanner.

> **Status:** tested end-to-end against a simulated scanner (`make test`) and
> in daily use with one Scanjet 200 on Debian 13 (300 dpi, calibrated).
> Other resolutions and setups: reports welcome.

## Install a release (Debian 13, amd64)

Each [release](https://github.com/Anton-219/scanjet200-linux/releases) has a
prebuilt archive with the same files as `make install`, built and tested on
Debian 13:

```bash
apt install libusb-1.0-0 zlib1g
wget https://github.com/Anton-219/scanjet200-linux/releases/latest/download/scanjet200-linux-amd64.tar.gz
wget https://github.com/Anton-219/scanjet200-linux/releases/latest/download/SHA256SUMS
sha256sum -c SHA256SUMS
tar -xzf scanjet200-linux-amd64.tar.gz -C /    # /usr/local/bin, /usr/local/share/scanjet200
scanjet200 selftest
```

The udev rules are in `/usr/local/share/scanjet200/udev/` (see
[Permissions](#permissions)). For another distribution or architecture, build
from source.

## Build

```bash
apt install build-essential pkg-config libusb-1.0-0-dev zlib1g-dev
make
make test       # optional; needs python3-numpy, python3-pil (img2pdf for the PDF test)
make install    # /usr/local/bin/scanjet200, scan-to-pdf, /usr/local/share/scanjet200/
```

At run time only `libusb-1.0-0` and `zlib1g` are needed. `./scanjet200` also
works uninstalled from the source tree; it finds `data/` next to itself.
`scanjet200 selftest` checks that the replay programs load, without a scanner.

Releases: raise `SJ_VERSION` in `src/main.c`, then push a matching tag
(`v0.3.0`) or publish a release with that new tag on GitHub. The `build`
workflow tests, runs `make dist` and attaches the archive and `SHA256SUMS`.
If that run fails (e.g. tag and `SJ_VERSION` differ), delete the release and
its tag: a release without the archive breaks the download link above.

## Permissions

As root it works out of the box. For a normal user, install the udev rule:

```bash
make install-udev                       # /etc/udev/rules.d/70-scanjet200.rules
# from a release: cp /usr/local/share/scanjet200/udev/70-scanjet200.rules /etc/udev/rules.d/
udevadm control --reload && udevadm trigger
groupadd -f scanner && usermod -aG scanner "$USER"   # headless; log in again
```

The rule gives access to the user at the local seat (`uaccess`) and to the
`scanner` group. For an unprivileged Proxmox container see
[docs/proxmox-lxc.md](docs/proxmox-lxc.md); it also covers access for a
non-root user or service inside the container.

## First steps on the device

Go in this order and stop as soon as something looks wrong:

```bash
scanjet200 list                        # is the scanner found?        (no motor)
scanjet200 status                      # registers readable, carriage home? (no motor)
scanjet200 scan --height 30 -o t.png   # short 30 mm test strip
scanjet200 calibrate                   # clean white A4 sheet, lid closed
scanjet200 scan -o page.png            # A4, 300 dpi, colour
scanjet200 scan --mode gray -o p.png   # grayscale, good for OCR
```

- **Ctrl-C** cancels and returns the carriage home. A second Ctrl-C exits at
  once and leaves the carriage where it is; run `scanjet200 home` afterwards.
- A normal pass is a steady whirr, then a faster return. If the motor
  **rattles or grinds**, or the carriage hits the end of its travel:
  **unplug the USB cable** (the scanner is USB-powered, so that stops the motor).
  All chip state is volatile, nothing is written permanently.
  Then bring the carriage back with `scanjet200 home`.
- If something fails, keep the output of
  `scanjet200 -v --trace scan --height 30 -o t.png 2> trace.log`; the first
  few hundred lines are enough to analyse.

## Scanning

| Option | Values |
|---|---|
| `-o` | output file, `.png` |
| `--dpi` | 75 100 150 200 300 600 1200 2400 (default 300) |
| `--mode` | `color`, `gray`, `text` (pure black and white) |
| `--size` | `a4`, `letter` |
| `--height` | only the top N mm |
| `--no-shading`, `--gamma`, `--keep-raw` | diagnostics |
| `--feed` | carriage feed override. Unbounded, so leave it alone unless you know why |

300 dpi is right for documents. Higher resolutions are slow and need large
scratch space next to the output, since the 16-bit sensor dump is written to
disk before decoding: about 54 MB for A4 at 300 dpi, 3.5 GB at 2400 dpi.

**Calibration** is per hardware pass (300, 600, 1200, 2400 dpi). The 300 dpi
pass also serves 75, 100 and 150 dpi, the 600 dpi pass serves 200 dpi.
Profiles live in `/var/lib/scanjet200/` (root) or
`~/.local/share/scanjet200/`, overridable with `SCANJET_STATE_DIR`. Without a
profile, scans show vertical bands.

## Scanning to PDF

`scan-to-pdf` scans one or more pages and combines them losslessly into one
PDF with [img2pdf](https://gitlab.mister-muffin.de/josch/img2pdf)
(`apt install img2pdf`):

```bash
scan-to-pdf                              # one page, ./scan_<date>_<time>.pdf
scan-to-pdf -n 3 -o contract.pdf         # three pages, waits for Enter between pages
scan-to-pdf -o x.pdf -- --dpi 300 --mode color
```

It prints only the PDF path on stdout and everything else on stderr, so other
programs can call it. The PDF contains images only; for a searchable text
layer run e.g. `ocrmypdf` on it afterwards.

## Using it from other programs

`scanjet200 --json …` prints progress, results and errors as JSON lines on
stdout. Exit codes tell apart "not connected", "busy", "no permission", device
errors and cancellation, and SIGINT/SIGTERM cancel cleanly with the carriage
parked. The full contract is in [docs/interface.md](docs/interface.md).

## Layout

| File | Contents |
|---|---|
| `src/scanjet_usb.c`, `src/scanjet_png.c` | taken from upstream, adapted for Linux (plus `/dev/bus/usb` fallback) |
| `src/device.c` | register access (GL848: read via 0x8e and index 0x22+addr<<8, write via 0x83) |
| `src/program.c` | replays the Windows captures, patching LINCNT, FEEDL and lamp |
| `src/engine.c` | sequence: carriage home, init, data stream, park, calibrate |
| `src/decode.c` | un-mirroring, two-point shading, downsampling, sRGB, PNG |
| `src/main.c` | command line, `--json` output, exit codes |
| `contrib/` | `scan-to-pdf`, udev rules |
| `tests/fake_usb.c` | simulated scanner for `make test` |

Newer protocol fixes from upstream can usually be picked up by copying the
files in `data/` and comparing against `ScanEngine.swift`, `HPProgram.swift`
and `GenesysDevice.swift`.

## Credits and license

The protocol work is by Kropochev Aleksandr ([kropochev/scanjet200](https://github.com/kropochev/scanjet200)).
The Linux port was written with the help of Claude, an AI model by Anthropic.

MIT, see `LICENSE`.
