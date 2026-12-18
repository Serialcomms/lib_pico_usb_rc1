# ncm_http

`ncm_ntp` plus a web server on TCP 80: one self-refreshing page of the
clock, board, lease and counters. The console is USB serial, telnet, raw
TCP or SSH.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

Set up the host first: [HOST_SETUP.md](../../docs/HOST_SETUP.md).

USB ID `1209:0005`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#5-ncm_http).
