# ncm_webpage

`ncm_http` cut down to the page, at `http://pico-ipv4.local/` or the
device's address. No console; the main loop is empty.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

Set up the host first: [HOST_SETUP.md](../../docs/HOST_SETUP.md).

USB ID `1209:0009`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#10-ncm_webpage).
