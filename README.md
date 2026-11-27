# scanjet200-linux

Linux-Treiber und Kommandozeilentool für den **HP Scanjet 200** (L2734A, USB `03f0:1c05`, Genesys GL848+), mit einem Skript, das Scans an Paperless-ngx übergibt.

Der Code ist eine C-Portierung des Kerns von [kropochev/scanjet200](https://github.com/kropochev/scanjet200), einem macOS-Treiber unter MIT-Lizenz. Dessen Autor hat das USB-Protokoll aus Mitschnitten des Windows-Treibers rekonstruiert. Der Commit, auf dem diese Portierung basiert, steht in `UPSTREAM_COMMIT`. Die Protokolldaten in `data/` (`hp_<dpi>.txt` und `.bin`) sind unverändert übernommen.

**Stand:** Gegen einen simulierten Scanner (`make test`) laufen Erfassung, Kalibrierung und Dekodierung durch. **Unter Linux an echter Hardware ist das noch nicht getestet.**

## Bauen

```bash
apt install build-essential pkg-config libusb-1.0-0-dev zlib1g-dev img2pdf
make
make test          # optional, braucht python3-numpy und python3-pil
make install       # /usr/local/bin/scanjet200, scan-to-paperless und data/
```

## Proxmox: Scanner an einen unprivilegierten LXC durchreichen

Auf dem **Host**:

```bash
cp contrib/70-scanjet200.rules /etc/udev/rules.d/
udevadm control --reload && udevadm trigger
```

Die Regel gibt das Gerät nur an uid 100000, das ist root im Container.

In `/etc/pve/lxc/<id>.conf` ergänzen:

```
lxc.cgroup2.devices.allow: c 189:* rwm
lxc.mount.entry: /dev/bus/usb dev/bus/usb none bind,optional,create=dir
```

Eingebunden wird der ganze Ordner, weil sich die Gerätenummer bei jedem Neu-Einstecken ändert. Danach den Container neu starten. Findet libusb das Gerät im Container nicht über sysfs, öffnet `scanjet200` es direkt über `/dev/bus/usb`.

## Erste Schritte am echten Gerät

Halte dich an diese Reihenfolge und brich ab, sobald ein Schritt seltsam aussieht:

```bash
scanjet200 list                        # wird der Scanner gefunden?
scanjet200 status                      # Register lesbar? Schlitten "home"?
scanjet200 scan --height 30 -o t.png   # kurzer Teststreifen, 30 mm
scanjet200 calibrate                   # sauberes weißes A4-Blatt, Deckel zu
scanjet200 scan -o seite.png           # A4, 300 dpi, Farbe
scanjet200 scan --mode gray -o s.png   # Graustufen, gut für OCR
```

- **Strg-C** bricht ab und fährt den Schlitten zurück. Ein zweites Strg-C beendet sofort, das sollte man vermeiden.
- Fährt der Schlitten an den Anschlag oder macht er ungewöhnliche Geräusche: **USB-Kabel ziehen**. Danach mit `scanjet200 home` zurückholen.
- Klappt etwas nicht, die Ausgabe von `scanjet200 -v --trace scan --height 30 -o t.png 2> trace.log` aufheben. Die ersten paar hundert Zeilen reichen zur Analyse.

Die Kalibrierung gilt pro Hardware-Durchgang (300, 600, 1200, 2400 dpi). Der 300-dpi-Durchgang deckt auch 75, 100 und 150 dpi ab, der 600er auch 200 dpi. Die Profile liegen in `/var/lib/scanjet200/` (als root) und lassen sich mit `SCANJET_STATE_DIR` woanders hinlegen.

## Paperless

```bash
cp contrib/scanjet200.conf.example /etc/scanjet200.conf   # Ziel eintragen
scan-to-paperless                     # eine Seite
scan-to-paperless -n 3 -t Mietvertrag # drei Seiten als ein PDF
```

Ziel ist entweder der Consume-Ordner von Paperless (als Bind-Mount) oder die REST-API mit Token.

## Optionen von `scan`

| Option | Werte |
|---|---|
| `-o` | Ausgabedatei `.png` |
| `--dpi` | 75 100 150 200 300 600 1200 2400 |
| `--mode` | `color`, `gray`, `text` (reines Schwarz/Weiß) |
| `--size` | `a4`, `letter` |
| `--height` | nur die obersten N mm |
| `--no-shading`, `--gamma`, `--feed`, `--keep-raw` | Diagnose |

## Aufbau

| Datei | Inhalt |
|---|---|
| `src/scanjet_usb.c`, `src/scanjet_png.c` | aus dem Original übernommen, angepasst für Linux |
| `src/device.c` | Register-Zugriff (GL848: Lesen über 0x8e und Index 0x22+addr<<8, Schreiben über 0x83) |
| `src/program.c` | spielt die Windows-Mitschnitte ab, ändert LINCNT, FEEDL und Lampe |
| `src/engine.c` | Ablauf: Schlitten nach Hause, Init, Datenstrom, Parken, Kalibrieren |
| `src/decode.c` | Spiegelung, Zwei-Punkt-Shading, Downsampling, sRGB, PNG |
| `tests/fake_usb.c` | simulierter Scanner für `make test` |

## Lizenz

MIT. Siehe `LICENSE` (Portierung) und `LICENSE.upstream` (kropochev/scanjet200).
