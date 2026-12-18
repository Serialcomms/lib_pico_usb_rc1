# ncm_raw

A USB Ethernet adapter that answers ARP and ping with no TCP/IP stack,
at a fixed address (`ping 192.168.7.1`). A CDC console shows counters.

```sh
cmake -B build -DPICO_BOARD=pico2   # or pico, ...
cmake --build build
```

The host needs a static address on the same subnet, such as 192.168.7.2/24;
the header comment in `main.c` has the commands for each OS.

USB ID `1209:0004`, a pid.codes test PID: for testing only, not for a
device that is redistributed ([USING.md](../../docs/USING.md#vendor-and-product-ids)).

Options and details: [EXAMPLES.md](../../docs/EXAMPLES.md#3-ncm_raw).
