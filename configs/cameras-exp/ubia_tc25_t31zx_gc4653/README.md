# UbiA TC25 T31ZX with GC4653

Read the original 16 MiB SPI NOR with an external programmer and keep that dump for rollback. Build with the dump available locally.

```sh
make GROUP=exp CAMERA=ubia_tc25_t31zx_gc4653 \
  TC25_STOCK_DUMP=/path/to/tc25-stock.bin fast
```

The build checks the GC4653 calibration against its stock CRC and selects the latest complete exposure table from the stock journal. It installs both files in SquashFS and in the initial writable overlay. A factory reset can then use the same files from SquashFS. The original dump is used read-only.

An existing `THINGINO_USER_DIR` with the previously extracted `gc4653-t31.bin` and `tc25-startup-ae.bin` under `overlay/usr/share/sensor` can still be used. Keep `TC25_STOCK_DUMP` set when repacking an image built from a dump. If it is supplied, its two validated files take precedence over copies in user overlays.

The output is a full 16 MiB SPI NOR image. Program it at offset zero and compare a full readback before powering the board. The console uses UART2 on PA10 and PA11 at 115200 8N1.

## Optional ISP fast-start

Use the fast-start dump option to include the stock RISC-V ISP program and journal. The same dump supplies the Linux calibration and exposure files.

```sh
make GROUP=exp CAMERA=ubia_tc25_t31zx_gc4653 \
  TC25_FASTSTART_DUMP=/path/to/tc25-stock.bin fast
```

The build checks the imaging tag and verifies that the reserve and both Linux sensor files come from the same inputs. The imaging data and complete journal occupy the last 512 KiB of NOR in a read-only partition. The default build directory has a `-faststart` suffix. Use a full-chip SPI programmer when moving between the two layouts.

Power-on uses ordinary Linux startup. To select fast-start for one boot, interrupt U-Boot on UART2 and run `run tc25_fastboot`. U-Boot loads and prepares the kernel, then validates the reserved ISP firmware and sensor settings before selecting the optical mode. If preparation reports an error, use `run bootcmd` at the U-Boot prompt to boot normally.

The stock ISP shares UART2 with Linux. U-Boot waits up to one second for six frames and the end of the ISP exposure report. On timeout, Linux still attempts the handoff. Linux releases both IR-cut coils before mounting writable data. A failed handoff also runs the coil cleanup before rebooting into ordinary startup.
