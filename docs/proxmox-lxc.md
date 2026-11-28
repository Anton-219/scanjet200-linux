# Running in an unprivileged Proxmox LXC

The scanner stays plugged into the Proxmox host; the container gets just this
one USB device. Nothing inside the container needs to be privileged.

## On the host

```bash
cp contrib/proxmox-lxc.rules /etc/udev/rules.d/70-scanjet200.rules
udevadm control --reload && udevadm trigger
ls -ln /dev/bus/usb/*/* | grep 100000    # the scanner node, owned by uid 100000
```

The rule makes the scanner's device node belong to host uid 100000, which is
root inside an unprivileged container with the default id mapping. Other
users on the host get no access. If your container uses a custom `lxc.idmap`,
put the host uid that container root maps to instead.

Add to `/etc/pve/lxc/<id>.conf`:

```
lxc.cgroup2.devices.allow: c 189:* rwm
lxc.mount.entry: /dev/bus/usb dev/bus/usb none bind,optional,create=dir
```

The whole `/dev/bus/usb` directory is bind-mounted because the device number
changes every time the scanner is replugged. The cgroup line allows USB device
nodes in general; which ones the container can actually open is decided by
their owner and mode on the host. With the rule above that is only the
scanner. Other USB devices stay `root:root 0664` on the host, so the
container can at most read their descriptors.

Restart the container afterwards.

## In the container

Build and use as described in the [README](../README.md), as root (container
root is the uid that owns the device). `scanjet200 list` should find the
scanner.

## A non-root user or service in the container

To run `scanjet200` as a normal user inside the container (for example a
service with its own system user, which keeps the blast radius small), give
the device node to a **group** instead of container root.

In the container, create the group and add the user:

```bash
groupadd --gid 1001 scanner              # any free gid
usermod -aG scanner <user>
```

On the host, use the group variant of the rule in `contrib/proxmox-lxc.rules`
instead of the `OWNER` line. The host gid is 100000 + the container gid with
the default id mapping, so 101001 for gid 1001:

```
SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTR{idVendor}=="03f0", ATTR{idProduct}=="1c05", GROUP="101001", MODE="0660"
```

```bash
udevadm control --reload && udevadm trigger
ls -ln /dev/bus/usb/*/* | grep 101001    # host: the scanner node, group 101001, crw-rw----
sudo -u <user> scanjet200 list           # container: accessible
```

Only members of that container group can open the scanner. Container root
can no longer open it either: the node's owner (host root) is not mapped into
the container, so root's override of file permissions does not apply. For
tests as root, run `sudo -u <user> scanjet200 …` or add root to the group.
With a custom `lxc.idmap`, use the host gid that the container gid maps to.

A non-root user keeps its calibration profiles in `~/.local/share/scanjet200`.
For a service without a home directory, set `SCANJET_STATE_DIR`, for example
to `/var/lib/scanjet200` owned by that user.

If libusb cannot enumerate devices in the container (no usable sysfs or
udev), `scanjet200` falls back to scanning `/dev/bus/usb` itself and opening
the node directly. If it reports *found in /dev/bus/usb but not writable*, the
udev rule on the host did not apply: check `ls -ln /dev/bus/usb/*/*` on the
host after replugging.
