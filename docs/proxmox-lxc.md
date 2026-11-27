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

If libusb cannot enumerate devices in the container (no usable sysfs or
udev), `scanjet200` falls back to scanning `/dev/bus/usb` itself and opening
the node directly. If it reports *found in /dev/bus/usb but not writable*, the
udev rule on the host did not apply: check `ls -ln /dev/bus/usb/*/*` on the
host after replugging.
