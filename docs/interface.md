# Program interface

How other programs (a web UI, a script, a service) drive `scanjet200`.
Everything here is covered by `make test` against the simulated scanner.

The driver scans **one page per call** into a PNG. Collecting pages, rotating,
building PDFs and uploading are the caller's job (`scan-to-pdf` is a small
example of such a caller).

## Commands

| Command | Moves the carriage | Purpose |
|---|---|---|
| `list` | no | is the scanner connected and accessible? |
| `status` | no | chip registers, carriage position, which passes are calibrated |
| `selftest` | no (no USB at all) | replay programs load, data and state directories |
| `home` | if not home | return a carriage left in the field |
| `calibrate [--dpi N]` | yes, two passes | white-sheet calibration for the pass that serves N dpi |
| `scan [options]` | yes, one pass | one page to PNG |

`scan` options that matter for a caller:

| Option | Values | Default |
|---|---|---|
| `-o FILE` | output path, must end in `.png` | `scan.png` |
| `--dpi N` | 75 100 150 200 300 600 1200 2400 | 300 |
| `--mode M` | `color`, `gray`, `text` (1-bit look, stored as 8-bit gray) | `color` |
| `--size S` | `a4`, `letter` | `a4` |
| `--height MM` | scan only the top MM millimetres (faster for short documents) | full page |

`--no-shading`, `--gamma`, `--keep-raw`, `--feed` are diagnostics; a UI should
not offer them.

## Output: `--json`

Global flag, anywhere on the command line. With it:

- **stdout** carries only JSON, one object per line ("JSON lines"), flushed
  after each line.
- **stderr** keeps the human-readable log. Its wording is not part of the
  interface; keep it for logs and bug reports.

Every object has an `event` field, and most have `command`. The last line is
always `done`, `status`, `device`, `selftest` or `error`. New fields may be
added; existing fields keep their name and meaning.

### `progress`

```json
{"event":"progress","phase":"capture","percent":42,"eta_s":7}
{"event":"progress","step":"white","phase":"capture","percent":10,"eta_s":11}
```

| Field | Meaning |
|---|---|
| `phase` | `homing` (recovering a stuck carriage), `capture` (carriage moving, data streaming), `parking` (carriage returning), `decode` (writing the PNG) |
| `percent` | 0–100 within the phase; missing for phases without measurable progress |
| `eta_s` | estimated seconds left in `capture` |
| `step` | only for `calibrate`: `dark` (lamp off pass), then `white` |

At most one event per whole percent. A scan goes `capture` → `parking` →
`decode`. The PNG can be shown once `done` arrives; while `decode` runs it is
incomplete.

### `done`

```json
{"event":"done","command":"scan","path":"page-001.png","width":2480,"height":3508,
 "dpi":300,"mode":"gray","calibrated":true,"complete":true}
{"event":"done","command":"calibrate","pass_dpi":300,"profile":"/var/lib/scanjet200/shading-300.bin",
 "white_target":45365,"column_spread_pct":17,"black_level":4676}
{"event":"done","command":"home","carriage_home":true}
```

- `calibrated: false`: no calibration profile for this pass, so expect
  vertical bands. Suggest running `calibrate`.
- `complete: false`: the scanner stopped sending data early. The PNG is
  valid but shorter than requested (`height`). Treat it as a failed page and
  offer a rescan.

### `status`, `device`, `selftest`

```json
{"event":"status","command":"status","usb":"2.0","registers":{"chip":1,"reg_06":0,"reg_100":178,"reg_101":8,"gpio_a7":0,"gpio_a9":0},
 "carriage_home":true,"motor_running":false,"calibrated":{"300":true,"600":false,"1200":false,"2400":false},"registers_ok":true}
{"event":"device","command":"list","vendor_id":"03f0","product_id":"1c05","bus":1,"address":7,
 "manufacturer":"Hewlett-Packard","product":"HP Scanjet 200","serial":"…","accessible":true}
{"event":"selftest","command":"selftest","data_dir":"…","state_dir":"…",
 "programs":{"hp_300":{"ok":true,"ops":1085,"start_op":1084},…},"calibrated":{…},"ok":true}
```

Register values are decimal. `calibrated` keys are the hardware passes: the
300 pass serves 75–300 dpi, the 600 pass serves 200 and 600 dpi.

### `error`

```json
{"event":"error","command":"scan","code":"busy","exit":4,"message":"scanner is busy: another process has it open"}
```

`code` and `exit` are stable; `message` is for humans.

## Exit codes

Same with and without `--json`.

| Exit | `code` | Meaning | Typical reaction |
|---|---|---|---|
| 0 | | success | |
| 1 | `failed` | anything else: file not writable, calibration sheet too dark, missing data files | show message |
| 2 | `usage` | bad option or value | bug in the caller |
| 3 | `not_found` | scanner not connected | "connect the scanner" |
| 4 | `busy` | another process has the scanner open | retry later |
| 5 | `permission` | scanner present but not accessible | udev rule / container setup |
| 6 | `device` | USB transfer or protocol error while scanning | offer rescan; if it repeats, `scanjet200 home` and replug |
| 130 | `cancelled` | stopped by SIGINT/SIGTERM | |

## Cancelling

Send **SIGINT or SIGTERM**, once. The driver stops the capture, returns the
carriage home (`progress` with `phase: parking`), deletes the partial output and
scratch files, emits `error` with `code: cancelled` and exits 130. That takes a
few seconds; wait for the process to end.

- A **second** signal exits immediately and leaves the carriage where it is.
- **Never use SIGKILL** (and do not let a supervisor escalate to it quickly):
  the carriage stays in the field. The next `scan` or `home` recovers it.

## Concurrency

The driver claims the scanner's USB interface exclusively; the kernel enforces
this. While one `scanjet200` process runs, any other (`scan`, `status`, `home`)
exits at once with code 4 (`busy`). There is no queue: a caller that wants
"one scan at a time" with friendly messages should serialise on its own side
and treat exit 4 as "try again".

## Files

| What | Where |
|---|---|
| output PNG | `-o`; written in place, complete when `done` arrives, removed on error or cancel |
| scratch | `<output without .png>.raw16` next to the output, removed afterwards; about 54 MB for A4 at 300 dpi, 3.5 GB at 2400 dpi |
| calibration | `$SCANJET_STATE_DIR`, else `/var/lib/scanjet200` (root) or `~/.local/share/scanjet200` |
| replay programs | `$SCANJET_DATA_DIR`, else `data/` next to the binary, else the install prefix |

## Example: one page from a program

```python
import json, subprocess

p = subprocess.Popen(["scanjet200", "--json", "scan", "--dpi", "300", "--mode", "gray",
                      "-o", "/srv/scan/doc-17/page-003.png"],
                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
for line in p.stdout:
    ev = json.loads(line)
    if ev["event"] == "progress":
        print(ev["phase"], ev.get("percent"))     # forward to the browser
    elif ev["event"] == "done":
        page = ev                                  # path, width, height, complete
    elif ev["event"] == "error":
        problem = ev["code"]                       # busy, not_found, …
p.wait()                                           # p.returncode as in the table
# cancel: p.send_signal(signal.SIGINT), then p.wait()
```

## `scan-to-pdf`

`scan-to-pdf [-n PAGES] [-o FILE.pdf] [-- scan options]`: prints only the PDF
path on stdout, progress on stderr. If a page fails, it exits with the
driver's exit code from the table above. With `-n` > 1 it waits for Enter on
the terminal between pages and refuses to run without one.
