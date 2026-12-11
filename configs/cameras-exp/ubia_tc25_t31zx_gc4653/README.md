# UbiA TC25 T31ZX with GC4653

Read the original 16 MiB SPI NOR with an external programmer and keep that dump for rollback. Build with the dump available locally.

```sh
make GROUP=exp CAMERA=ubia_tc25_t31zx_gc4653 \
  TC25_STOCK_DUMP=/path/to/tc25-stock.bin fast
```

The build checks the GC4653 calibration against its stock CRC and selects the latest complete exposure table from the stock journal. It installs both files in SquashFS and in the initial writable overlay. A factory reset can then use the same files from SquashFS. The original dump is used read-only.

An existing `THINGINO_USER_DIR` with the previously extracted `gc4653-t31.bin` and `tc25-startup-ae.bin` under `overlay/usr/share/sensor` can still be used. Keep `TC25_STOCK_DUMP` set when repacking an image built from a dump. If it is supplied, its two validated files take precedence over copies in user overlays.

The output is a full 16 MiB SPI NOR image. Program it at offset zero and compare a full readback before powering the board. The console uses UART2 on PA10 and PA11 at 115200 8N1.
