# apple-usb-modem-driver

Experimental Linux driver for the **Apple USB Modem (MA034Z/A)** — the white
USB 56k fax/data modem Apple sold from 2005, based on the Motorola SM56
design (the device reports `Manufacturer: Motorola, Inc.`).

## Hardware

- USB ID: **`05ac:1401`** (Apple, Inc. — "Apple USB Modem"), USB 2.0, full speed
- Device class `ff` (vendor specific); **not** CDC-ACM compatible, which is
  why the in-kernel `cdc_acm` driver never binds to it

Configuration 1 contains six interfaces:

| Iface | Class / Sub / Proto      | Endpoints                                   | Role |
|------:|--------------------------|---------------------------------------------|------|
| 0     | `02/03/00` (comm)        | 1x interrupt IN `0x81`, 11 B, 1 ms          | command/status channel |
| 1     | `ff/02/ff` (vendor)      | none                                        | vendor data (unused here) |
| 2     | `01/01/00` (audio ctrl)  | none                                        | audio control |
| 3     | `01/02/00` (audio)       | isochronous IN `0x82`, 24 B/frame           | line audio capture |
| 4     | `01/02/00` (audio)       | isochronous OUT `0x03`, 24 B/frame          | line audio playback |
| 5     | `fe/01/01` (app. spec.)  | none                                        | unknown |

The modem is a **controllerless ("software") modem**: the SM56 data pump
(modulation, demodulation, and the AT command interpreter that sits on top of
it) runs on the host computer inside Apple's 32-bit macOS kext, which is why
the device stopped working on macOS Lion and why it has never worked on
Linux. The hardware itself only carries the command/status stream and the raw
line audio over the isochronous endpoints.

Consequences for a Linux driver:

- There are **no bulk endpoints**, so a `ttyUSB`/`ttyACM` serial passthrough
  cannot work; AT-style writes have no endpoint to go to.
- A *fully functional* driver means reimplementing the SM56 data pump on the
  host. That is a substantial reverse-engineering project beyond the scope of
  this driver; this repository provides the foundation and instrumentation for
  that work.

## What this driver does today

`apple_usb_modem.ko` binds to interface 0 of `05ac:1401` and provides a misc
character device, **`/dev/apple_modem`**:

- `read()` / `poll()` — the interrupt-in byte stream from the device's
  command/status endpoint (kernel log prints the same bytes when the module
  parameter `debug=1` is set)
- `MODEM_CTRL_IOC` ioctl — issue a raw USB control request (vendor or
  otherwise) to the device and read the reply, for protocol exploration:

  ```c
  struct apple_modem_ctrl {
      __u8  bRequestType;
      __u8  bRequest;
      __u16 wValue;
      __u16 wIndex;
      __u16 length;
      __u8  data[512];
  };
  #define APPLE_MODEM_CTRL_IOC _IOWR('M', 0x01, struct apple_modem_ctrl)
  ```

Only one modem is supported; a second one fails to bind with `-EBUSY`. The
audio interfaces are left unclaimed so `snd-usb-audio` can still bind to them.

## Status / limitations

This is **experimental reverse-engineering scaffolding**, not a working
dial-up modem driver. The command-channel framing (whether the interrupt-in
bytes are plain AT responses, length-prefixed frames, or something else) has
not been verified against hardware yet.

## Building

Against the running kernel (requires kernel headers):

```sh
make
sudo make install
```

Or with DKMS, from the root of this repository:

```sh
sudo mkdir -p /usr/src/apple-usb-modem-0.1.0
sudo cp apple_usb_modem.c Makefile dkms.conf /usr/src/apple-usb-modem-0.1.0/
sudo dkms add -m apple-usb-modem -v 0.1.0
sudo dkms build -m apple-usb-modem -v 0.1.0
sudo dkms install -m apple-usb-modem -v 0.1.0
```

Then plug in the modem and check:

```sh
dmesg | grep apple_usb_modem
cat /dev/apple_modem | xxd    # watch the status stream
```

Copy `99-apple-usb-modem.rules` to `/etc/udev/rules.d/` to give the `dialout`
group access to `/dev/apple_modem`.

## Reverse-engineering roadmap

1. **Command channel framing** — dump the interrupt-in stream at plug-in,
   power events, and during macOS driver init (compare against a VM/old Mac
   running the Apple driver with a USB sniffer).
2. **Control requests** — enumerate vendor requests with `MODEM_CTRL_IOC`
   (`bRequestType 0x40/0xc0`, `wIndex = 0..5`), correlate with USB captures
   of the macOS driver.
3. **Audio path** — use `snd-usb-audio` or a small libusb tool to capture the
   isochronous streams and confirm they are raw line samples (mu-law/PCM).
4. **Data pump** — once the command framing is understood, implement the
   SM56 modulation on the host (see the historical Motorola SM56 PCI Linux
   driver from the linmodem era for the DSP architecture).

## References

- Debian bug #497361 and the debian-laptop/linux-usb threads from August 2008
  that captured the device descriptors above (`05ac:1401`)
- Phone Amego compatibility notes describing the MA034 as a Motorola
  SM56-based software modem with a 32-bit macOS kext
- Motorola SM56 PCI linmodem driver (host-side DSP architecture reference)

## License

GPL-2.0. See [LICENSE](LICENSE).
