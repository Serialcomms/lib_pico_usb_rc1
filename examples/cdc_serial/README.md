# cdc_serial

A USB serial port that echoes input and prints a status line every five
seconds; Esc then a key for statistics, line coding, LED and reboot.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

USB ID `1209:0001`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#1-cdc_serial).
