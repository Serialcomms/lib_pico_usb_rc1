# msc_flash

A USB disk in the board's own flash, formatted FAT12 on first boot, with
a CDC serial console.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

USB ID `1209:0003`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#9-msc_flash).
