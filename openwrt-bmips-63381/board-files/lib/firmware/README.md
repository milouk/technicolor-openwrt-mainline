# Firmware is not shipped here

Two binaries the images load are **not** in this repo, because they are not ours
to redistribute:

- `adsl_phy.bin` — the Broadcom VDSL2 PHY image. Copy it from your own unit's
  stock firmware (it lives in the stock `/lib/firmware`), or extract it from a
  stock `.rbi` for your model. The open `bcm63xx-xdsl` driver loads it verbatim.
- `b43-next/sprom-a8d1.bin` — the board's Wi-Fi SPROM. Dump it from your own
  board; it is board-specific calibration data.

Drop both in place before building an image that needs DSL or Wi-Fi.
