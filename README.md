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
- The data pump runs on the host. This project replaces Apple's kext with
  **libv90modem** (see [The softmodem daemon](#the-softmodem-daemon)) — that
  part is no longer a research problem. What is still unknown is the
  device's own **command-channel protocol** (off-hook, dial events, ring)
  spoken on interface 0.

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

## The softmodem daemon

The device is only a line codec; the modem itself runs on the host. The
`daemon/` directory contains the softmodem that replaces Apple's kext,
built on **[libv90modem](https://github.com/v9x-labs/libv90modem)**
(vendored as a git submodule; GPL-2.0, like this project) — a complete
C99 software modem: V.92/V.90/V.34/V.32bis/V.22bis/V.21 and more, with
V.42 error control and V.42bis/V.44 compression.

`daemon/softmodem` is a userspace daemon that:

- runs the libv90modem data pump in the originating role on 8 kHz 16-bit
  linear samples (`v90m_process_linear`) in 10 ms blocks — exactly what the
  MA034's isochronous endpoints deliver
- speaks the classical AT command set (`ATD`, `ATH`, `ATZ`, `ATS`, result
  codes, `+++` escape) over a pseudo terminal, so `pppd` connects to it like
  to a real serial modem
- today takes its samples from stdin/stdout (`-a raw`, S16_LE 8000 Hz mono)
  or silence (`-a null`, the default); wiring it to the MA034's isochronous
  endpoints (or `snd-usb-audio`) is the remaining piece, together with the
  command channel for off-hook and ring events

Build it as shown in [Building](#building); then run:

```sh
./softmodem -a null        # prints the pty path, e.g. pty: /dev/pts/0
```

Then, from another terminal, with the DTE in raw mode as any real modem
client (`pppd`, `screen`, `minicom` all do this):

```sh
screen /dev/pts/0          # or: minicom -D /dev/pts/0
```

```
ATI0          -> softmodem 0.1 / OK
ATD5551234    -> off hook, V.8 negotiation starts; against silence it
                 times out and reports NO CARRIER, as a real modem would
```

The verified smoke test against silence: `ATD5551234` runs the full V.8
calling-side negotiation through libv90modem, gives up, and reports
`NO CARRIER` — the whole pipeline (AT layer → data pump → result codes)
works; only the line is missing.

## Status / limitations

This is **experimental reverse-engineering scaffolding**, not yet a working
dial-up modem driver. Where things stand:

- **Working:** the kernel module binds the command/status interface and
  streams it to `/dev/apple_modem` (compiled against Linux 6.12, clean
  `checkpatch.pl`); the daemon builds and runs the AT layer with the full
  libv90modem calling-side negotiation, validated end-to-end against
  silence (see the smoke test above).
- **Missing for a real call:** an audio source for the daemon wired to the
  MA034's isochronous endpoints (or `snd-usb-audio`), and the command
  channel's off-hook/dial/ring protocol — the framing of the interrupt-in
  stream and the vendor control requests has not been verified against
  hardware yet.
- libv90modem's calling side is validated in simulation and against its own
  answerer, not yet against a real server.

## Building

The repository has two buildable parts: the kernel module (command/status
channel, `/dev/apple_modem`) and the userspace softmodem daemon (the modem
itself).

### Kernel module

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

### Softmodem daemon

```sh
git submodule update --init
cd daemon && make
./softmodem -a null        # prints the pty path
```

See [The softmodem daemon](#the-softmodem-daemon) for usage.

## Reverse-engineering roadmap

1. **Command channel framing** — dump the interrupt-in stream at plug-in,
   power events, and during macOS driver init (compare against a VM/old Mac
   running the Apple driver with a USB sniffer).
2. **Control requests** — enumerate vendor requests with `MODEM_CTRL_IOC`
   (`bRequestType 0x40/0xc0`, `wIndex = 0..5`), correlate with USB captures
   of the macOS driver.
3. **Audio path** — confirm the isochronous streams are raw line samples
   (24-bit, 8 kHz), then feed them to `daemon/softmodem -a raw`.
4. **Hook and dial** — identify the off-hook request (DTMF can then be
   synthesized in the transmit stream) and the ring event; wire both into
   the daemon.
5. **Data pump** — already here: libv90modem (see *The softmodem daemon*).

## References

- Debian bug #497361 and the debian-laptop/linux-usb threads from August 2008
  that captured the device descriptors above (`05ac:1401`)
- Phone Amego compatibility notes describing the MA034 as a Motorola
  SM56-based software modem with a 32-bit macOS kext
- Motorola SM56 PCI linmodem driver (host-side DSP architecture reference)

## License

GPL-2.0. See [LICENSE](LICENSE).
