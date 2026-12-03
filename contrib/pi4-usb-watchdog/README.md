# USB watchdog for the Raspberry Pi 4

On a Raspberry Pi 4 every USB port hangs off one hub chip (VIA VL805, `2109:3431`) behind the PCIe USB controller. Now and then that hub drops off the bus: `lsusb` no longer lists it, every port is dead, and Station says *No receiver* even though the receiver is plugged in. Replugging the receiver doesn't help; resetting the USB controller does.

This watchdog checks every 20 seconds that the hub is there. If it has been gone for 5 seconds, it resets the controller (unbinds and rebinds `0000:01:00.0` from `xhci_hcd`), at most once every 2 minutes, and writes what it did to the system journal. Station picks the receiver up again by itself. It watches the hub, not the receiver, so unplugging the receiver on purpose doesn't set it off. On a computer without that hub it does nothing.

It runs as root, because resetting the controller needs it. To install, from this folder:

```bash
sudo install -m 755 waveglass-usb-watchdog /usr/local/sbin/
sudo install -m 644 waveglass-usb-watchdog.service /etc/systemd/system/
sudo systemctl enable --now waveglass-usb-watchdog
```

To see what it did: `journalctl -u waveglass-usb-watchdog`. To remove it: `sudo systemctl disable --now waveglass-usb-watchdog`.

If it resets often, look at the power first: a weak supply or a thin USB-C cable is the usual cause. The Pi 5 has a different USB controller and doesn't need this.
