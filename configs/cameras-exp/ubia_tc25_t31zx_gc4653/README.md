# UbiA TC25 fast-start build

The TC25 profile builds the ordinary UART2 firmware by default. To include the stock RISC-V ISP fast-start data, pass the path to a local 16 MiB stock SPI NOR dump to the usual build command.

```sh
make GROUP=exp CAMERA=ubia_tc25_t31zx_gc4653 \
    TC25_FASTSTART_DUMP=/path/to/tc25.bin fast
```

The build validates the imaging tag against the tested TC25 T31ZX and GC4653 payload and requires a complete exposure-journal record. It packs the imaging data and journal into a read-only partition in the last 512 KiB of the 16 MiB flash. The default build directory has a `-faststart` suffix. Use a full-chip SPI programmer when moving between the two layouts.

The power-on boot uses the ordinary Linux startup path. To select fast-start for one boot, interrupt U-Boot on UART2 at 115200 8N1 and run `run tc25_fastboot`. U-Boot checks the kernel before starting the coprocessor. Linux takes over the ISP before mounting writable data. A failed handoff reboots into the ordinary startup path.
