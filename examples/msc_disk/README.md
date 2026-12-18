# msc_disk

A USB disk in the board's own flash and nothing else: `msc_flash` without
its serial console.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

USB ID `1209:000F`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#12-msc_disk).
