# USB watchdog for the Raspberry Pi 4

On a Raspberry Pi 4 every USB port hangs off one hub chip (VIA VL805, `2109:3431`) behind the PCIe USB controller. Now and then that hub drops off the bus: `lsusb` no longer lists it, every port is dead, and Station says *No receiver* even though the receiver is plugged in. Replugging the receiver doesn't help; resetting the USB controller does.

The receiver can also get stuck on its own: still listed by `lsusb`, but sending no samples (seen after a failed switch to 6 MS/s for aircraft). Station then opens it, gets nothing, and tries again every few seconds, and its spectrum stays flat. When that happens three times in a row, Station leaves the file `/dev/shm/waveglass-usb-stuck`.

This watchdog checks every 5 seconds. If the hub has been gone for 5 seconds, or Station left that file, it resets the controller (unbinds and rebinds `0000:01:00.0` from `xhci_hcd`), at most once every 2 minutes, and writes what it did to the system journal. Station picks the receiver up again by itself. Unplugging the receiver on purpose doesn't set it off: Station only asks while the receiver is still on the bus. On a computer without that hub it does nothing. Any program on the Pi can ask for a reset by creating that file, which at worst interrupts USB for a few seconds every 2 minutes.

It runs as root, because resetting the controller needs it. To install, from this folder:

```bash
sudo install -m 755 waveglass-usb-watchdog /usr/local/sbin/
sudo install -m 644 waveglass-usb-watchdog.service /etc/systemd/system/
sudo systemctl enable --now waveglass-usb-watchdog
```

To see what it did: `journalctl -u waveglass-usb-watchdog`. To remove it: `sudo systemctl disable --now waveglass-usb-watchdog`.

If it resets often, look at the power first: a weak supply or a thin USB-C cable is the usual cause. The Pi 5 has a different USB controller and doesn't need this.
