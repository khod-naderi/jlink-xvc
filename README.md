# jlink-xvc

A single-file bridge that lets **Xilinx Vivado Hardware Manager** drive a
**SEGGER J-Link** on Linux by presenting the probe as a Xilinx Virtual Cable
(XVC).

```text
Vivado  --TCP/XVC-->  jlink_xvc  --USB-->  J-Link  --JTAG-->  Zynq / FPGA
```

## The problem

Vivado's hardware server only knows about Xilinx and FTDI-based cables. A
J-Link is neither, so Vivado's "Open New Target" dialog offers no J-Link
option — and `libjaylink`-based tools like `openFPGALoader` implement XVC mode
for FTDI and CMSIS-DAP only:

```text
$ openFPGALoader -c jlink --xvc
Jtag: unknown cable type
XVC_server failed with std::exception
```

XVC closes the gap. It is a deliberately dumb protocol: the client sends raw
JTAG bit vectors, the server shifts them into the target. `libjaylink` can
shift those bits, so the two fit together in a couple of hundred lines.

## Requirements

- Linux (tested on Ubuntu)
- `libjaylink-dev` and `build-essential`
- A SEGGER J-Link connected to a powered target board
- Vivado (any recent version with Hardware Manager)

## Build

```bash
sudo apt install libjaylink-dev build-essential
make
```

If the build fails on an undefined `jaylink_strerror`, remove
`-DHAVE_JAYLINK_STRERROR` from `DEFS` in the Makefile.

## Install (optional, gets rid of `sudo`)

```bash
sudo make install
sudo usermod -aG plugdev "$USER"   # then log out and back in
```

## Run

```bash
./jlink_xvc              # listens on 127.0.0.1:2542
./jlink_xvc -v           # verbose: logs every getinfo / settck / shift
./jlink_xvc -p 2543      # different port
./jlink_xvc -s 1000      # start at 1 MHz JTAG clock
```

Leave it running. It binds to loopback only, because whoever can reach the port
can read and rewrite your FPGA fabric.

## Connect from Vivado

1. **Open Hardware Manager** (left-hand Flow Navigator).
2. **Open target** → **Open New Target...** → **Next**.
3. Select **Local server** → **Next**.
4. Click **Add Xilinx Virtual Cable (XVC)**.
5. Host name `127.0.0.1`, Port `2542` → **OK** → **Next** → **Finish**.

`arm_dap_0` and your FPGA part (for example `xc7z010_1`) should appear under
**Hardware**. From there you can use **Program Device**, the **XADC (System
Monitor)** for live die temperature, and VIO/ILA debug cores exactly as with a
Xilinx cable.

## Verifying it is alive

Without programming anything, expand the FPGA part and double-click **XADC
(System Monitor)**. A live die-temperature trace means Vivado is talking to
real silicon through your J-Link.

## Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| `no J-Link found` | Permissions, or probe not enumerated | Run with `sudo`, or install the udev rule and replug |
| `cannot select JTAG` | Probe stuck in SWD mode | Power-cycle the J-Link; check `-v` output |
| Vivado connects then drops | `bind`/`listen` failed, or a `shift` error | Run with `-v` and read the server's stderr |
| Vivado shows the cable but no devices | Target unpowered, or wrong `VTref` | Confirm 3.3 V on J-Link pin 1 and a shared ground |
| Timeouts during programming | JTAG clock too high for the board | Try `-s 1000` |

## Known limitations

- **One client at a time.** Vivado's model is one connection per hardware
  server, so this is not a bottleneck in practice.
- **Raw JTAG only.** No SWD, and no ARM core debug through the Zynq DAP —
  these are fabric-level JTAG shifts, not processor-level debugging.
- **No authentication or TLS.** Loopback bind is the security model.
- **Protocol detail:** the XVC spec is ambiguous about whether the max-vector
  number in the `getinfo` reply counts bits or bytes. This implementation
  advertises 2048 and sizes its buffers for 2048 bytes, which is safe under
  either reading.
- **`jlink_strerror()` availability** differs across `libjaylink` versions;
  the Makefile toggles it with `-DHAVE_JAYLINK_STRERROR`.

## Prior art

This is a small, dependency-light reimplementation, not a novel protocol. If
you need more features, look at `openocd`'s XVC server support and the various
community `xvc` / `jlink-xvc` projects on GitHub before writing your own.
